#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "vellum/doc/font_embed.hpp"

namespace vellum::doc::detail {

using FontBytes = std::vector<std::byte>;
using FontTables = std::map<std::string_view, FontBytes>;

struct SfntFace {
  SystemFontInfo info;
  FontTables tables;
};

Result<SfntFace> load_sfnt(const FontSpec& spec, const SecurityLimits& limits);

struct FontSubset {
  FontBytes bytes;
  std::string base_font;
  std::map<std::uint32_t, std::uint16_t> unicode_to_code;
  std::vector<double> widths_em;
  double ascent_em = 0.8;
  double descent_em = -0.2;
  double cap_height_em = 0.7;
  double italic_angle = 0;
  std::array<double, 4> bbox_em{};
  bool bold = false;
  bool italic = false;
  bool fixed_pitch = false;
  bool cff = false;
};

Result<FontSubset> subset_sfnt(const FontSpec& spec, std::string_view utf8,
                               const SecurityLimits& limits, SystemFontCoverage coverage);

/// Select embeddable installed faces by PDF font name, style and Unicode coverage.
/// Each returned subset supplies distinct characters. Uncovered scalars are left
/// to the caller's missing-glyph policy.
Result<std::vector<EmbeddedFont>> embed_system_fonts(Document& doc, std::string_view base,
                                                     std::set<std::uint32_t> required, bool cjk);

}  // namespace vellum::doc::detail
