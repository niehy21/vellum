#include "vellum/doc/encoding.hpp"

#include <algorithm>
#include <iterator>
#include <utility>

#include "utf8.hpp"
#include "vellum/doc/document.hpp"

namespace vellum::doc {
namespace {

struct Glyph {
  std::string_view name;
  std::array<std::uint16_t, 4> scalars;
};

#include "agl.inc"
#include "encodings.inc"

bool append_hex(std::string& out, std::string_view digits) {
  std::uint32_t value = 0;
  for (const char c : digits) {
    value <<= 4;
    if (c >= '0' && c <= '9') {
      value += static_cast<unsigned>(c - '0');
    } else if (c >= 'A' && c <= 'F') {
      value += static_cast<unsigned>(c - 'A' + 10);
    } else {
      return false;
    }
  }
  if (value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff)) {
    return false;
  }
  detail::append_utf8(out, value);
  return true;
}

void append_component(std::string& out, std::string_view component) {
  const auto* glyph = std::ranges::lower_bound(kGlyphs, component, {}, &Glyph::name);
  if (glyph != std::end(kGlyphs) && glyph->name == component) {
    for (const auto cp : glyph->scalars) {
      if (!cp) {
        break;
      }
      detail::append_utf8(out, cp);
    }
  } else if (component.starts_with("uni") && (component.size() - 3) % 4 == 0) {
    // A malformed group invalidates this entire component, including earlier groups.
    const auto before = out.size();
    for (component.remove_prefix(3); !component.empty(); component.remove_prefix(4)) {
      if (!append_hex(out, component.substr(0, 4))) {
        out.resize(before);
        return;
      }
    }
  } else if (component.starts_with('u') && component.size() >= 5 && component.size() <= 7) {
    append_hex(out, component.substr(1));
  }
}

}  // namespace

const EncodingTable* standard_encoding(std::string_view name) noexcept {
  if (name.starts_with('/')) {
    name.remove_prefix(1);
  }
  constexpr std::pair<std::string_view, const EncodingTable*> encodings[] = {
      {"WinAnsiEncoding", &kWinAnsiEncoding},
      {"MacRomanEncoding", &kMacRomanEncoding},
      {"MacExpertEncoding", &kMacExpertEncoding},
      {"StandardEncoding", &kStandardEncoding},
      {"PDFDocEncoding", &kPDFDocEncoding},
      {"SymbolEncoding", &kSymbolEncoding},
      {"ZapfDingbatsEncoding", &kZapfDingbatsEncoding}};
  for (const auto& [key, table] : encodings) {
    if (key == name) {
      return table;
    }
  }
  return nullptr;
}

std::string glyph_name_to_utf8(std::string_view name) {
  std::string result;
  name = name.substr(0, name.find('.'));
  while (!name.empty()) {
    const auto split = name.find('_');
    append_component(result, name.substr(0, split));
    if (split == std::string_view::npos) {
      break;
    }
    name.remove_prefix(split + 1);
  }
  return result;
}

std::string SimpleEncoding::utf8(std::uint8_t code) const {
  if (!differences[code]) {
    // Annex D assigns separate text semantics to duplicate typographic slots.
    if ((base == &kWinAnsiEncoding && code == 0xa0) ||
        (base == &kMacRomanEncoding && code == 0xca)) {
      return "\xc2\xa0";
    }
    if (base == &kWinAnsiEncoding && code == 0xad) {
      return "\xc2\xad";
    }
    if (base == &kPDFDocEncoding && (code == 9 || code == 10 || code == 13)) {
      return std::string(1, static_cast<char>(code));
    }
  }
  return glyph_name_to_utf8(names[code]);
}

Result<SimpleEncoding> resolve_encoding(const cos::CosObject& encoding, std::string_view built_in,
                                        const doc::Document* document) {
  const auto resolve = [document](const cos::CosObject* item) -> Result<cos::CosObject> {
    if (!item) {
      return cos::CosObject{};
    }
    if (!item->is_ref()) {
      return *item;
    }
    if (!document) {
      return Error{ErrorCode::NotFound, 0, "Indirect /Encoding requires a document"};
    }
    return document->dereference(*item);
  };

  auto object = resolve(&encoding);
  if (!object) {
    return object.error();
  }
  const auto* dict = object.value().as_dict();
  auto base = dict ? resolve(dict->get("BaseEncoding")) : std::move(object);
  if (!base) {
    return base.error();
  }
  const auto* table = standard_encoding(built_in);
  if (!base.value().is_null()) {
    const auto* name = base.value().as_name();
    if (!name) {
      return Error{ErrorCode::SyntaxError, 0, "Expected an encoding name"};
    }
    table = standard_encoding(name->value);
    if (!table && document && document->parse_mode() == ParseMode::Lenient) {
      document->add_diagnostic({0, "Unknown /Encoding, using built-in encoding"});
      table = standard_encoding(built_in);
    }
  }
  if (!table) {
    return Error{ErrorCode::NotFound, 0, "Unknown simple font encoding"};
  }
  SimpleEncoding result;
  result.base = table;
  std::copy(table->begin(), table->end(), result.names.begin());
  if (!dict) {
    return result;
  }
  auto overlay = resolve(dict->get("Differences"));
  if (!overlay) {
    return overlay.error();
  }
  if (overlay.value().is_null()) {
    return result;
  }
  const auto* array = overlay.value().as_array();
  if (!array) {
    return Error{ErrorCode::SyntaxError, 0, "Expected /Differences array"};
  }
  const auto limits = document ? document->limits() : SecurityLimits{};
  if (array->elements.size() > limits.max_container_elements) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Excessive /Differences array"};
  }
  std::size_t code = 256;
  std::size_t remaining = limits.max_string_bytes;
  bool needs_name = false;
  for (const auto& item : array->elements) {
    auto value = resolve(&item);
    if (!value) {
      return value.error();
    }
    if (const auto start = value.value().as_int();
        start && !needs_name && std::in_range<std::uint8_t>(*start)) {
      code = static_cast<std::size_t>(*start);
      needs_name = true;
    } else if (const auto* name = value.value().as_name(); name && code < 256) {
      if (name->value.size() > remaining) {
        return Error{ErrorCode::StringLimitExceeded, 0, "Excessive /Differences glyph names"};
      }
      remaining -= name->value.size();
      result.differences.set(code);
      result.names[code++] = name->value;
      needs_name = false;
    } else {
      return Error{ErrorCode::SyntaxError, 0, "Invalid character code or name in /Differences"};
    }
  }
  if (needs_name) {
    return Error{ErrorCode::SyntaxError, 0, "Missing glyph name after /Differences code"};
  }
  return result;
}

}  // namespace vellum::doc
