#include "proc.hpp"

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <process.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace pc_test {
namespace {

void sleep_briefly() { std::this_thread::sleep_for(std::chrono::milliseconds(5)); }

#if defined(_WIN32)
/// `_spawnv` joins its argument array with single spaces and does not quote, so
/// an argument containing a space is split into several arguments by the child's
/// command-line parser. Every argument therefore has to be quoted here, which
/// matters most for `argv[0]`: this repository's own path contains spaces. An empty
/// argument is quoted as well, or it would disappear, and backslashes in front of a
/// quote are doubled, or they would escape it.
std::string quote_argument(const std::string& value) {
  if (!value.empty() && value.find_first_of(" \t\n\v\"") == std::string::npos) {
    return value;
  }
  std::string quoted = "\"";
  std::size_t backslashes = 0;
  for (const char character : value) {
    if (character == '\\') {
      ++backslashes;
    } else {
      if (character == '"') {
        quoted.append(backslashes + 1, '\\');
      }
      backslashes = 0;
    }
    quoted += character;
  }
  quoted.append(backslashes, '\\');
  quoted += "\"";
  return quoted;
}

/// Builds the quoted argument storage and the pointer array over it. The storage
/// must outlive the pointer array, so both are returned together.
struct SpawnArguments {
  std::vector<std::string> storage;
  std::vector<const char*> pointers;

  explicit SpawnArguments(const std::string& executable,
                          const std::vector<std::string>& arguments) {
    storage.reserve(arguments.size() + 2);
    storage.push_back(quote_argument(executable));
    for (const std::string& argument : arguments) {
      storage.push_back(quote_argument(argument));
    }
    pointers.reserve(storage.size() + 1);
    for (const std::string& value : storage) {
      pointers.push_back(value.c_str());
    }
    pointers.push_back(nullptr);
  }
};

/// The programs started without waiting for them. Whatever still runs when the test
/// program ends, because a check failed before the program was told to end, is ended
/// here and never left behind.
struct StartedProcesses {
  std::vector<intptr_t> handles;

  ~StartedProcesses() {
    for (const intptr_t handle : handles) {
      ::TerminateProcess(reinterpret_cast<HANDLE>(handle), 1);
      ::CloseHandle(reinterpret_cast<HANDLE>(handle));
    }
  }
};
#else
int exit_code_of(int status) { return WIFEXITED(status) ? WEXITSTATUS(status) : 128; }

/// See above. A process that has ended keeps its identity until it is waited for, so
/// the signal can reach no other one.
struct StartedProcesses {
  std::vector<pid_t> handles;

  ~StartedProcesses() {
    for (const pid_t pid : handles) {
      ::kill(pid, SIGKILL);
      int status = 0;
      (void)::waitpid(pid, &status, 0);
    }
  }
};
#endif

StartedProcesses& started_processes() {
  static StartedProcesses instance;
  return instance;
}

}  // namespace

std::string probe_path() { return std::string(PC_PROBE_EXECUTABLE); }

// The tool is optional: without it no suite that runs it is built.
#if defined(PC_CLI_EXECUTABLE)
std::string cli_path() { return std::string(PC_CLI_EXECUTABLE); }
#else
std::string cli_path() { return std::string(); }
#endif

bool spawn_nowait(const std::string& executable, const std::vector<std::string>& arguments,
                  std::string& error) {
#if defined(_WIN32)
  const SpawnArguments spawn(executable, arguments);
  // _P_NOWAIT returns the process handle as an intptr_t on Windows. The handle stays
  // open until the test program ends: the test process owns at most a handful of them
  // and the child's identity is recovered from the pid it writes to its ready file.
  const intptr_t result = _spawnv(_P_NOWAIT, executable.c_str(), spawn.pointers.data());
  if (result == -1) {
    error = "could not start the probe process";
    return false;
  }
  started_processes().handles.push_back(result);
  return true;
#else
  std::vector<char*> argv;
  argv.push_back(const_cast<char*>(executable.c_str()));
  for (const std::string& argument : arguments) {
    argv.push_back(const_cast<char*>(argument.c_str()));
  }
  argv.push_back(nullptr);
  pid_t pid = 0;
  const int result = posix_spawn(&pid, executable.c_str(), nullptr, nullptr, argv.data(), environ);
  if (result != 0) {
    error = "could not start the probe process";
    return false;
  }
  started_processes().handles.push_back(pid);
  return true;
#endif
}

bool spawn_wait(const std::string& executable, const std::vector<std::string>& arguments,
                int& exit_code, std::string& error) {
#if defined(_WIN32)
  const SpawnArguments spawn(executable, arguments);
  const intptr_t result = _spawnv(_P_WAIT, executable.c_str(), spawn.pointers.data());
  if (result == -1) {
    error = "could not start the probe process";
    return false;
  }
  exit_code = static_cast<int>(result);
  return true;
#else
  std::vector<char*> argv;
  argv.push_back(const_cast<char*>(executable.c_str()));
  for (const std::string& argument : arguments) {
    argv.push_back(const_cast<char*>(argument.c_str()));
  }
  argv.push_back(nullptr);
  pid_t pid = 0;
  const int spawn_result = posix_spawn(&pid, executable.c_str(), nullptr, nullptr, argv.data(),
                                      environ);
  if (spawn_result != 0) {
    error = "could not start the probe process";
    return false;
  }
  int status = 0;
  if (::waitpid(pid, &status, 0) < 0) {
    error = "could not wait for the probe process";
    return false;
  }
  exit_code = exit_code_of(status);
  return true;
#endif
}

bool run_captured(const std::string& executable, const std::vector<std::string>& arguments,
                  const std::filesystem::path& output_file, int& exit_code, std::string& error) {
  // The program is started directly. A command interpreter in between would read its
  // own meaning into quotes and special characters, and on POSIX it would hand back a
  // wait status in place of the exit code.
#if defined(_WIN32)
  std::string joined = quote_argument(executable);
  for (const std::string& argument : arguments) {
    joined += " " + quote_argument(argument);
  }
  // A path renders its own text, so the encoding is the one `path::string()` uses.
  std::wstring command = std::filesystem::path(joined).wstring();
  SECURITY_ATTRIBUTES inherit{};
  inherit.nLength = sizeof(inherit);
  inherit.bInheritHandle = TRUE;
  const HANDLE output = ::CreateFileW(output_file.wstring().c_str(), GENERIC_WRITE,
                                      FILE_SHARE_READ, &inherit, CREATE_ALWAYS,
                                      FILE_ATTRIBUTE_NORMAL, nullptr);
  if (output == INVALID_HANDLE_VALUE) {
    error = "could not create the output file for '" + executable + "'";
    return false;
  }
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESTDHANDLES;
  startup.hStdOutput = output;
  startup.hStdError = output;
  PROCESS_INFORMATION process{};
  const BOOL created = ::CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE,
                                        CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process);
  ::CloseHandle(output);
  if (created == 0) {
    error = "could not run '" + executable + "'";
    return false;
  }
  ::CloseHandle(process.hThread);
  DWORD code = 0;
  const bool finished = ::WaitForSingleObject(process.hProcess, INFINITE) == WAIT_OBJECT_0 &&
                        ::GetExitCodeProcess(process.hProcess, &code) != 0;
  ::CloseHandle(process.hProcess);
  if (!finished) {
    error = "could not wait for '" + executable + "'";
    return false;
  }
  exit_code = static_cast<int>(code);
  return true;
#else
  std::vector<char*> argv;
  argv.push_back(const_cast<char*>(executable.c_str()));
  for (const std::string& argument : arguments) {
    argv.push_back(const_cast<char*>(argument.c_str()));
  }
  argv.push_back(nullptr);
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_addopen(&actions, 1, output_file.c_str(), O_WRONLY | O_CREAT | O_TRUNC,
                                   0644);
  posix_spawn_file_actions_adddup2(&actions, 1, 2);
  pid_t pid = 0;
  const int spawned =
      posix_spawn(&pid, executable.c_str(), &actions, nullptr, argv.data(), environ);
  posix_spawn_file_actions_destroy(&actions);
  if (spawned != 0) {
    error = "could not run '" + executable + "'";
    return false;
  }
  int status = 0;
  if (::waitpid(pid, &status, 0) < 0) {
    error = "could not wait for '" + executable + "'";
    return false;
  }
  exit_code = exit_code_of(status);
  return true;
#endif
}

