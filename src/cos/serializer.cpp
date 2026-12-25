#include "vellum/cos/serializer.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "vellum/cos/lexer.hpp"

namespace vellum::cos {

std::string format_pdf_real(double value) {
  if (!std::isfinite(value) || value == 0) {
    return "0";
  }
  // With no precision, to_chars selects the shortest round-tripping decimal.
  // Allow for the sign, decimal point and leading zeros of binary64 subnormals.
  char buffer[384];
  const auto result =
      std::to_chars(buffer, buffer + sizeof(buffer), value, std::chars_format::fixed);
  return std::string(buffer, result.ptr);
}

namespace {

void append_hex(std::string& out, std::uint8_t byte) {
  constexpr char digits[] = "0123456789ABCDEF";
  out += digits[byte >> 4];
  out += digits[byte & 15];
}

void append_name(std::string& out, std::string_view name) {
  out += '/';
  for (char ch : name) {
    const auto byte = static_cast<std::uint8_t>(ch);
    if (byte < 0x21 || byte > 0x7E || byte == '#' || is_pdf_delimiter(byte)) {
      out += '#';
      append_hex(out, byte);
    } else {
      out += ch;
    }
  }
}

bool mostly_binary(std::string_view bytes) {
  std::size_t count = 0;
  for (char ch : bytes) {
    const auto byte = static_cast<std::uint8_t>(ch);
    if (byte > 0x7E ||
        (byte < 0x20 && ch != '\r' && ch != '\n' && ch != '\t' && ch != '\b' && ch != '\f')) {
      ++count;
    }
  }
  return count > bytes.size() / 2;
}

void append_string(std::string& out, const CosString& str, bool preserve_syntax = false) {
  if (str.is_hex || (!preserve_syntax && mostly_binary(str.bytes))) {
    out += '<';
    for (char ch : str.bytes) {
      append_hex(out, static_cast<std::uint8_t>(ch));
    }
    out += '>';
    return;
  }
  out += '(';
  for (char ch : str.bytes) {
    switch (ch) {
      case '(':
      case ')':
      case '\\':
        out += '\\';
        out += ch;
        break;
      case '\r':
        out += "\\r";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\t':
        out += "\\t";
        break;
      case '\b':
        out += "\\b";
        break;
      case '\f':
        out += "\\f";
        break;
      default:
        const auto byte = static_cast<std::uint8_t>(ch);
        if (byte < 0x20 || byte > 0x7E) {
          // Always use three digits so a following octal digit remains literal.
          out += '\\';
          out += static_cast<char>('0' + (byte >> 6));
          out += static_cast<char>('0' + ((byte >> 3) & 7));
          out += static_cast<char>('0' + (byte & 7));
        } else {
          out += ch;
        }
    }
  }
  out += ')';
}

void append_integer(std::string& out, std::int64_t value) {
  char buffer[20];
  const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
  out.append(buffer, result.ptr);
}

void append_object(std::string& out, const CosObject& obj, const SerializeOptions& opts,
                   std::size_t depth) {
  auto separate = [&](std::size_t level) {
    if (opts.pretty) {
      out += '\n';
      out.append(2 * level, ' ');
    } else {
      out += ' ';
    }
  };

  if (const auto boolean = obj.as_bool()) {
    out += *boolean ? "true" : "false";
  } else if (const auto integer = obj.as_int()) {
    append_integer(out, *integer);
  } else if (const auto real = obj.as_real()) {
    const auto text = format_pdf_real(*real);
    out += text;
    // A decimal point preserves the COS type even for integral doubles that
    // exceed the parser's int64 range.
    if (std::isfinite(*real) && text.find('.') == std::string::npos) {
      out += ".0";
    }
  } else if (const auto* name = obj.as_name()) {
    append_name(out, name->value);
  } else if (const auto* str = obj.as_string()) {
    append_string(out, *str, opts.preserve_string_syntax);
  } else if (const auto ref = obj.as_ref()) {
    append_integer(out, ref->obj_num);
    out += ' ';
    append_integer(out, ref->gen_num);
    out += " R";
  } else if (const auto* array = obj.as_array()) {
    out += '[';
    for (std::size_t i = 0; i < array->elements.size(); ++i) {
      if (i != 0 || opts.pretty) {
        separate(depth + 1);
      }
      append_object(out, array->elements[i], opts, depth + 1);
    }
    if (opts.pretty && !array->elements.empty()) {
      separate(depth);
    }
    out += ']';
  } else if (const auto* dict = obj.as_stream() ? &obj.as_stream()->dict : obj.as_dict()) {
    out += "<<";
    std::vector<const CosDict::Entry*> order;
    if (opts.sort_dict_keys) {
      order.reserve(dict->entries.size());
      for (const auto& entry : dict->entries) {
        order.push_back(&entry);
      }
      std::ranges::sort(order, {}, &CosDict::Entry::key);
    }
    for (std::size_t i = 0; i < dict->entries.size(); ++i) {
      const auto& entry = opts.sort_dict_keys ? *order[i] : dict->entries[i];
      separate(depth + 1);
      append_name(out, entry.key);
      out += ' ';
      append_object(out, entry.value, opts, depth + 1);
    }
    if (!dict->entries.empty()) {
      separate(depth);
    }
    out += ">>";
  } else {
    out += "null";
  }
}

}  // namespace

std::string serialize_name(std::string_view decoded_name) {
  std::string out;
  append_name(out, decoded_name);
  return out;
}

std::string serialize_string(const CosString& str) {
  std::string out;
  append_string(out, str);
  return out;
}

std::string serialize_object(const CosObject& obj, const SerializeOptions& opts) {
  std::string out;
  append_object(out, obj, opts, 0);
  return out;
}

}  // namespace vellum::cos
