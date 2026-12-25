#include "vellum/cos/object.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iomanip>
#include <locale>
#include <sstream>
#include <type_traits>

namespace vellum::cos {

namespace {

void append_indent(std::string& out, int indent, int level) {
  if (indent < 0) {
    return;
  }
  out.push_back('\n');
  out.append(static_cast<std::size_t>(indent * level), ' ');
}

void append_json_string(std::string& out, std::string_view text) {
  out.push_back('"');
  for (const char ch : text) {
    const auto b = static_cast<std::uint8_t>(ch);
    switch (b) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\b':
        out += "\\b";
        break;
      case '\f':
        out += "\\f";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (b < 0x20U || b >= 0x7FU) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(b));
          out += buf;
        } else {
          out.push_back(ch);
        }
        break;
    }
  }
  out.push_back('"');
}

void write_object_json(std::string& out, const CosObject& obj, int indent, int level);

void write_dict_json(std::string& out, const CosDict& dict, int indent, int level) {
  if (dict.entries.empty()) {
    out += "{}";
    return;
  }
  out.push_back('{');
  for (std::size_t i = 0; i < dict.entries.size(); ++i) {
    if (i > 0) {
      out.push_back(',');
    }
    append_indent(out, indent, level + 1);
    append_json_string(out, dict.entries[i].key);
    out += (indent >= 0) ? ": " : ":";
    write_object_json(out, dict.entries[i].value, indent, level + 1);
  }
  append_indent(out, indent, level);
  out.push_back('}');
}

void write_object_json(std::string& out, const CosObject& obj, int indent, int level) {
  constexpr int kMaxJsonDepth = 128;
  if (level > kMaxJsonDepth) {
    out += "\"<max-depth>\"";
    return;
  }

  std::visit(
      [&](const auto& val) {
        using T = std::decay_t<decltype(val)>;
        if constexpr (std::is_same_v<T, CosNull>) {
          out += "null";
        } else if constexpr (std::is_same_v<T, bool>) {
          out += val ? "true" : "false";
        } else if constexpr (std::is_same_v<T, std::int64_t>) {
          out += std::to_string(val);
        } else if constexpr (std::is_same_v<T, double>) {
          if (!std::isfinite(val)) {
            out += "null";
          } else {
            std::ostringstream oss;
            oss.imbue(std::locale::classic());
            oss << std::setprecision(15) << val;
            out += oss.str();
          }
        } else if constexpr (std::is_same_v<T, CosName>) {
          std::string prefixed;
          prefixed.reserve(val.value.size() + 1);
          prefixed.push_back('/');
          prefixed += val.value;
          append_json_string(out, prefixed);
        } else if constexpr (std::is_same_v<T, CosString>) {
          out += "{\"$string\":";
          if (indent >= 0) {
            out.push_back(' ');
          }
          append_json_string(out, val.bytes);
          out.push_back('}');
        } else if constexpr (std::is_same_v<T, CosRef>) {
          out += "{\"$ref\":";
          if (indent >= 0) {
            out.push_back(' ');
          }
          out.push_back('[');
          out += std::to_string(val.obj_num);
          out += (indent >= 0) ? ", " : ",";
          out += std::to_string(val.gen_num);
          out += "]}";
        } else if constexpr (std::is_same_v<T, std::shared_ptr<CosArray>>) {
          if (!val || val->elements.empty()) {
            out += "[]";
            return;
          }
          out.push_back('[');
          for (std::size_t i = 0; i < val->elements.size(); ++i) {
            if (i > 0) {
              out.push_back(',');
            }
            append_indent(out, indent, level + 1);
            write_object_json(out, val->elements[i], indent, level + 1);
          }
          append_indent(out, indent, level);
          out.push_back(']');
        } else if constexpr (std::is_same_v<T, std::shared_ptr<CosDict>>) {
          if (!val) {
            out += "{}";
            return;
          }
          write_dict_json(out, *val, indent, level);
        } else if constexpr (std::is_same_v<T, std::shared_ptr<CosStream>>) {
          if (!val) {
            out += "null";
            return;
          }
          out += "{\"$stream\":";
          if (indent >= 0) {
            out.push_back(' ');
          }
          out.push_back('{');
          append_indent(out, indent, level + 1);
          out += (indent >= 0) ? "\"dict\": " : "\"dict\":";
          write_dict_json(out, val->dict, indent, level + 1);
          out.push_back(',');
          append_indent(out, indent, level + 1);
          out += (indent >= 0) ? "\"offset\": " : "\"offset\":";
          out += std::to_string(val->raw_offset);
          out.push_back(',');
          append_indent(out, indent, level + 1);
          out += (indent >= 0) ? "\"length\": " : "\"length\":";
          out += std::to_string(val->raw_length);
          append_indent(out, indent, level);
          out += "}}";
        }
      },
      obj.storage());
}

}  // namespace

CosObject CosObject::make_array(CosArray array) {
  return CosObject(std::make_shared<CosArray>(std::move(array)));
}

CosObject CosObject::make_dict(CosDict dict) {
  return CosObject(std::make_shared<CosDict>(std::move(dict)));
}

CosObject CosObject::make_stream(CosStream stream) {
  return CosObject(std::make_shared<CosStream>(std::move(stream)));
}

std::string CosObject::to_json(int indent) const {
  std::string out;
  // Bound the per-level width before multiplying by the bounded JSON recursion depth.
  write_object_json(out, *this, std::min(indent, 128), 0);
  return out;
}

const CosObject* CosDict::get(std::string_view key) const noexcept {
  const auto it = std::ranges::find(entries, key, &Entry::key);
  return it != entries.end() && !it->value.is_null() ? &it->value : nullptr;
}

CosObject* CosDict::get_mut(std::string_view key) noexcept {
  const auto it = std::ranges::find(entries, key, &Entry::key);
  return it != entries.end() && !it->value.is_null() ? &it->value : nullptr;
}

void CosDict::set(std::string key, CosObject value) {
  if (auto it = std::ranges::find(entries, key, &Entry::key); it != entries.end()) {
    it->value = std::move(value);
    return;
  }
  entries.push_back(Entry{std::move(key), std::move(value)});
}

std::optional<std::int64_t> CosDict::get_int(std::string_view key) const noexcept {
  const auto* obj = get(key);
  return obj ? obj->as_int() : std::nullopt;
}

std::optional<std::string_view> CosDict::get_name(std::string_view key) const noexcept {
  const auto* obj = get(key);
  if (!obj) {
    return std::nullopt;
  }
  if (const auto* name = obj->as_name()) {
    return name->value;
  }
  return std::nullopt;
}

}  // namespace vellum::cos
