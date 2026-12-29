// What README promises about the command line tool: every command with its options, its
// answer as key=value lines and as one JSON object, and its exit code. The tool runs as a
// real process; its arguments are given as UTF-8 and reach it unchanged.

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

#include "../../tools/cli_json.cpp"
#include "power_capacity/store.hpp"
#include "support/facility.hpp"
#include "support/test_harness.hpp"

#ifdef PC_CLI_EXECUTABLE

using namespace power_capacity;
using pc_test::TempDir;

namespace {

using Words = std::vector<std::string>;

std::filesystem::path utf8_path(const std::string& text) {
  return std::filesystem::path(std::u8string(text.begin(), text.end()));
}

std::string utf8(const std::filesystem::path& path) {
  const std::u8string text = path.u8string();
  return std::string(text.begin(), text.end());
}

std::string file_text(const std::filesystem::path& path) {
  std::ifstream stream(path, std::ios::binary);
  std::ostringstream text;
  text << stream.rdbuf();
  return text.str();
}

#if defined(_WIN32)
std::string quoted(const std::string& value) {
  std::string text = "\"";
  std::size_t backslashes = 0;
  for (const char character : value) {
    if (character == '\\') {
      ++backslashes;
    } else {
      if (character == '"') {
        text.append(backslashes + 1, '\\');
      }
      backslashes = 0;
    }
    text += character;
  }
  text.append(backslashes, '\\');
  return text + "\"";
}
#endif

using Fields = std::vector<std::pair<std::string, std::string>>;

struct Answer {
  int exit_code = -1;
  std::string text;
  Fields fields;

  std::string field(const std::string& name) const {
    for (const auto& entry : fields) {
      if (entry.first == name) {
        return entry.second;
      }
    }
    return "<absent>";
  }
};

/// Runs the tool to its end. Its standard output is a file, or, when `writable` is false,
/// one that is open for reading only, so that nothing can be written to it.
int start_tool(const Words& words, const std::filesystem::path& output, bool writable) {
#if defined(_WIN32)
  std::string joined = quoted(PC_CLI_EXECUTABLE);
  for (const std::string& word : words) {
    joined += " " + quoted(word);
  }
  std::wstring command = utf8_path(joined).wstring();
  SECURITY_ATTRIBUTES inherit{};
  inherit.nLength = sizeof(inherit);
  inherit.bInheritHandle = TRUE;
  const HANDLE handle = ::CreateFileW(output.wstring().c_str(),
                                      writable ? GENERIC_WRITE : GENERIC_READ, FILE_SHARE_READ,
                                      &inherit, writable ? CREATE_ALWAYS : OPEN_ALWAYS,
                                      FILE_ATTRIBUTE_NORMAL, nullptr);
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESTDHANDLES;
  startup.hStdOutput = handle;
  startup.hStdError = nullptr;
  PROCESS_INFORMATION process{};
  const BOOL created = ::CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE,
                                        CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process);
  ::CloseHandle(handle);
  if (created == 0) {
    return -1;
  }
  DWORD code = 0;
  ::WaitForSingleObject(process.hProcess, INFINITE);
  ::GetExitCodeProcess(process.hProcess, &code);
  ::CloseHandle(process.hThread);
  ::CloseHandle(process.hProcess);
  return static_cast<int>(code);
#else
  std::string program = PC_CLI_EXECUTABLE;
  Words copies = words;
  std::vector<char*> argv = {program.data()};
  for (std::string& word : copies) {
    argv.push_back(word.data());
  }
  argv.push_back(nullptr);
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_addopen(&actions, 1, output.c_str(),
                                   writable ? O_WRONLY | O_CREAT | O_TRUNC : O_RDONLY | O_CREAT,
                                   0644);
  posix_spawn_file_actions_addopen(&actions, 2, "/dev/null", O_WRONLY, 0);
  pid_t pid = 0;
  const int spawned =
      posix_spawn(&pid, program.c_str(), &actions, nullptr, argv.data(), environ);
  posix_spawn_file_actions_destroy(&actions);
  int status = 0;
  if (spawned != 0 || ::waitpid(pid, &status, 0) < 0 || !WIFEXITED(status)) {
    return -1;
  }
  return WEXITSTATUS(status);
#endif
}

bool is_utf8(std::string_view text) {
  for (std::size_t index = 0; index < text.size();) {
    const auto lead = static_cast<unsigned char>(text[index]);
    const std::size_t length = lead < 0x80   ? 1U
                               : lead < 0xC2 ? 0U
                               : lead < 0xE0 ? 2U
                               : lead < 0xF0 ? 3U
                               : lead < 0xF5 ? 4U
                                             : 0U;
    if (length == 0 || index + length > text.size()) {
      return false;
    }
    for (std::size_t next = 1; next < length; ++next) {
      if ((static_cast<unsigned char>(text[index + next]) & 0xC0U) != 0x80U) {
        return false;
      }
    }
    index += length;
  }
  return true;
}

/// Reads one flat JSON object and nothing else. Strings are decoded, every other value is
/// kept as it is written.
class JsonObject {
 public:
  static std::optional<Fields> read(const std::string& text) {
    JsonObject reader(text);
    Fields fields;
    if (!is_utf8(text) || !reader.take('{')) {
      return std::nullopt;
    }
    do {
      std::pair<std::string, std::string> field;
      if (!reader.string(field.first) || !reader.take(':') || !reader.value(field.second)) {
        return std::nullopt;
      }
      fields.push_back(std::move(field));
    } while (reader.take(','));
    if (!reader.take('}')) {
      return std::nullopt;
    }
    reader.blanks();
    if (reader.at_ != text.size()) {
      return std::nullopt;
    }
    return fields;
  }

