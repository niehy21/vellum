#include "vellum/core/json.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <system_error>

namespace vellum::core {

const JsonValue* JsonValue::find(std::string_view key) const noexcept {
  if (const auto* object = as_object()) {
    const auto it = object->find(key);
    if (it != object->end()) {
      return &it->second;
    }
  }
  return nullptr;
}

JsonValue* JsonValue::find(std::string_view key) noexcept {
  return const_cast<JsonValue*>(std::as_const(*this).find(key));
}

namespace {

Error depth_error(std::size_t offset) {
  return {ErrorCode::NestingDepthExceeded, offset, "JSON nesting depth limit exceeded"};
}

Error size_error(std::size_t offset) {
  return {ErrorCode::ContainerLimitExceeded, offset, "Too many elements in JSON container"};
}

Error string_error(std::size_t offset) {
  return {ErrorCode::StringLimitExceeded, offset, "JSON string byte limit exceeded"};
}

// Find a run that can be copied verbatim in either direction. Stop before an
// escape, quote, control character or ill-formed UTF-8 sequence.
std::size_t plain_run(std::string_view text) {
  std::size_t i = 0;
  while (i < text.size()) {
    const auto lead = static_cast<unsigned char>(text[i]);
    if (lead < 0x20 || lead == '"' || lead == '\\') {
      break;
    }
    if (lead < 0x80) {
      ++i;
      continue;
    }
    if (lead < 0xc2 || lead > 0xf4) {
      break;
    }
    const std::size_t width = lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
    if (width > text.size() - i) {
      break;
    }
    // Exclude overlong encodings, surrogates and values above U+10FFFF.
    const auto second = static_cast<unsigned char>(text[i + 1]);
    if ((lead == 0xe0 && second < 0xa0) || (lead == 0xed && second >= 0xa0) ||
        (lead == 0xf0 && second < 0x90) || (lead == 0xf4 && second >= 0x90)) {
      break;
    }
    for (std::size_t j = 1; j < width; ++j) {
      if ((static_cast<unsigned char>(text[i + j]) & 0xc0U) != 0x80U) {
        return i;
      }
    }
    i += width;
  }
  return i;
}

void append_utf8(std::string& out, std::uint32_t cp) {
  if (cp < 0x80) {
    out += static_cast<char>(cp);
    return;
  }
  const unsigned shift = cp < 0x800 ? 6U : cp < 0x10000 ? 12U : 18U;
  const unsigned lead = shift == 6 ? 0xc0U : shift == 12 ? 0xe0U : 0xf0U;
  out += static_cast<char>(lead | (cp >> shift));
  for (unsigned bits = shift; bits != 0; bits -= 6) {
    out += static_cast<char>(0x80U | ((cp >> (bits - 6)) & 0x3fU));
  }
}

class Reader {
public:
  Reader(std::string_view text, const SecurityLimits& limits) : text_(text), limits_(limits) {}

  Result<JsonValue> parse() {
    auto result = value(0);
    if (!result) {
      return result.error();
    }
    whitespace();
    if (pos_ != text_.size()) {
      return invalid("Unexpected trailing data after JSON value");
    }
    return result;
  }

private:
  Error invalid(std::string message) const {
    return {pos_ == text_.size() ? ErrorCode::UnexpectedEof : ErrorCode::SyntaxError, pos_,
            std::move(message)};
  }

  char peek() const { return pos_ < text_.size() ? text_[pos_] : '\0'; }

  bool take(char ch) {
    if (peek() != ch) {
      return false;
    }
    ++pos_;
    return true;
  }

  void whitespace() {
    while (pos_ < text_.size()) {
      const char ch = text_[pos_];
      if (ch != ' ' && ch != '\t' && ch != '\n' && ch != '\r') {
        break;
      }
      ++pos_;
    }
  }

  Result<std::uint32_t> hex_unit() {
    std::uint32_t unit = 0;
    for (int i = 0; i < 4; ++i) {
      const char ch = peek();
      unsigned digit;
      if (ch >= '0' && ch <= '9') {
        digit = static_cast<unsigned>(ch - '0');
      } else if (ch >= 'a' && ch <= 'f') {
        digit = static_cast<unsigned>(ch - 'a' + 10);
      } else if (ch >= 'A' && ch <= 'F') {
        digit = static_cast<unsigned>(ch - 'A' + 10);
      } else {
        return invalid("Expected four hex digits in JSON Unicode escape");
      }
      ++pos_;
      unit = (unit << 4) | digit;
    }
    return unit;
  }

