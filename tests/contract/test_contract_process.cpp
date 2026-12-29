// Several programs beside one another, and the programs of this repository that are no
// tests: what they leave alone, what they refuse, and what they hand to one another.

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "power_capacity/store.hpp"
#include "support/facility.hpp"
#include "support/proc.hpp"
#include "support/test_harness.hpp"

using namespace power_capacity;
using pc_test::DomainBuilder;
using pc_test::Facility;
using pc_test::TempDir;

namespace {

constexpr int kReadyAttempts = 4000;

std::string file_text(const std::filesystem::path& path) {
  std::ifstream stream(path, std::ios::binary);
  std::ostringstream text;
  text << stream.rdbuf();
  return text.str();
}

[[maybe_unused]] void write_file(const std::filesystem::path& path, const std::string& text) {
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  stream << text;
}

/// Runs a program to its end and returns its exit code.
int run(const std::string& program, const std::vector<std::string>& arguments,
        const std::filesystem::path& output) {
  int exit_code = -1;
  std::string error;
  PC_CHECK_MSG(pc_test::run_captured(program, arguments, output, exit_code, error), error);
  return exit_code;
}

StoreOpenOptions writer(const std::filesystem::path& path) {
  StoreOpenOptions options;
  options.path = path;
  options.access = StoreAccess::ReadWrite;
  options.create_if_missing = true;
  return options;
}

/// A probe that holds the writer lock of a store until it is told to end.
class Holder {
 public:
  Holder(const TempDir& directory, const std::filesystem::path& store) {
    const std::filesystem::path ready = directory.file("ready.txt");
    std::string error;
    PC_CHECK_MSG(pc_test::spawn_nowait(pc_test::probe_path(),
                                       {"hold-forever", "--store", store.string(), "--ready",
                                        ready.string(), "--tick", "0"},
                                       error),
                 error);
    PC_CHECK_MSG(pc_test::wait_for_file(ready, kReadyAttempts, error), error);
    const auto values = pc_test::read_key_values(ready);
    PC_CHECK_MSG(values.find("generation") != values.end(), file_text(ready));
    pid_ = pc_test::read_pid(ready);
    PC_CHECK(pid_ != 0);
  }
  ~Holder() {
    if (pid_ != 0) {
      std::string error;
      (void)pc_test::terminate_process(pid_, error);
    }
  }
  Holder(const Holder&) = delete;
  Holder& operator=(const Holder&) = delete;

 private:
  std::uint64_t pid_ = 0;
};

}  // namespace

PC_TEST(process, a_program_started_meanwhile_does_not_keep_the_writer_lock) {
  TempDir directory;
  const std::filesystem::path store = directory.file("mine.pcstore");
  const auto mine = PC_REQUIRE_OK(CapacityStore::open(writer(store)));
  // This program outlives the moment at which the store is closed.
  const Holder other(directory, directory.file("other.pcstore"));
  PC_CHECK(mine->close().ok());
  const auto again = CapacityStore::open(writer(store));
  PC_CHECK_MSG(again.ok(), pc_test::status_of(again).to_string());
}

PC_TEST(process, the_probe_refuses_a_number_it_cannot_read) {
  TempDir directory;
  const std::filesystem::path store = directory.file("probe.pcstore");
  { Facility facility(store); }
  const std::filesystem::path out = directory.file("out.txt");
  const std::filesystem::path log = directory.file("log.txt");
  const std::vector<std::string> read = {"read", "--store", store.string(), "--out", out.string()};
  PC_CHECK_EQ(run(pc_test::probe_path(), read, log), 0);
  for (const char* count : {"abc", "-1", "1x", "18446744073709551616"}) {
    std::vector<std::string> wrong = read;
    wrong.insert(wrong.end(), {"--count", count});
    PC_CHECK_EQ(run(pc_test::probe_path(), wrong, log), 2);
  }
  PC_CHECK_EQ(run(pc_test::probe_path(), {"no-such-mode"}, log), 2);
  PC_CHECK_EQ(run(pc_test::probe_path(), {"read", "--no-such-option"}, log), 2);
}

PC_TEST(process, a_run_that_executes_no_case_is_no_success) {
#if defined(_WIN32)
  std::wstring name(32768, L'\0');
  name.resize(::GetModuleFileNameW(nullptr, name.data(), static_cast<DWORD>(name.size())));
  const std::string self = std::filesystem::path(name).string();
#else
  const std::string self = std::filesystem::read_symlink("/proc/self/exe").string();
#endif
  TempDir directory;
  PC_CHECK(run(self, {"no.such.case"}, directory.file("none.txt")) != 0);
  PC_CHECK(run(self, {"--case", "no_such_case"}, directory.file("none.txt")) != 0);
}

#ifdef PC_CLI_EXECUTABLE

PC_TEST(process, arguments_reach_a_program_unchanged) {
  TempDir directory;
  const std::filesystem::path output = directory.file("a folder with blanks.txt");
  // The tool repeats the word it does not know.
  for (const std::string word :
       {"plain", "with blank", "blank and back\\", "a\\\"b c", "say \"it\"", "a&b", "100%PATH%",
        "a|b>c<d", "(x)^y", "it's"}) {
    PC_CHECK_EQ(run(pc_test::cli_path(), {word}, output), 2);
    const std::string text = file_text(output);
    PC_CHECK_MSG(text.find("unknown command '" + word + "'") != std::string::npos,
                 word + " became:\n" + text);
  }
  // An empty argument is an argument.
  PC_CHECK_EQ(run(pc_test::cli_path(), {"", "version"}, output), 2);
}