 private:
  explicit JsonObject(const std::string& text) : text_(text) {}

  void blanks() {
    while (at_ < text_.size() && (text_[at_] == ' ' || text_[at_] == '\n' || text_[at_] == '\r')) {
      ++at_;
    }
  }
  bool take(char wanted) {
    blanks();
    if (at_ >= text_.size() || text_[at_] != wanted) {
      return false;
    }
    ++at_;
    return true;
  }
  bool string(std::string& out) {
    if (!take('"')) {
      return false;
    }
    while (at_ < text_.size() && text_[at_] != '"') {
      const char character = text_[at_++];
      if (static_cast<unsigned char>(character) < 0x20) {
        return false;
      }
      if (character != '\\') {
        out += character;
        continue;
      }
      if (at_ >= text_.size()) {
        return false;
      }
      const char escape = text_[at_++];
      static const std::string from = "\"\\/bfnrt";
      static const std::string to = "\"\\/\b\f\n\r\t";
      const std::size_t known = from.find(escape);
      if (known != std::string::npos) {
        out += to[known];
      } else if (escape == 'u' && at_ + 4 <= text_.size()) {
        out += "\\u" + text_.substr(at_, 4);
        at_ += 4;
      } else {
        return false;
      }
    }
    return take('"');
  }
  bool value(std::string& out) {
    blanks();
    if (at_ < text_.size() && text_[at_] == '"') {
      return string(out);
    }
    const std::size_t end = text_.find_first_of(",\r\n}", at_);
    if (end == std::string::npos || end == at_) {
      return false;
    }
    out = text_.substr(at_, end - at_);
    at_ = end;
    if (out == "null") {
      out = "unknown";
      return true;
    }
    if (out == "true" || out == "false") {
      return true;
    }
    const std::size_t digits = out[0] == '-' ? 1U : 0U;
    return digits < out.size() &&
           out.find_first_not_of("0123456789.", digits) == std::string::npos &&
           out.find('.') != digits && (out[digits] != '0' || out.size() == digits + 1 || out[digits + 1] == '.');
  }

  const std::string& text_;
  std::size_t at_ = 0;
};

Fields line_fields(const std::string& text) {
  Fields fields;
  std::istringstream lines(text);
  std::string line;
  while (std::getline(lines, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    const std::size_t equals = line.find('=');
    PC_CHECK_MSG(equals != std::string::npos, "not a field: '" + line + "' in\n" + text);
    fields.emplace_back(line.substr(0, equals),
                        equals == std::string::npos ? std::string() : line.substr(equals + 1));
  }
  return fields;
}

/// One store in a directory of its own, and the tool on it.
class Tool {
 public:
  explicit Tool(const std::string& name = "tool.pcstore")
      : store_(directory_.path() / utf8_path(name)), output_(outputs_.path() / "answer.txt") {}

  const std::filesystem::path& store() const { return store_; }
  const TempDir& directory() const { return directory_; }

  /// The bare words. Every answer with fields is read, and no field may appear twice.
  Answer raw(const Words& words) {
    Answer answer;
    answer.exit_code = start_tool(words, output_, true);
    answer.text = file_text(output_);
    if (answer.text.rfind("power-capacity ", 0) == 0) {
      return answer;  // the usage text
    }
    if (!answer.text.empty() && answer.text.front() == '{') {
      const std::optional<Fields> fields = JsonObject::read(answer.text);
      PC_CHECK_MSG(fields.has_value(), "not one JSON object:\n" + answer.text);
      answer.fields = fields.value_or(Fields{});
    } else {
      answer.fields = line_fields(answer.text);
    }
    std::set<std::string> names;
    for (const auto& field : answer.fields) {
      PC_CHECK_MSG(names.insert(field.first).second,
                   "the field '" + field.first + "' appears twice:\n" + answer.text);
    }
    return answer;
  }

  Answer operator()(Words words) {
    words.push_back("--store");
    words.push_back(utf8(store_));
    return raw(words);
  }

  int unwritable(Words words) {
    words.push_back("--store");
    words.push_back(utf8(store_));
    return start_tool(words, outputs_.path() / "read-only.txt", false);
  }

  std::shared_ptr<const CapacityState> state() const {
    return PC_REQUIRE_OK(CapacityStore::read_file(store_, StoreReadOptions{}));
  }

 private:
  TempDir directory_;
  TempDir outputs_;
  std::filesystem::path store_;
  std::filesystem::path output_;
};

Words operator+(Words left, const Words& right) {
  left.insert(left.end(), right.begin(), right.end());
  return left;
}

const Words kEvidence = {"--evidence-id",   "ev.1", "--evidence-source",  "source.el",
                         "--observed-tick", "0",    "--valid-until-tick", "1000"};

Words put_domain(const std::string& id, std::uint64_t generation) {
  return Words{"put-domain", "--id",         id,   "--nominal-w",           "1000",
               "--usable-w", "1000",         "--as-of-tick",                "10",
               "--expected-generation",      std::to_string(generation)};
}

/// The same command line without one option and its value.
Words without(const Words& words, const std::string& option) {
  Words rest;
  for (std::size_t index = 0; index < words.size(); ++index) {
    if (words[index] == option) {
      ++index;
    } else {
      rest.push_back(words[index]);
    }
  }
  return rest;
}

#define EXPECT_ANSWER(answer, code)                                                       \
  PC_CHECK_MSG((answer).exit_code == (code),                                              \
               "exit " + std::to_string((answer).exit_code) + ", answer:\n" + (answer).text)

#define EXPECT_ERROR(answer, code, token)                                                 \
  do {                                                                                    \
    const Answer& pc_answer = (answer);                                                   \
    EXPECT_ANSWER(pc_answer, code);                                                       \
    PC_CHECK_MSG(pc_answer.field("ok") == "false" && pc_answer.field("error") == (token), \
                 pc_answer.text);                                                         \
  } while (false)

}  // namespace

