#include "vellum/core/standard14.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <iterator>

namespace vellum::core {
namespace {

struct LatinWidth {
  std::string_view name;
  std::array<std::uint16_t, 2> helvetica;
  std::array<std::uint16_t, 4> times;
};

struct SymbolWidth {
  std::string_view name;
  std::uint16_t width;
};

#include "standard14_widths.inc"

template <typename Row, std::size_t N>
const Row* find_glyph(const Row (&rows)[N], std::string_view glyph) noexcept {
  const auto it = std::ranges::lower_bound(rows, glyph, {}, &Row::name);
  return it != std::end(rows) && it->name == glyph ? it : nullptr;
}

// ISO 32000-2, 9.8.2, Font descriptor flags.
constexpr std::uint32_t fixed_pitch = 1;
constexpr std::uint32_t serif = 2;
constexpr std::uint32_t symbolic = 4;
constexpr std::uint32_t nonsymbolic = 32;
constexpr std::uint32_t italic = 64;
constexpr auto times_flags = nonsymbolic | serif;
constexpr auto courier_flags = times_flags | fixed_pitch;

// Keep each family in regular, bold, italic, bold italic order.
using Family = std::array<Standard14Metrics, 4>;
constexpr Family helvetica{{
    {"Helvetica", 718, -207, 718, nonsymbolic, false, false},
    {"Helvetica-Bold", 718, -207, 718, nonsymbolic, true, false},
    {"Helvetica-Oblique", 718, -207, 718, nonsymbolic | italic, false, true},
    {"Helvetica-BoldOblique", 718, -207, 718, nonsymbolic | italic, true, true},
}};
constexpr Family times{{
    {"Times-Roman", 683, -217, 662, times_flags, false, false},
    {"Times-Bold", 683, -217, 676, times_flags, true, false},
    {"Times-Italic", 683, -217, 653, times_flags | italic, false, true},
    {"Times-BoldItalic", 683, -217, 669, times_flags | italic, true, true},
}};
constexpr Family courier{{
    {"Courier", 629, -157, 562, courier_flags, false, false},
    {"Courier-Bold", 629, -157, 562, courier_flags, true, false},
    {"Courier-Oblique", 629, -157, 562, courier_flags | italic, false, true},
    {"Courier-BoldOblique", 629, -157, 562, courier_flags | italic, true, true},
}};
constexpr Standard14Metrics symbol{"Symbol", 1010, -293, 0, symbolic, false, false};
constexpr Standard14Metrics dingbats{"ZapfDingbats", 820, -143, 0, symbolic, false, false};

struct Alias {
  std::string_view prefix;
  const Family& family;
};

// Longer family names precede their prefixes. Style names must match in full
// so a related but metrically different face (e.g. Arial Narrow) won't match.
constexpr Alias aliases[] = {
    {"helvetica", helvetica},   {"arial", helvetica},      {"nimbussans", helvetica},
    {"timesnewromanps", times}, {"timesnewroman", times},  {"times", times},
    {"nimbusroman", times},     {"couriernewps", courier}, {"couriernew", courier},
    {"courier", courier},       {"nimbusmonops", courier}, {"nimbusmono", courier},
};

const Standard14Metrics* with_style(const Family& family, std::string_view style) noexcept {
  if (style.starts_with("mt")) {
    style.remove_prefix(2);
  }
  if (style.empty() || style == "regular" || style == "roman") {
    return &family[0];
  }
  if (style == "bold") {
    return &family[1];
  }
  if (style == "italic" || style == "oblique") {
    return &family[2];
  }
  if (style == "bolditalic" || style == "boldoblique") {
    return &family[3];
  }
  return nullptr;
}

}  // namespace

int Standard14Metrics::width(std::string_view glyph_name) const noexcept {
  if (name == symbol.name) {
    const auto* entry = find_glyph(symbol_widths, glyph_name);
    return entry ? entry->width : 0;
  }
  if (name == dingbats.name) {
    const auto* entry = find_glyph(dingbats_widths, glyph_name);
    return entry ? entry->width : 0;
  }
  const auto* entry = find_glyph(latin_widths, glyph_name);
  if (!entry) {
    return 0;
  }
  if (flags & fixed_pitch) {
    return 600;
  }
  if (flags & serif) {
    return entry->times[(is_italic ? 2U : 0U) + (is_bold ? 1U : 0U)];
  }
  return entry->helvetica[is_bold ? 1U : 0U];
}

const Standard14Metrics* standard14_metrics(std::string_view base_font) noexcept {
  if (base_font.starts_with('/')) {
    base_font.remove_prefix(1);
  }
  if (base_font.size() > 7 && base_font[6] == '+' &&
      std::ranges::all_of(base_font.substr(0, 6), [](char c) { return c >= 'A' && c <= 'Z'; })) {
    base_font.remove_prefix(7);
  }

  // PDF names are raw bytes. Normalize ASCII spelling and common separators
  // for the alias lookup without allocating or consulting the current locale.
  std::array<char, 64> bytes{};
  if (base_font.size() > bytes.size()) {
    return nullptr;
  }
  std::size_t size = 0;
  for (char c : base_font) {
    if (c != '-' && c != ',' && c != ' ' && c != '_') {
      bytes[size++] = c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
    }
  }
  std::string_view key{bytes.data(), size};
  if (key.ends_with("mt")) {
    key.remove_suffix(2);
  }
  if (key == "symbol") {
    return &symbol;
  }
  if (key == "zapfdingbats" || key == "itczapfdingbats" || key == "zapfdingbatsitc") {
    return &dingbats;
  }
  for (const auto& alias : aliases) {
    if (key.starts_with(alias.prefix)) {
      return with_style(alias.family, key.substr(alias.prefix.size()));
    }
  }
  return nullptr;
}

}  // namespace vellum::core