  Result<void> escape(std::string& out) {
    if (pos_ == text_.size()) {
      return invalid("Unterminated JSON escape");
    }
    const char ch = text_[pos_++];
    switch (ch) {
      case '"':
      case '\\':
      case '/':
        out += ch;
        break;
      case 'b':
        out += '\b';
        break;
      case 'f':
        out += '\f';
        break;
      case 'n':
        out += '\n';
        break;
      case 'r':
        out += '\r';
        break;
      case 't':
        out += '\t';
        break;
      case 'u': {
        auto first = hex_unit();
        if (!first) {
          return first.error();
        }
        auto cp = first.value();
        if (cp >= 0xd800 && cp <= 0xdfff) {
          if (cp >= 0xdc00 || !take('\\') || !take('u')) {
            return invalid("Unpaired JSON Unicode surrogate");
          }
          auto second = hex_unit();
          if (!second) {
            return second.error();
          }
          if (second.value() < 0xdc00 || second.value() > 0xdfff) {
            return invalid("Invalid JSON Unicode surrogate pair");
          }
          cp = 0x10000 + ((cp - 0xd800) << 10) + (second.value() - 0xdc00);
        }
        append_utf8(out, cp);
        break;
      }
      default:
        return Error{ErrorCode::SyntaxError, pos_ - 1, "Invalid JSON escape"};
    }
    return {};
  }

  Result<std::string> string() {
    if (!take('"')) {
      return invalid("Expected JSON string");
    }
    std::string out;
    while (pos_ < text_.size()) {
      const auto run = plain_run(text_.substr(pos_));
      if (run > limits_.max_string_bytes - out.size()) {
        return string_error(pos_);
      }
      out.append(text_.substr(pos_, run));
      pos_ += run;
      if (take('"')) {
        return out;
      }
      if (!take('\\')) {
        return invalid("Expected closing quote, escape or valid UTF-8 in JSON string");
      }
      auto result = escape(out);
      if (!result) {
        return result.error();
      }
      if (out.size() > limits_.max_string_bytes) {
        return string_error(pos_);
      }
    }
    return invalid("Unterminated JSON string");
  }

  bool digits() {
    const auto begin = pos_;
    while (peek() >= '0' && peek() <= '9') {
      ++pos_;
    }
    return pos_ != begin;
  }

  Result<JsonValue> number() {
    const auto begin = pos_;
    take('-');
    if (!take('0') && !digits()) {
      return invalid("Expected digit in JSON number");
    }
    const bool fraction = take('.');
    if (fraction && !digits()) {
      return invalid("Missing fractional digits in JSON number");
    }
    const bool exponent = take('e') || take('E');
    if (exponent) {
      if (!take('+')) {
        take('-');
      }
      if (!digits()) {
        return invalid("Missing exponent digits in JSON number");
      }
    }
    const auto* first = text_.data() + begin;
    const auto* last = text_.data() + pos_;
    if (!fraction && !exponent) {
      std::int64_t integer = 0;
      const auto [ptr, ec] = std::from_chars(first, last, integer);
      if (ec == std::errc{} && ptr == last) {
        return JsonValue(integer);
      }
    } else {
      double real = 0;
      const auto [ptr, ec] = std::from_chars(first, last, real, std::chars_format::general);
      if (ec == std::errc{} && ptr == last && std::isfinite(real)) {
        return JsonValue(real);
      }
    }
    return Error{ErrorCode::SyntaxError, begin, "JSON number out of range"};
  }

  Result<JsonValue> container(std::size_t depth) {
    if (depth >= limits_.max_nesting_depth) {
      return depth_error(pos_);
    }
    const bool object = text_[pos_++] == '{';
    const char close = object ? '}' : ']';
    JsonValue result = object ? JsonValue(JsonValue::Object{}) : JsonValue(JsonValue::Array{});
    whitespace();
    if (take(close)) {
      return result;
    }
    for (std::size_t i = 0;; ++i) {
      if (i >= limits_.max_container_elements) {
        return size_error(pos_);
      }
      JsonValue* slot;
      if (object) {
        const auto key_pos = pos_;
        auto key = string();
        if (!key) {
          return key.error();
        }
        whitespace();
        if (!take(':')) {
          return invalid("Expected ':' after JSON member name");
        }
        auto [it, inserted] = result.as_object()->try_emplace(std::move(key).value());
        if (!inserted) {
          return Error{ErrorCode::SyntaxError, key_pos, "Duplicate JSON member name"};
        }
        slot = &it->second;
      } else {
        slot = &result.as_array()->emplace_back();
      }
      auto child = value(depth + 1);
      if (!child) {
        return child.error();
      }
      *slot = std::move(child).value();
      whitespace();
      if (take(close)) {
        return result;
      }
      if (!take(',')) {
        return invalid("Expected comma or end of JSON container");
      }
      whitespace();
    }
  }