// --- the documented session --------------------------------------------------------------

PC_TEST(tool, the_readme_session_gives_the_printed_answer) {
  Tool tool("facility.pcstore");
  EXPECT_ANSWER(tool({"init", "--tick", "0"}), 0);
  const Answer put = tool({"put-domain", "--id", "utility.feed.a", "--kind", "utility_feed",
                           "--nominal-w", "12000000", "--usable-w", "11400000", "--derate-bp",
                           "9000", "--reserve-mode", "ratio", "--reserve-bp", "1500",
                           "--evidence-id", "ev.1", "--evidence-source", "source.electrical",
                           "--observed-tick", "0", "--valid-until-tick", "100000", "--as-of-tick",
                           "10", "--expected-generation", "1"});
  EXPECT_ANSWER(put, 0);
  PC_CHECK_EQ(put.field("generation"), std::string("2"));
  const Answer answer =
      tool({"assess", "--domain", "utility.feed.a", "--as-of-tick", "100", "--read-only"});
  EXPECT_ANSWER(answer, 0);
  // floor(11400000 * 0.9) = 10260000, less 15 percent of it.
  PC_CHECK_EQ(answer.field("allocatable_w"), std::string("8721000.000"));
}

PC_TEST(tool, every_command_of_the_table_does_what_it_says) {
  Tool tool;
  EXPECT_ANSWER(tool.raw({"version"}), 0);
  EXPECT_ANSWER(tool({"init", "--tick", "5"}), 0);
  std::uint64_t generation = 1;
  const auto change = [&](Words words) {
    const Answer answer = tool(
        words + Words{"--as-of-tick", "10", "--expected-generation", std::to_string(generation)});
    EXPECT_ANSWER(answer, 0);
    PC_CHECK_EQ(answer.field("generation"), std::to_string(++generation));
    PC_CHECK_EQ(answer.field("already_applied"), std::string("false"));
  };
  for (const char* id : {"pdu.a", "pdu.b", "pdu.c"}) {
    change(Words{"put-domain", "--id", id, "--nominal-w", "1000", "--usable-w", "900"} + kEvidence);
  }
  change(Words{"put-load", "--id", "load.a", "--domain", "pdu.a", "--load-w", "100", "--authority",
               "authority.x", "--class", "protected"} +
         kEvidence);
  change(Words{"put-group", "--id", "group.a", "--member", "pdu.b", "--member", "pdu.c",
               "--tolerance", "1", "--policy-authority", "authority.p"} +
         kEvidence);
  change({"advance-source", "--source", "source.x", "--to-generation", "4", "--expect-source",
          "source.x=0"});
  {
    const auto state = tool.state();
    PC_CHECK_EQ(state->domain_count(), std::size_t{3});
    PC_CHECK_EQ(state->load_count(), std::size_t{1});
    PC_CHECK_EQ(state->group_count(), std::size_t{1});
    PC_CHECK_EQ(state->source_count(), std::size_t{1});
  }
  EXPECT_ANSWER(tool({"verify"}), 0);
  EXPECT_ANSWER(tool({"inspect"}), 0);
  EXPECT_ANSWER(tool({"status", "--as-of-tick", "10"}), 0);
  EXPECT_ANSWER(tool({"revalidate", "--as-of-tick", "10"}), 0);
  const Answer assessed = tool({"assess", "--domain", "pdu.a", "--as-of-tick", "10"});
  EXPECT_ANSWER(assessed, 0);
  PC_CHECK_EQ(assessed.field("allocatable_w"), std::string("800.000"));
  const Answer evaluated = tool({"evaluate", "--id", "load.new", "--domain", "pdu.a", "--load-w",
                                 "801", "--as-of-tick", "10"});
  EXPECT_ANSWER(evaluated, 0);
  PC_CHECK_EQ(evaluated.field("verdict"), std::string("refused"));
  change({"erase-group", "--id", "group.a"});
  change({"erase-load", "--id", "load.a"});
  change({"erase-domain", "--id", "pdu.a"});
  PC_CHECK_EQ(tool.state()->domain_count(), std::size_t{2});
}

PC_TEST(tool, help_and_version_are_answered_as_options_too) {
  Tool tool;
  const Answer help = tool.raw({"--help"});
  EXPECT_ANSWER(help, 0);
  PC_CHECK(help.text.find("Usage: power-capacity") != std::string::npos);
  const Answer version = tool.raw({"--version"});
  EXPECT_ANSWER(version, 0);
  PC_CHECK_EQ(version.field("name"), std::string("power-capacity"));
  EXPECT_ANSWER(tool.raw({}), 2);
}

// --- the authority binding -----------------------------------------------------------------