bool terminate_process(std::uint64_t pid, std::string& error) {
#if defined(_WIN32)
  const std::string command = "taskkill /F /PID " + std::to_string(pid) + " > NUL 2>&1";
#else
  const std::string command = "kill -9 " + std::to_string(pid) + " > /dev/null 2>&1";
#endif
  const int result = std::system(command.c_str());
  if (result != 0) {
    error = "taskkill reported failure for pid " + std::to_string(pid);
    return false;
  }
  return true;
}

bool wait_for_file(const std::filesystem::path& path, int attempts, std::string& error) {
  for (int attempt = 0; attempt < attempts; ++attempt) {
    std::error_code status_error;
    const auto size = std::filesystem::file_size(path, status_error);
    if (!status_error && size > 0) {
      return true;
    }
    sleep_briefly();
  }
  error = "the probe never produced '" + path.string() + "'";
  return false;
}

std::vector<std::string> read_lines(const std::filesystem::path& path) {
  std::vector<std::string> lines;
  std::ifstream stream(path, std::ios::binary);
  std::string line;
  while (std::getline(stream, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    lines.push_back(line);
  }
  return lines;
}

std::map<std::string, std::string> read_key_values(const std::filesystem::path& path) {
  std::map<std::string, std::string> values;
  std::ifstream stream(path, std::ios::binary);
  std::string line;
  while (std::getline(stream, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    const std::size_t equals = line.find('=');
    if (equals == std::string::npos) {
      continue;
    }
    values[line.substr(0, equals)] = line.substr(equals + 1);
  }
  return values;
}

std::uint64_t read_pid(const std::filesystem::path& ready_file) {
  const std::map<std::string, std::string> values = read_key_values(ready_file);
  const auto found = values.find("pid");
  if (found == values.end()) {
    return 0;
  }
  return std::strtoull(found->second.c_str(), nullptr, 10);
}

}  // namespace pc_test