  Result<JsonValue> value(std::size_t depth) {
    whitespace();
    switch (peek()) {
      case '[':
      case '{':
        return container(depth);
      case '"': {
        auto token = string();
        if (!token) {
          return token.error();
        }
        return JsonValue(std::move(token).value());
      }
      case 'n':
      case 't':
      case 'f': {
        const std::string_view keyword = peek() == 'n' ? "null" : peek() == 't' ? "true" : "false";
        if (!text_.substr(pos_).starts_with(keyword)) {
          return invalid("Malformed JSON literal");
        }
        pos_ += keyword.size();
        return keyword == "null" ? JsonValue() : JsonValue(keyword == "true");
      }
      default:
        if (peek() == '-' || (peek() >= '0' && peek() <= '9')) {
          return number();
        }
        return invalid("Expected JSON value");
    }
  }

  std::string_view text_;
  const SecurityLimits& limits_;
  std::size_t pos_ = 0;
};

class Writer {
public:
  Writer(int indent, const SecurityLimits& limits)
      : indent_(std::min(indent, 128)), limits_(limits) {}

  Result<std::string> write(const JsonValue& value) {
    auto status = append(value, 0);
    if (!status) {
      return status.error();
    }
    return std::move(out_);
  }

private:
  void newline(std::size_t depth) {
    if (indent_ >= 0) {
      out_ += '\n';
      out_.append(depth * static_cast<std::size_t>(indent_), ' ');
    }
  }

  Result<void> string(std::string_view text) {
    if (text.size() > limits_.max_string_bytes) {
      return string_error(out_.size());
    }
    out_ += '"';
    while (!text.empty()) {
      const auto run = plain_run(text);
      out_.append(text.substr(0, run));
      text.remove_prefix(run);
      if (text.empty()) {
        break;
      }
      const auto ch = static_cast<unsigned char>(text.front());
      text.remove_prefix(1);
      switch (ch) {
        case '"':
          out_ += "\\\"";
          break;
        case '\\':
          out_ += "\\\\";
          break;
        case '\b':
          out_ += "\\b";
          break;
        case '\f':
          out_ += "\\f";
          break;
        case '\n':
          out_ += "\\n";
          break;
        case '\r':
          out_ += "\\r";
          break;
        case '\t':
          out_ += "\\t";
          break;
        default:
          if (ch >= 0x20) {
            return Error{ErrorCode::SyntaxError, out_.size(), "Invalid UTF-8 in JSON string"};
          }
          constexpr char hex[] = "0123456789abcdef";
          out_ += "\\u00";
          out_ += hex[ch >> 4];
          out_ += hex[ch & 15];
      }
    }
    out_ += '"';
    return {};
  }

  Result<void> append(const JsonValue::Object::value_type& member, std::size_t depth) {
    auto status = string(member.first);
    if (!status) {
      return status.error();
    }
    out_ += indent_ < 0 ? ":" : ": ";
    return append(member.second, depth);
  }

  template <class Container>
  Result<void> container(const Container& entries, std::size_t depth, char open, char close) {
    if (depth >= limits_.max_nesting_depth) {
      return depth_error(out_.size());
    }
    if (entries.size() > limits_.max_container_elements) {
      return size_error(out_.size());
    }
    out_ += open;
    bool first = true;
    for (const auto& entry : entries) {
      if (!first) {
        out_ += ',';
      }
      first = false;
      newline(depth + 1);
      auto status = append(entry, depth + 1);
      if (!status) {
        return status.error();
      }
    }
    if (!entries.empty()) {
      newline(depth);
    }
    out_ += close;
    return {};
  }

  Result<void> append(const JsonValue& value, std::size_t depth) {
    if (value.is_null()) {
      out_ += "null";
    } else if (const auto* flag = value.as_bool()) {
      out_ += *flag ? "true" : "false";
    } else if (const auto* integer = value.as_int()) {
      char buf[20];
      out_.append(buf, std::to_chars(buf, buf + sizeof(buf), *integer).ptr);
    } else if (const auto* real = value.as_real()) {
      if (!std::isfinite(*real)) {
        return Error{ErrorCode::SyntaxError, out_.size(), "Non-finite JSON number"};
      }
      // The shortest round-trip form of a binary64 fits in 24 bytes. Keep
      // integral reals distinguishable from integers when read back.
      char buf[32];
      const auto end = std::to_chars(buf, buf + sizeof(buf), *real).ptr;
      const std::string_view number(buf, end);
      out_ += number;
      if (number.find_first_of(".eE") == std::string_view::npos) {
        out_ += ".0";
      }
    } else if (const auto* text = value.as_string()) {
      return string(*text);
    } else if (const auto* array = value.as_array()) {
      return container(*array, depth, '[', ']');
    } else {
      return container(*value.as_object(), depth, '{', '}');
    }
    return {};
  }

  int indent_;
  const SecurityLimits& limits_;
  std::string out_;
};

}  // namespace

Result<JsonValue> parse_json(std::string_view text, const SecurityLimits& limits) {
  return Reader(text, limits).parse();
}

Result<std::string> write_json(const JsonValue& value, int indent, const SecurityLimits& limits) {
  return Writer(indent, limits).write(value);
}

}  // namespace vellum::core