PC_TEST(tool, revalidate_moves_the_binding_and_the_old_one_is_refused) {
  Tool tool;
  EXPECT_ANSWER(tool({"init", "--tick", "0"}), 0);
  const Answer refused = tool(put_domain("pdu.a", 1) + Words{"--epoch", "3"});
  EXPECT_ERROR(refused, 1, "stale_authority");
  PC_CHECK(refused.field("message").find("revalidate") != std::string::npos);

  const Answer moved =
      tool({"revalidate", "--epoch", "3", "--incarnation", "2", "--as-of-tick", "10"});
  EXPECT_ANSWER(moved, 0);
  PC_CHECK_EQ(moved.field("epoch"), std::string("3"));
  PC_CHECK_EQ(moved.field("incarnation"), std::string("2"));
  PC_CHECK_EQ(moved.field("generation"), std::string("2"));
  PC_CHECK_EQ(tool.state()->epoch().value(), std::uint64_t{3});
  PC_CHECK_EQ(tool.state()->generation().value(), std::uint64_t{2});

  EXPECT_ERROR(tool(put_domain("pdu.a", 2) + Words{"--epoch", "0", "--incarnation", "0"}), 1,
               "stale_authority");
  EXPECT_ANSWER(tool(put_domain("pdu.a", 2) + Words{"--epoch", "3", "--incarnation", "2"}), 0);
  // Not given means the binding the store already accepts.
  EXPECT_ANSWER(tool(put_domain("pdu.b", 3)), 0);
  EXPECT_ERROR(tool({"revalidate", "--epoch", "2", "--as-of-tick", "10"}), 1, "stale_authority");
  EXPECT_ERROR(tool({"revalidate", "--epoch", "9", "--as-of-tick", "10", "--expected-generation",
                     "3"}),
               1, "stale_generation");
  PC_CHECK_EQ(tool.state()->generation().value(), std::uint64_t{4});
}

PC_TEST(tool, revalidate_keeps_the_binding_it_is_not_given) {
  Tool tool;
  EXPECT_ANSWER(tool({"init", "--tick", "0", "--epoch", "5", "--incarnation", "3"}), 0);
  const Answer same = tool({"revalidate", "--as-of-tick", "10"});
  EXPECT_ANSWER(same, 0);
  PC_CHECK_EQ(same.field("epoch"), std::string("5"));
  PC_CHECK_EQ(same.field("incarnation"), std::string("3"));
  PC_CHECK_EQ(same.field("generation"), std::string("1"));
}

PC_TEST(tool, status_describes_a_store_without_an_instant) {
  Tool tool;
  EXPECT_ANSWER(tool({"init", "--tick", "0"}), 0);
  const Answer recovered = tool({"status"});
  EXPECT_ANSWER(recovered, 0);
  PC_CHECK_EQ(recovered.field("lifecycle"), std::string("recovered_pending_revalidation"));
  const Answer qualified = tool({"status", "--as-of-tick", "7"});
  EXPECT_ANSWER(qualified, 0);
  PC_CHECK_EQ(qualified.field("lifecycle"), std::string("current"));
  PC_CHECK_EQ(qualified.field("qualified_at"), std::string("7"));
  EXPECT_ERROR(tool({"status", "--epoch", "1"}), 1, "stale_authority");
  EXPECT_ERROR(tool({"status", "--as-of-tick", "7", "--expected-generation", "2"}), 1,
               "stale_generation");
}

// --- preconditions -------------------------------------------------------------------------

PC_TEST(tool, a_retry_with_its_key_is_answered_although_the_generation_moved_on) {
  Tool tool;
  EXPECT_ANSWER(tool({"init", "--tick", "0"}), 0);
  const Words change = put_domain("pdu.a", 1) + Words{"--idempotency-key", "attempt-1"};
  const Answer first = tool(change);
  EXPECT_ANSWER(first, 0);
  PC_CHECK_EQ(first.field("already_applied"), std::string("false"));
  EXPECT_ANSWER(tool(put_domain("pdu.b", 2)), 0);
  const Answer again = tool(change);
  EXPECT_ANSWER(again, 0);
  PC_CHECK_EQ(again.field("already_applied"), std::string("true"));
  PC_CHECK_EQ(again.field("generation"), std::string("2"));
  EXPECT_ERROR(tool(put_domain("pdu.c", 1) + Words{"--idempotency-key", "attempt-2"}), 1,
               "stale_generation");
  PC_CHECK_EQ(tool.state()->generation().value(), std::uint64_t{3});
}

PC_TEST(tool, an_expected_store_identity_is_compared_by_every_command) {
  Tool tool;
  const std::string expected(32, 'a');
  const std::string other(32, 'b');
  const std::vector<Words> commands = {{"init", "--tick", "0"},
                                       {"verify"},
                                       {"inspect"},
                                       {"status", "--as-of-tick", "1"},
                                       {"revalidate", "--as-of-tick", "1"},
                                       {"assess", "--domain", "pdu.a", "--as-of-tick", "1"},
                                       put_domain("pdu.b", 2)};
  // An identity that is none creates nothing under another one.
  EXPECT_ERROR(tool({"init", "--tick", "0", "--store-id", "not-an-identity"}), 1,
               "invalid_argument");
  PC_CHECK(!std::filesystem::exists(tool.store()));
  EXPECT_ANSWER(tool({"init", "--tick", "0", "--store-id", expected}), 0);
  EXPECT_ANSWER(tool(put_domain("pdu.a", 1) + kEvidence), 0);
  for (const Words& command : commands) {
    EXPECT_ERROR(tool(command + Words{"--store-id", other}), 1, "stale_authority");
    EXPECT_ERROR(tool(command + Words{"--store-id", expected + "0"}), 1, "invalid_argument");
    EXPECT_ANSWER(tool(command + Words{"--store-id", expected}), 0);
  }
}