PC_TEST(process, a_store_owned_by_another_process_can_be_read_and_not_changed) {
  TempDir directory;
  const std::filesystem::path store = directory.file("owned.pcstore");
  {
    Facility facility(store);
    facility.add_domain(DomainBuilder("pdu.a").nominal_watts(1000).usable_watts(1000));
  }
  const Holder owner(directory, store);
  const std::filesystem::path output = directory.file("answer.txt");
  const std::vector<std::string> at = {"--store", store.string()};
  const auto tool = [&](std::vector<std::string> words) {
    words.insert(words.end(), at.begin(), at.end());
    return run(pc_test::cli_path(), words, output);
  };
  PC_CHECK_EQ(tool({"assess", "--domain", "pdu.a", "--as-of-tick", "1", "--read-only"}), 0);
  PC_CHECK_EQ(tool({"assess", "--domain", "pdu.a", "--as-of-tick", "1"}), 0);
  PC_CHECK_EQ(tool({"evaluate", "--id", "x", "--domain", "pdu.a", "--load-w", "1", "--as-of-tick",
                    "1", "--read-only"}),
              0);
  PC_CHECK_EQ(tool({"verify"}), 0);
  PC_CHECK_EQ(tool({"inspect"}), 0);
  for (const std::vector<std::string>& change :
       {std::vector<std::string>{"init", "--tick", "0"},
        std::vector<std::string>{"erase-domain", "--id", "pdu.a", "--as-of-tick", "1",
                                 "--expected-generation", "2"},
        std::vector<std::string>{"revalidate", "--as-of-tick", "1", "--epoch", "4"}}) {
    PC_CHECK_EQ(tool(change), 1);
    PC_CHECK_MSG(file_text(output).find("error=lock_conflict") != std::string::npos,
                 file_text(output));
  }
}

PC_TEST(process, of_several_tools_at_one_generation_exactly_one_commits) {
  TempDir directory;
  const std::filesystem::path store = directory.file("race.pcstore");
  { Facility facility(store); }
  constexpr std::size_t kTools = 6;
  for (std::uint64_t generation = 1; generation <= 4; ++generation) {
    std::vector<int> codes(kTools, -1);
    std::vector<std::thread> threads;
    for (std::size_t index = 0; index < kTools; ++index) {
      threads.emplace_back([&, index] {
        std::string error;
        (void)pc_test::run_captured(
            pc_test::cli_path(),
            {"put-domain", "--store", store.string(), "--id",
             "pdu." + std::to_string(generation) + "." + std::to_string(index), "--nominal-w", "1",
             "--usable-w", "1", "--as-of-tick", "0", "--expected-generation",
             std::to_string(generation)},
            directory.file("race-" + std::to_string(index) + ".txt"), codes[index], error);
      });
    }
    for (std::thread& thread : threads) {
      thread.join();
    }
    for (std::size_t index = 0; index < kTools; ++index) {
      const std::string text = file_text(directory.file("race-" + std::to_string(index) + ".txt"));
      PC_CHECK_MSG(codes[index] == 0 || text.find("error=lock_conflict") != std::string::npos ||
                       text.find("error=stale_generation") != std::string::npos,
                   text);
    }
    PC_CHECK_EQ(std::count(codes.begin(), codes.end(), 0), 1);
  }
  const auto state = PC_REQUIRE_OK(CapacityStore::read_file(store, StoreReadOptions{}));
  PC_CHECK_EQ(state->generation().value(), std::uint64_t{5});
  PC_CHECK_EQ(state->domain_count(), std::size_t{4});
}

#endif

#ifdef PROGRAM_PC_EXAMPLE_PERSISTENCE_RECOVERY

PC_TEST(process, the_recovery_example_removes_nothing_but_its_own_store) {
  TempDir directory;
  write_file(directory.file("notes.txt"), "not mine");
  // The name of the store in the session README shows.
  { Facility facility(directory.file("facility.pcstore")); }
  const std::string before = file_text(directory.file("facility.pcstore"));
  TempDir outputs;
  for (int round = 0; round < 2; ++round) {
    PC_CHECK_EQ(run(PROGRAM_PC_EXAMPLE_PERSISTENCE_RECOVERY, {directory.path().string()},
                    outputs.file("example.txt")),
                0);
    PC_CHECK_EQ(file_text(directory.file("notes.txt")), std::string("not mine"));
    PC_CHECK(file_text(directory.file("facility.pcstore")) == before);
  }
}

#endif

#ifdef PROGRAM_PC_BENCH_CAPACITY

PC_TEST(process, the_benchmark_removes_nothing_it_did_not_create) {
  TempDir directory;
  const std::filesystem::path occupied = directory.file("results");
  write_file(occupied, "not mine");
  // A file stands where the scratch directory would go: nothing can be measured there.
  PC_CHECK_EQ(run(PROGRAM_PC_BENCH_CAPACITY, {occupied.string()}, directory.file("bench.txt")), 1);
  PC_CHECK_EQ(file_text(occupied), std::string("not mine"));
}

#endif
