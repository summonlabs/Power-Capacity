#include "cli_json.hpp"

#include <cstddef>
#include <cstdio>
#include <string>

namespace power_capacity::cli {
namespace {

std::string format_milliwatts(std::int64_t milliwatts) {
  const bool negative = milliwatts < 0;
  const std::uint64_t magnitude =
      negative ? (~static_cast<std::uint64_t>(milliwatts) + 1ULL)
               : static_cast<std::uint64_t>(milliwatts);
  const std::uint64_t whole = magnitude / 1000ULL;
  const std::uint64_t fraction = magnitude % 1000ULL;
  std::string text;
  if (negative) {
    text.push_back('-');
  }
  text += std::to_string(whole);
  text.push_back('.');
  for (int index = 2; index >= 0; --index) {
    const std::uint64_t divisor = (index == 2) ? 100ULL : (index == 1 ? 10ULL : 1ULL);
    text.push_back(static_cast<char>('0' + ((fraction / divisor) % 10ULL)));
  }
  return text;
}

/// Length of the well-formed UTF-8 sequence at the start of `text`, or zero.
std::size_t utf8_sequence_length(std::string_view text) {
  const auto byte = [text](std::size_t index) -> unsigned {
    return index < text.size() ? static_cast<unsigned char>(text[index]) : 0U;
  };
  const unsigned lead = byte(0);
  std::size_t length = 0;
  unsigned lowest = 0x80;
  unsigned highest = 0xBF;
  if (lead < 0x80) {
    return 1;
  }
  if (lead >= 0xC2 && lead <= 0xDF) {
    length = 2;
  } else if (lead >= 0xE0 && lead <= 0xEF) {
    length = 3;
    lowest = lead == 0xE0 ? 0xA0U : 0x80U;
    highest = lead == 0xED ? 0x9FU : 0xBFU;
  } else if (lead >= 0xF0 && lead <= 0xF4) {
    length = 4;
    lowest = lead == 0xF0 ? 0x90U : 0x80U;
    highest = lead == 0xF4 ? 0x8FU : 0xBFU;
  } else {
    return 0;
  }
  if (byte(1) < lowest || byte(1) > highest) {
    return 0;
  }
  for (std::size_t index = 2; index < length; ++index) {
    if (byte(index) < 0x80 || byte(index) > 0xBF) {
      return 0;
    }
  }
  return length;
}

/// A value as it stands in a `key=value` line. Control bytes are written the way
/// JSON writes them, so a value can never end its line and begin another field.
std::string line_value(std::string_view value) {
  std::string output;
  output.reserve(value.size());
  for (const char character : value) {
    if (static_cast<unsigned char>(character) < 0x20) {
      output += json_escape(std::string_view(&character, 1));
    } else {
      output.push_back(character);
    }
  }
  return output;
}

}  // namespace

void Report::text(std::string_view name, std::string_view value) {
  fields_.push_back(Field{std::string(name), std::string(value), true, false});
}

void Report::integer(std::string_view name, std::int64_t value) {
  fields_.push_back(Field{std::string(name), std::to_string(value), false, false});
}

void Report::unsigned_integer(std::string_view name, std::uint64_t value) {
  fields_.push_back(Field{std::string(name), std::to_string(value), false, false});
}

void Report::boolean(std::string_view name, bool value) {
  fields_.push_back(Field{std::string(name), value ? "true" : "false", false, false});
}

void Report::unknown(std::string_view name) {
  fields_.push_back(Field{std::string(name), "unknown", true, true});
}

void Report::watts(std::string_view name, std::int64_t milliwatts) {
  fields_.push_back(Field{std::string(name), format_milliwatts(milliwatts), false, false});
}

void Report::watts_text(std::string_view name, std::string_view watts) {
  fields_.push_back(Field{std::string(name), std::string(watts), false, false});
}

void Report::append(const Report& other) {
  fields_.insert(fields_.end(), other.fields_.begin(), other.fields_.end());
}

std::string Report::render_text() const {
  std::string output;
  for (const Field& field : fields_) {
    output += field.name;
    output.push_back('=');
    output += line_value(field.value);
    output.push_back('\n');
  }
  return output;
}

std::string Report::render_json() const {
  std::string output = "{\n";
  for (std::size_t index = 0; index < fields_.size(); ++index) {
    const Field& field = fields_[index];
    output += "  \"";
    output += json_escape(field.name);
    output += "\": ";
    if (field.null_value) {
      output += "null";
    } else if (field.quoted) {
      output.push_back('"');
      output += json_escape(field.value);
      output.push_back('"');
    } else {
      output += field.value;
    }
    if (index + 1 < fields_.size()) {
      output.push_back(',');
    }
    output.push_back('\n');
  }
  output += "}\n";
  return output;
}

std::string json_escape(std::string_view value) {
  std::string output;
  output.reserve(value.size() + 8);
  for (std::size_t index = 0; index < value.size();) {
    const char character = value[index];
    const auto byte = static_cast<unsigned char>(character);
    if (byte >= 0x80) {
      // JSON text is UTF-8: a byte that is not becomes the replacement character.
      const std::size_t length = utf8_sequence_length(value.substr(index));
      if (length == 0) {
        output += "\\ufffd";
        ++index;
      } else {
        output += value.substr(index, length);
        index += length;
      }
      continue;
    }
    ++index;
    switch (character) {
      case '"':
        output += "\\\"";
        break;
      case '\\':
        output += "\\\\";
        break;
      case '\n':
        output += "\\n";
        break;
      case '\r':
        output += "\\r";
        break;
      case '\t':
        output += "\\t";
        break;
      case '\b':
        output += "\\b";
        break;
      case '\f':
        output += "\\f";
        break;
      default:
        if (byte < 0x20) {
          char buffer[8] = {};
          std::snprintf(buffer, sizeof(buffer), "\\u%04x", static_cast<unsigned>(byte));
          output += buffer;
        } else {
          output.push_back(character);
        }
        break;
    }
  }
  return output;
}

}  // namespace power_capacity::cli