PC_TEST(tool, a_source_stands_for_one_generation) {
  Tool tool;
  EXPECT_ANSWER(tool({"init", "--tick", "0"}), 0);
  const Answer two = tool(put_domain("pdu.a", 1) +
                          Words{"--expect-source", "source.a=7", "--expect-source", "source.a=0"});
  EXPECT_ERROR(two, 1, "invalid_argument");
  EXPECT_ERROR(tool(put_domain("pdu.a", 1) + Words{"--expect-source", "source.a=0",
                                                   "--advance-source", "source.a=1",
                                                   "--advance-source", "source.a=2"}),
               1, "invalid_argument");
  for (const char* pair : {"source.a", "=1", "source.a=", "source.a=x", "source.a=-1",
                           "source.a=1=2", "source a=1", "source.a= 1"}) {
    EXPECT_ERROR(tool(put_domain("pdu.a", 1) + Words{"--expect-source", pair}), 1,
                 "invalid_argument");
  }
  PC_CHECK_EQ(tool.state()->generation().value(), std::uint64_t{1});
  EXPECT_ANSWER(tool(put_domain("pdu.a", 1) +
                     Words{"--expect-source", "source.a=0", "--expect-source", "source.b=0",
                           "--advance-source", "source.a=5", "--advance-source", "source.b=6"}),
                0);
  PC_CHECK_EQ(tool.state()->source_count(), std::size_t{2});
  EXPECT_ERROR(tool(put_domain("pdu.b", 2) + Words{"--expect-source", "source.a=4"}), 1,
               "stale_source_generation");
}

// --- the command line ----------------------------------------------------------------------

PC_TEST(tool, an_option_the_command_does_not_read_is_a_usage_error) {
  Tool tool;
  EXPECT_ANSWER(tool({"init", "--tick", "0"}), 0);
  const std::vector<Words> wrong = {
      put_domain("pdu.a", 1) + Words{"--read-only"},
      put_domain("pdu.a", 1) + Words{"--usable", "5"},
      put_domain("pdu.a", 1) + Words{"--tolerance", "1"},
      put_domain("pdu.a", 1) + Words{"--must-exist=no"},
      put_domain("pdu.a", 1) + Words{"--must-exist", "--must-not-exist"},
      put_domain("pdu.a", 1) + Words{"--tick", "4"},
      put_domain("pdu.a", 1) + Words{"pdu.b"},
      {"verify", "--epoch", "7"},
      {"inspect", "--expected-generation", "9"},
      {"assess", "--domain", "pdu.a", "--as-of-tick", "1", "--idempotency-key", "k"},
      {"assess", "--domain", "pdu.a", "--as-of-tick", "1", "--read-only=no"},
      {"erase-domain", "--id", "pdu.a", "--as-of-tick", "1", "--expected-generation", "1",
       "--must-exist"},
  };
  for (const Words& words : wrong) {
    EXPECT_ERROR(tool(words), 2, "invalid_argument");
  }
  PC_CHECK_EQ(tool.state()->generation().value(), std::uint64_t{1});
}

PC_TEST(tool, an_option_without_its_value_is_a_usage_error) {
  Tool tool;
  EXPECT_ANSWER(tool({"init", "--tick", "0"}), 0);
  for (const char* option : {"--label", "--expect-source", "--advance-source", "--parent",
                             "--idempotency-key", "--evidence-id", "--store-id"}) {
    // The next word is another option, or there is none.
    EXPECT_ERROR(tool(put_domain("pdu.a", 1) + Words{option}), 2, "invalid_argument");
    EXPECT_ERROR(tool.raw(put_domain("pdu.a", 1) + Words{"--store", utf8(tool.store()), option}), 2,
                 "invalid_argument");
  }
  EXPECT_ERROR(tool.raw({"inspect", "--store"}), 2, "invalid_argument");
  PC_CHECK_EQ(tool.state()->generation().value(), std::uint64_t{1});
  EXPECT_ANSWER(tool(put_domain("pdu.a", 1) + Words{"--label=--spare--"}), 0);
  const auto state = tool.state();
  const PowerDomain* domain = state->find_domain(PC_REQUIRE_OK(DomainId::parse("pdu.a", 128)));
  PC_CHECK(domain != nullptr && domain->label == "--spare--");
}

PC_TEST(tool, an_option_given_twice_is_a_usage_error) {
  Tool tool;
  EXPECT_ANSWER(tool({"init", "--tick", "0"}), 0);
  const std::vector<Words> second = {
      {"--expected-generation", "1"}, {"--nominal-w", "2000"},  {"--id", "pdu.b"},
      {"--as-of-tick", "11"},         {"--usable-w", "1000"},   {"--store", "another.pcstore"},
      {"--epoch", "0", "--epoch", "0"},
      {"--idempotency-key", "a", "--idempotency-key", "b"}};
  for (const Words& words : second) {
    EXPECT_ERROR(tool(put_domain("pdu.a", 1) + words), 2, "invalid_argument");
  }
  PC_CHECK_EQ(tool.state()->generation().value(), std::uint64_t{1});
}

PC_TEST(tool, a_missing_required_option_is_a_usage_error) {
  Tool tool;
  EXPECT_ERROR(tool.raw({"init", "--tick", "0"}), 2, "invalid_argument");
  EXPECT_ERROR(tool({"init"}), 2, "invalid_argument");
  EXPECT_ANSWER(tool({"init", "--tick", "0"}), 0);
  const auto each = [&](const Words& words, const std::vector<std::string>& options) {
    for (const std::string& option : options) {
      EXPECT_ERROR(tool(without(words, option)), 2, "invalid_argument");
    }
  };
  each(put_domain("pdu.a", 1),
       {"--id", "--nominal-w", "--usable-w", "--as-of-tick", "--expected-generation"});
  each({"put-load", "--id", "load.a", "--domain", "pdu.a", "--load-w", "1", "--authority", "x",
        "--as-of-tick", "1", "--expected-generation", "1"},
       {"--id", "--domain", "--load-w", "--authority", "--expected-generation"});
  each({"put-group", "--id", "group.a", "--member", "pdu.a", "--tolerance", "1",
        "--policy-authority", "x", "--as-of-tick", "1", "--expected-generation", "1"},
       {"--tolerance", "--policy-authority"});
  EXPECT_ERROR(tool({"put-group", "--id", "group.a", "--member", "pdu.a", "--tolerance", "1",
                     "--policy-authority", "x", "--as-of-tick", "1", "--expected-generation", "1"}),
               2, "invalid_argument");
  each({"advance-source", "--source", "s", "--to-generation", "1", "--as-of-tick", "1",
        "--expected-generation", "1"},
       {"--source", "--to-generation"});
  each({"evaluate", "--id", "x", "--domain", "pdu.a", "--load-w", "1", "--as-of-tick", "1"},
       {"--id", "--domain", "--load-w", "--as-of-tick"});
  EXPECT_ERROR(tool({"assess", "--domain", "pdu.a"}), 2, "invalid_argument");
  EXPECT_ERROR(tool({"revalidate"}), 2, "invalid_argument");
}

PC_TEST(tool, numbers_are_read_completely_or_refused) {
  Tool tool;
  EXPECT_ANSWER(tool({"init", "--tick", "0"}), 0);
  for (const char* number : {" 1000", "\t1000", "1000 ", "1000.0", "0x3e8", "1e3", "1,000", "-",
                             "+", "--", "ten", "1_000", "9223372036854775808",
                             "99999999999999999999999"}) {
    EXPECT_ERROR(tool(without(put_domain("pdu.a", 1), "--nominal-w") +
                      Words{std::string("--nominal-w=") + number}),
                 2, "invalid_argument");
  }
  for (const char* generation : {"-1", " 1", "1.0", "18446744073709551616"}) {
    EXPECT_ERROR(tool(without(put_domain("pdu.a", 1), "--expected-generation") +
                      Words{"--expected-generation", generation}),
                 2, "invalid_argument");
  }
  EXPECT_ERROR(tool({"assess", "--domain", "pdu.a", "--as-of-tick", "-1"}), 2, "invalid_argument");
  PC_CHECK_EQ(tool.state()->generation().value(), std::uint64_t{1});
  EXPECT_ANSWER(tool(without(put_domain("pdu.a", 1), "--nominal-w") + Words{"--nominal-w", "01000"}),
                0);
}

PC_TEST(tool, a_tolerance_beyond_32_bits_is_not_cut_to_a_small_one) {
  Tool tool;
  EXPECT_ANSWER(tool({"init", "--tick", "0"}), 0);
  EXPECT_ANSWER(tool(put_domain("pdu.a", 1)), 0);
  EXPECT_ANSWER(tool(put_domain("pdu.b", 2)), 0);
  EXPECT_ERROR(tool({"put-group", "--id", "group.a", "--member", "pdu.a", "--member", "pdu.b",
                     "--tolerance", "4294967297", "--policy-authority", "x", "--as-of-tick", "1",
                     "--expected-generation", "3"}),
               1, "limit_exceeded");
  PC_CHECK_EQ(tool.state()->group_count(), std::size_t{0});
}

PC_TEST(tool, an_epoch_is_given_in_the_whole_range_it_is_printed_in) {
  Tool tool;
  const std::string last = "18446744073709551615";
  const Answer created =
      tool({"init", "--tick", "0", "--epoch", last, "--incarnation", "9223372036854775808"});
  EXPECT_ANSWER(created, 0);
  PC_CHECK_EQ(created.field("epoch"), last);
  EXPECT_ANSWER(tool(put_domain("pdu.a", 1) + Words{"--epoch", last}), 0);
}

PC_TEST(tool, watts_at_the_ends_of_the_range) {
  Tool tool;
  EXPECT_ANSWER(tool({"init", "--tick", "0"}), 0);
  const auto nominal = [&](const std::string& id, const std::string& watts, std::uint64_t at) {
    return tool({"put-domain", "--id", id, "--nominal-w", watts, "--usable-w", watts,
                 "--as-of-tick", "0", "--expected-generation", std::to_string(at)});
  };
  // 100 GW is the largest single declaration.
  EXPECT_ERROR(nominal("pdu.a", "100000000001", 1), 1, "limit_exceeded");
  EXPECT_ERROR(nominal("pdu.a", "9223372036854775", 1), 1, "limit_exceeded");
  EXPECT_ERROR(nominal("pdu.a", "9223372036854776", 1), 1, "limit_exceeded");
  EXPECT_ERROR(nominal("pdu.a", "9223372036854775807", 1), 1, "limit_exceeded");
  EXPECT_ERROR(nominal("pdu.a", "-1", 1), 1, "invalid_argument");
  EXPECT_ANSWER(nominal("pdu.a", "100000000000", 1), 0);
  EXPECT_ANSWER(nominal("pdu.b", "0", 2), 0);
  PC_CHECK_EQ(tool.state()
                  ->derivation_of(PC_REQUIRE_OK(DomainId::parse("pdu.a", 128)))
                  ->nominal.milliwatts(),
              std::int64_t{100000000000000});
}

PC_TEST(tool, evidence_options_are_given_together_or_not_at_all) {
  Tool tool;
  EXPECT_ANSWER(tool({"init", "--tick", "0"}), 0);
  for (const char* option :
       {"--evidence-id", "--evidence-source", "--observed-tick", "--valid-until-tick"}) {
    EXPECT_ERROR(tool(put_domain("pdu.a", 1) + without(kEvidence, option)), 2, "invalid_argument");
  }
  EXPECT_ERROR(tool(put_domain("pdu.a", 1) + Words{"--revision", "3"}), 2, "invalid_argument");
  EXPECT_ERROR(tool(put_domain("pdu.a", 1) + Words{"--evidence-generation", "3"}), 2,
               "invalid_argument");
  PC_CHECK_EQ(tool.state()->generation().value(), std::uint64_t{1});
  EXPECT_ANSWER(tool(put_domain("pdu.a", 1) + kEvidence + Words{"--revision", "3"}), 0);
  const auto state = tool.state();
  const PowerDomain* domain = state->find_domain(PC_REQUIRE_OK(DomainId::parse("pdu.a", 128)));
  PC_CHECK(domain != nullptr && domain->evidence.has_value() &&
           domain->evidence->revision.value() == 3);
}

PC_TEST(tool, unknown_words_of_an_enumeration_are_refused) {
  Tool tool;
  EXPECT_ANSWER(tool({"init", "--tick", "0"}), 0);
  for (const char* option : {"--kind", "--reserve-mode", "--state", "--cause"}) {
    EXPECT_ERROR(tool(put_domain("pdu.a", 1) + Words{option, "Pdu"}), 1, "invalid_argument");
    EXPECT_ERROR(tool(put_domain("pdu.a", 1) + Words{option, ""}), 1, "invalid_argument");
  }
  PC_CHECK_EQ(tool.state()->generation().value(), std::uint64_t{1});
}

PC_TEST(tool, put_domain_replaces_the_whole_record) {
  Tool tool;
  EXPECT_ANSWER(tool({"init", "--tick", "0"}), 0);
  EXPECT_ANSWER(tool(put_domain("pdu.a", 1) + kEvidence + Words{"--label", "first", "--kind", "pdu"}),
                0);
  EXPECT_ERROR(tool(put_domain("pdu.a", 2) + Words{"--must-not-exist"}), 1, "already_exists");
  EXPECT_ANSWER(tool(put_domain("pdu.a", 2) + Words{"--must-exist"}), 0);
  const auto state = tool.state();
  const PowerDomain* domain = state->find_domain(PC_REQUIRE_OK(DomainId::parse("pdu.a", 128)));
  PC_CHECK(domain != nullptr && domain->label.empty() && !domain->evidence.has_value() &&
           domain->kind == DomainKind::Other);
}

// --- answers -------------------------------------------------------------------------------

PC_TEST(tool, an_unknown_value_is_never_printed_as_a_number) {
  Tool tool;
  EXPECT_ANSWER(tool({"init", "--tick", "0"}), 0);
  EXPECT_ANSWER(tool(put_domain("pdu.a", 1)), 0);
  const Answer answer = tool({"assess", "--domain", "pdu.a", "--as-of-tick", "10"});
  EXPECT_ANSWER(answer, 0);
  PC_CHECK_EQ(answer.field("known"), std::string("false"));
  PC_CHECK_EQ(answer.field("reason"), std::string("evidence_missing"));
  for (const auto& field : answer.fields) {
    if (field.first.size() > 2 && field.first.substr(field.first.size() - 2) == "_w") {
      PC_CHECK_MSG(field.second == "unknown", field.first + "=" + field.second);
    }
  }
  const Answer verdict = tool({"evaluate", "--id", "load.a", "--domain", "pdu.a", "--load-w", "1",
                               "--as-of-tick", "10"});
  EXPECT_ANSWER(verdict, 0);
  PC_CHECK_EQ(verdict.field("verdict"), std::string("indeterminate"));
}

PC_TEST(tool, json_holds_the_same_fields_as_the_lines) {
  Tool tool;
  EXPECT_ANSWER(tool({"init", "--tick", "0"}), 0);
  EXPECT_ANSWER(tool(put_domain("pdu.root", 1) + kEvidence), 0);
  EXPECT_ANSWER(tool(put_domain("pdu.a", 2) + kEvidence + Words{"--parent", "pdu.root"}), 0);
  EXPECT_ANSWER(tool(put_domain("pdu.b", 3) + kEvidence + Words{"--parent", "pdu.root"}), 0);
  EXPECT_ANSWER(tool({"put-group", "--id", "group.a", "--member", "pdu.a", "--member", "pdu.b",
                      "--tolerance", "1", "--policy-authority", "x", "--as-of-tick", "1",
                      "--expected-generation", "4"}),
                0);
  const std::vector<Words> questions = {
      {"version"},
      {"verify"},
      {"inspect"},
      {"assess", "--domain", "pdu.a", "--as-of-tick", "10"},
      {"assess", "--domain", "pdu.a", "--as-of-tick", "5000"},
      {"assess", "--domain", "pdu.x", "--as-of-tick", "10"},
      {"assess", "--domain", "pdu/x", "--as-of-tick", "10"},
      {"evaluate", "--id", "load.a", "--domain", "pdu.a", "--load-w", "1", "--as-of-tick", "10"},
      {"evaluate", "--id", "load.a", "--domain", "pdu.a", "--load-w", "1", "--as-of-tick", "5000"},
      {"revalidate", "--as-of-tick", "10"},
      {"no \"such\" \\command\\"}};
  for (const Words& question : questions) {
    const Answer lines = tool(question);
    const Answer object = tool(question + Words{"--json"});
    PC_CHECK_EQ(lines.exit_code, object.exit_code);
    PC_CHECK_MSG(object.text.rfind("{", 0) == 0, object.text);
    PC_CHECK_MSG(lines.fields == object.fields, lines.text + "\n" + object.text);
  }
}

PC_TEST(tool, json_text_is_utf8_whatever_a_value_holds) {
  // Every byte that begins or continues no character is replaced, every character is kept.
  const std::string kept = "a\xC3\xA9\xE6\x97\xA5\xF0\x9F\x94\x8C\x7F";
  PC_CHECK_EQ(cli::json_escape(kept), kept);
  PC_CHECK_EQ(cli::json_escape("x\xFFy"), std::string("x\\ufffdy"));
  PC_CHECK_EQ(cli::json_escape("\xC3"), std::string("\\ufffd"));
  PC_CHECK_EQ(cli::json_escape("\xC0\xAF"), std::string("\\ufffd\\ufffd"));
  PC_CHECK_EQ(cli::json_escape("\xED\xA0\x80"), std::string("\\ufffd\\ufffd\\ufffd"));
  PC_CHECK_EQ(cli::json_escape(std::string("\"\\\n\x01\0", 5)),
              std::string("\\\"\\\\\\n\\u0001\\u0000"));

  Tool tool;
  const Answer answer = tool({"caf\xC3\xA9", "--json"});
  EXPECT_ERROR(answer, 2, "unsupported");
  PC_CHECK_MSG(answer.field("message").find("caf\xC3\xA9") != std::string::npos, answer.text);
}

PC_TEST(tool, a_value_never_ends_its_line) {
  Tool tool;
  const Answer answer = tool({"init", "--tick", "0\ngeneration=99\r\nok=true"});
  PC_CHECK(answer.exit_code != 0);
  PC_CHECK_EQ(answer.fields.size(), std::size_t{3});
  PC_CHECK_EQ(answer.field("generation"), std::string("<absent>"));
  PC_CHECK(!std::filesystem::exists(tool.store()));
}

PC_TEST(tool, paths_and_labels_may_hold_any_character) {
  const std::string label = "caf\xC3\xA9 \xE6\x97\xA5\xE6\x9C\xAC";
  Tool tool("caf\xC3\xA9 \xE6\x97\xA5\xE6\x9C\xAC.pcstore");
  const Answer created = tool({"init", "--tick", "0"});
  EXPECT_ANSWER(created, 0);
  PC_CHECK_EQ(created.field("store"), utf8(tool.store()));
  PC_CHECK(std::filesystem::exists(tool.store()));
  if (!std::filesystem::exists(tool.store())) {
    return;
  }
  EXPECT_ANSWER(tool(put_domain("pdu.a", 1) + Words{"--label", label}), 0);
  const auto state = tool.state();
  const PowerDomain* domain = state->find_domain(PC_REQUIRE_OK(DomainId::parse("pdu.a", 128)));
  PC_CHECK(domain != nullptr && domain->label == label);
}

PC_TEST(tool, an_answer_that_cannot_be_written_is_no_success) {
  Tool tool;
  EXPECT_ANSWER(tool({"init", "--tick", "0"}), 0);
  PC_CHECK_EQ(tool.unwritable({"verify"}), 1);
  PC_CHECK_EQ(tool.unwritable({"inspect", "--json"}), 1);
  PC_CHECK_EQ(tool.unwritable({"version"}), 1);
  PC_CHECK_EQ(tool.unwritable({"help"}), 1);
  // A refusal keeps its own code.
  PC_CHECK_EQ(tool.unwritable({"frobnicate"}), 2);
}

PC_TEST(tool, a_refused_or_reading_command_leaves_nothing_behind) {
  Tool tool;
  const std::vector<Words> commands = {
      {"verify"},
      {"inspect"},
      {"status", "--as-of-tick", "1"},
      {"revalidate", "--as-of-tick", "1"},
      {"assess", "--domain", "pdu.a", "--as-of-tick", "1", "--read-only"},
      {"evaluate", "--id", "x", "--domain", "pdu.a", "--load-w", "1", "--as-of-tick", "1"},
      put_domain("pdu.a", 1),
      {"erase-domain", "--id", "pdu.a", "--as-of-tick", "1", "--expected-generation", "1"},
      {"init"},
      {"init", "--tick", "-1"},
  };
  for (const Words& command : commands) {
    const Answer answer = tool(command);
    PC_CHECK_MSG(answer.exit_code == 1 || answer.exit_code == 2, answer.text);
    PC_CHECK_MSG(tool.directory().entry_count() == 0,
                 command.front() + " left something in the directory of a store that is not there");
  }
  const std::filesystem::path missing = tool.directory().path() / "missing" / "a.pcstore";
  EXPECT_ERROR(tool.raw({"init", "--tick", "0", "--store", utf8(missing)}), 1, "not_found");
  PC_CHECK_EQ(tool.directory().entry_count(), std::size_t{0});
}

#endif
