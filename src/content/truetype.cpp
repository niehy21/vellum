#include "vellum/content/truetype.hpp"

#include <algorithm>
#include <bit>
#include <string_view>

#include "../core/sfnt_cmap.hpp"
#include "sfnt_directory.hpp"
#include "vellum/core/byte_reader.hpp"

namespace vellum::content {
namespace {

using core::sfnt::Bytes;
using core::sfnt::kMacRomanHigh;
using core::sfnt::kUnmapped;
using core::sfnt::s16;
using core::sfnt::u16;
using core::sfnt::u32;

}  // namespace

Result<void> TrueTypeFont::read_cmap(Bytes data) {
  auto maps = core::sfnt::cmaps(data, limits_);
  if (!maps) {
    return maps.error();
  }
  const auto& [full, bmp] = maps.value();
  // Format 12 wins where both maps define a character. The two Unicode
  // subtables are sorted, so skip overlaps with one forward cursor.
  mac_roman_ = full.data.empty() && bmp.mac_roman;
  std::size_t full_ranges = 0, cursor = 0;
  auto append = [&](std::uint32_t cp, std::uint16_t gid) {
    while (cursor < full_ranges && cmap_[cursor].last() < cp) {
      ++cursor;
    }
    if (cursor < full_ranges && cmap_[cursor].first <= cp) {
      return;
    }
    if (!mac_roman_ && cmap_.size() > full_ranges) {
      auto& tail = cmap_.back();
      if (tail.last() + 1 == cp && tail.gid + tail.length == gid) {
        ++tail.length;
        return;
      }
    }
    cmap_.push_back({cp, gid, 1});
  };
  auto remaining = limits_.max_container_elements;
  if (auto result = visit_cmap(full, num_glyphs_, limits_, remaining, append); !result) {
    return result.error();
  }
  full_ranges = cmap_.size();
  if (full.data.empty() || bmp.priority >= 8) {
    if (auto result = visit_cmap(bmp, num_glyphs_, limits_, remaining, append); !result) {
      return result.error();
    }
  }
  if (mac_roman_) {
    // Converting the high bytes to Unicode can reorder or alias entries.
    std::ranges::stable_sort(cmap_, {}, &CmapRange::first);
    cmap_.erase(std::ranges::unique(cmap_, {}, &CmapRange::first).begin(), cmap_.end());
  } else if (full_ranges && full_ranges < cmap_.size()) {
    std::ranges::inplace_merge(cmap_, cmap_.begin() + static_cast<std::ptrdiff_t>(full_ranges), {},
                               &CmapRange::first);
  }
  reverse_cmap_.assign(num_glyphs_, kUnmapped);
  for (const auto& range : cmap_) {
    for (std::uint32_t i = 0; i < range.length; ++i) {
      auto& cp = reverse_cmap_[range.gid + i];
      if (cp == kUnmapped) {
        cp = range.first + i;
      }
    }
  }
  return {};
}

Result<TrueTypeFont> TrueTypeFont::parse(Bytes data, SecurityLimits limits,
                                         std::size_t face_index) {
  if (data.size() > limits.max_decompressed_bytes) {
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "SFNT exceeds byte limit"};
  }
  auto directory_result = sfnt_directory(data, limits, face_index);
  if (!directory_result) {
    return directory_result.error();
  }
  auto& tables = directory_result.value();
  const auto head = tables["head"];
  const auto hhea = tables["hhea"];
  const auto maxp = tables["maxp"];
  const auto hmtx = tables["hmtx"];
  if (head.size() < 54 || hhea.size() < 36 || maxp.size() < 6) {
    return Error{ErrorCode::InvalidHeader, 0, "Missing or truncated SFNT metrics table"};
  }
  TrueTypeFont font;
  font.limits_ = limits;
  font.units_per_em_ = u16(head, 18);
  font.loca_format_ = s16(head, 50);
  font.num_glyphs_ = u16(maxp, 4);
  const std::size_t metrics = u16(hhea, 34);
  if (font.units_per_em_ < 16 || font.units_per_em_ > 16384 ||
      (font.loca_format_ != 0 && font.loca_format_ != 1) || !metrics ||
      metrics > font.num_glyphs_) {
    return Error{ErrorCode::InvalidHeader, 0, "Invalid SFNT metrics or loca format"};
  }
  if (font.num_glyphs_ > limits.max_container_elements) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many SFNT glyphs"};
  }
  if (hmtx.size() < metrics * 4 + (font.num_glyphs_ - metrics) * 2) {
    return Error{ErrorCode::UnexpectedEof, 0, "Missing or truncated SFNT hmtx"};
  }
  font.bbox_ = {double(s16(head, 36)), double(s16(head, 38)), double(s16(head, 40)),
                double(s16(head, 42))};
  font.ascent_ = s16(hhea, 4);
  font.descent_ = s16(hhea, 6);
  font.bold_ = (u16(head, 44) & 1) != 0;
  font.italic_ = (u16(head, 44) & 2) != 0;
  font.advances_.reserve(metrics);
  for (std::size_t i = 0; i < metrics; ++i) {
    font.advances_.push_back(u16(hmtx, 4 * i));
  }
  if (tables.contains("OS/2")) {
    const auto os2 = tables["OS/2"];
    if (os2.size() < 68) {
      return Error{ErrorCode::UnexpectedEof, 0, "Truncated SFNT OS/2"};
    }
    font.weight_ = u16(os2, 4);
    const auto selection = u16(os2, 62);
    font.bold_ = font.bold_ || (selection & 0x20) || font.weight_ >= 700;
    font.italic_ = font.italic_ || (selection & 0x201);
    if (os2.size() >= 72) {
      font.typo_ascender_ = s16(os2, 68);
      font.typo_descender_ = s16(os2, 70);
    }
  }
  if (tables.contains("post")) {
    const auto post = tables["post"];
    if (post.size() < 32) {
      return Error{ErrorCode::UnexpectedEof, 0, "Truncated SFNT post"};
    }
    font.italic_angle_ = static_cast<std::int32_t>(u32(post, 4)) / 65536.0;
    font.fixed_pitch_ = u32(post, 12) != 0;
    font.italic_ = font.italic_ || font.italic_angle_ != 0;
  }
  if (tables.contains("cmap")) {
    auto result = font.read_cmap(tables["cmap"]);
    if (!result) {
      return result.error();
    }
  }
  if (tables.contains("loca") || tables.contains("glyf")) {
    const auto loca = tables["loca"];
    const std::size_t entries = static_cast<std::size_t>(font.num_glyphs_) + 1;
    if (!tables.contains("glyf") || loca.size() < entries * (font.loca_format_ ? 4 : 2)) {
      return Error{ErrorCode::UnexpectedEof, 0, "Missing glyf or truncated loca"};
    }
    const auto glyf = tables["glyf"];
    font.loca_.reserve(entries);
    for (std::size_t i = 0; i < entries; ++i) {
      const auto offset = font.loca_format_ ? u32(loca, i * 4) : 2U * u16(loca, i * 2);
      if (offset > glyf.size() || (i && offset < font.loca_.back())) {
        return Error{ErrorCode::SyntaxError, i, "Invalid SFNT loca offset"};
      }
      font.loca_.push_back(offset);
    }
    const auto used = glyf.first(font.loca_.back());
    font.glyf_.assign(used.begin(), used.end());
  }
  return font;
}

std::uint16_t TrueTypeFont::advance_width(std::uint32_t gid) const noexcept {
  if (gid >= num_glyphs_ || advances_.empty()) {
    return 0;
  }
  return advances_[std::min<std::size_t>(gid, advances_.size() - 1)];
}

double TrueTypeFont::advance_width_1000(std::uint32_t gid) const noexcept {
  return advance_width(gid) * 1000.0 / units_per_em_;
}

std::uint16_t TrueTypeFont::unicode_to_gid(std::uint32_t codepoint) const noexcept {
  const auto it = std::ranges::lower_bound(cmap_, codepoint, {}, &CmapRange::last);
  return it != cmap_.end() && it->first <= codepoint
             ? static_cast<std::uint16_t>(it->gid + (codepoint - it->first))
             : 0;
}

std::optional<std::uint32_t> TrueTypeFont::byte_to_unicode(std::uint8_t code) const noexcept {
  if (mac_roman_) {
    const std::uint32_t cp = code < 128 ? code : kMacRomanHigh[code - 128];
    if (unicode_to_gid(cp)) {
      return cp;
    }
    return std::nullopt;
  }
  // Microsoft symbol fonts may map their codes on a private-use page.
  for (const auto prefix : {0U, 0xF000U, 0xF100U, 0xF200U}) {
    if (unicode_to_gid(prefix + code)) {
      return prefix + code;
    }
  }
  return std::nullopt;
}

std::optional<std::uint32_t> TrueTypeFont::gid_to_unicode(std::uint32_t gid) const noexcept {
  if (gid >= reverse_cmap_.size() || reverse_cmap_[gid] == kUnmapped) {
    return {};
  }
  return reverse_cmap_[gid];
}

namespace {

bool skip_instructions(ByteReader& reader) {
  const auto length = reader.read_slice(2);
  return length && reader.skip(u16(*length, 0));
}

class OutlineReader {
public:
  OutlineReader(Bytes glyf, std::span<const std::uint32_t> loca, const SecurityLimits& limits)
      : glyf_(glyf), loca_(loca), limits_(limits) {}

  Result<GlyphOutline> read(std::uint32_t gid) {
    if (auto result = append(gid); !result) {
      return result.error();
    }
    GlyphOutline outline;
    outline.contours.reserve(ends_.size());
    std::size_t start = 0;
    for (const auto end : ends_) {
      const auto contour = std::span(points_).subspan(start, end - start);
      outline.contours.emplace_back(contour.begin(), contour.end());
      start = end;
    }
    return outline;
  }

private:
  Bytes glyf_;
  std::span<const std::uint32_t> loca_;
  const SecurityLimits& limits_;
  // Point numbers in component attachments span contours. Keep one flat
  // buffer while expanding the tree, then split it once at the root.
  std::vector<GlyphPoint> points_;
  std::vector<std::size_t> ends_;
  std::vector<std::uint32_t> active_;
  std::size_t visited_ = 0;

  Result<void> append(std::uint32_t gid) {
    if (gid >= loca_.size() - 1) {
      return Error{ErrorCode::SyntaxError, 0, "Invalid SFNT glyph index"};
    }
    const auto offset = loca_[gid];
    if (std::ranges::find(active_, gid) != active_.end()) {
      return Error{ErrorCode::CycleDetected, offset, "Cyclic composite glyph"};
    }
    if (active_.size() > limits_.max_nesting_depth || active_.size() > 64) {
      return Error{ErrorCode::NestingDepthExceeded, offset, "Composite glyph depth exceeded"};
    }
    // Bound breadth as well as depth, including references to empty glyphs.
    if (++visited_ > std::min(limits_.max_object_count, limits_.max_container_elements)) {
      return Error{ErrorCode::ContainerLimitExceeded, offset, "Too many glyph components"};
    }
    ByteReader reader(glyf_.subspan(offset, loca_[gid + 1] - offset));
    if (reader.at_eof()) {
      return {};
    }
    const auto header = reader.read_slice(10);
    if (!header) {
      return Error{ErrorCode::UnexpectedEof, offset, "Truncated glyf header"};
    }
    const auto count = s16(*header, 0);
    if (count >= 0) {
      return simple(reader, static_cast<std::size_t>(count));
    }
    active_.push_back(gid);
    auto result = composite(reader);
    active_.pop_back();
    return result;
  }

  Result<void> simple(ByteReader& reader, std::size_t contours) {
    if (contours == 0 && reader.at_eof()) {
      return {};
    }
    const auto ends = reader.read_slice(contours * 2);
    if (!ends || !skip_instructions(reader)) {
      return Error{ErrorCode::UnexpectedEof, reader.position(), "Truncated simple glyph"};
    }
    const auto base = points_.size();
    std::size_t count = 0;
    for (std::size_t i = 0; i < contours; ++i) {
      const std::size_t next = u16(*ends, i * 2) + 1U;
      if (next <= count) {
        return Error{ErrorCode::SyntaxError, reader.position(), "Unordered glyph contour ends"};
      }
      if (next > limits_.max_container_elements - base) {
        return Error{ErrorCode::ContainerLimitExceeded, reader.position(), "Too many glyph points"};
      }
      count = next;
      ends_.push_back(base + next);
    }
    std::vector<std::uint8_t> flags;
    flags.reserve(count);
    while (flags.size() < count) {
      const auto flag = reader.read_byte();
      if (!flag) {
        return Error{ErrorCode::UnexpectedEof, reader.position(), "Truncated glyph flags"};
      }
      std::size_t run = 1;
      if (*flag & 0x08) {
        const auto repeats = reader.read_byte();
        if (!repeats || *repeats >= count - flags.size()) {
          return Error{ErrorCode::SyntaxError, reader.position(), "Invalid glyph flag run"};
        }
        run += *repeats;
      }
      flags.insert(flags.end(), run, *flag);
    }
    points_.resize(base + count);
    // Deltas continue across contour boundaries. The SAME bit encodes the
    // sign for short deltas and an omitted zero for long deltas.
    for (const bool x : {true, false}) {
      const int short_bit = x ? 0x02 : 0x04;
      const int same_bit = x ? 0x10 : 0x20;
      double coordinate = 0;
      for (std::size_t i = 0; i < count; ++i) {
        if (flags[i] & short_bit) {
          auto delta = reader.read_byte();
          if (!delta) {
            return Error{ErrorCode::UnexpectedEof, reader.position(), "Missing short glyph delta"};
          }
          coordinate += flags[i] & same_bit ? *delta : -*delta;
        } else if (!(flags[i] & same_bit)) {
          auto delta = reader.read_slice(2);
          if (!delta) {
            return Error{ErrorCode::UnexpectedEof, reader.position(), "Missing long glyph delta"};
          }
          coordinate += s16(*delta, 0);
        }
        auto& point = points_[base + i];
        point.on_curve = (flags[i] & 1) != 0;
        (x ? point.x : point.y) = coordinate;
      }
    }
    return {};
  }

  Result<void> composite(ByteReader& reader) {
    const auto base = points_.size();
    bool instructions = false;
    bool more = true;
    while (more) {
      const auto component = reader.read_slice(4);
      if (!component) {
        return Error{ErrorCode::UnexpectedEof, reader.position(), "Truncated glyph component"};
      }
      const auto flags = u16(*component, 0);
      const bool words = (flags & 1) != 0;
      const bool xy = (flags & 2) != 0;
      more = (flags & 0x20) != 0;
      instructions |= (flags & 0x100) != 0;
      const auto args = reader.read_slice(words ? 4 : 2);
      if (!args) {
        return Error{ErrorCode::UnexpectedEof, reader.position(), "Truncated component arguments"};
      }
      const auto first = words ? u16(*args, 0) : std::to_integer<std::uint16_t>((*args)[0]);
      const auto second = words ? u16(*args, 2) : std::to_integer<std::uint16_t>((*args)[1]);
      Matrix3x2 matrix;
      const auto scale = flags & 0xC8U;
      if (scale) {
        if (!std::has_single_bit(scale)) {
          return Error{ErrorCode::SyntaxError, reader.position(), "Conflicting glyph transforms"};
        }
        const auto values = reader.read_slice(scale == 8 ? 2 : scale == 64 ? 4 : 8);
        if (!values) {
          return Error{ErrorCode::UnexpectedEof, reader.position(), "Truncated glyph transform"};
        }
        auto fixed = [&](std::size_t pos) { return s16(*values, pos) / 16384.0; };
        matrix.a = fixed(0);
        matrix.d = fixed(values->size() - 2);
        if (scale == 0x80) {
          matrix.b = fixed(2);
          matrix.c = fixed(4);
        }
      }
      const auto child = points_.size();
      if (auto result = append(u16(*component, 2)); !result) {
        return result.error();
      }
      if (xy) {
        const auto delta = [words](std::uint16_t v) -> double {
          return words ? static_cast<std::int16_t>(v) : static_cast<std::int8_t>(v);
        };
        Point offset{delta(first), delta(second)};
        if ((flags & 0x1800) == 0x0800) {
          offset = matrix.transform_point(offset);
        }
        matrix.e = offset.x;
        matrix.f = offset.y;
      } else {
        if (first >= child - base || second >= points_.size() - child) {
          return Error{ErrorCode::SyntaxError, reader.position(), "Invalid component attachment"};
        }
        const auto& point = points_[child + second];
        const auto target = matrix.transform_point(point.x, point.y);
        matrix.e = points_[base + first].x - target.x;
        matrix.f = points_[base + first].y - target.y;
      }
      for (auto& point : std::span(points_).subspan(child)) {
        const auto result = matrix.transform_point(point.x, point.y);
        point.x = result.x;
        point.y = result.y;
      }
    }
    if (instructions && !skip_instructions(reader)) {
      return Error{ErrorCode::UnexpectedEof, reader.position(), "Truncated composite instructions"};
    }
    return {};
  }
};

}  // namespace

Result<GlyphOutline> TrueTypeFont::glyph_outline(std::uint32_t gid) const {
  if (loca_.empty()) {
    return Error{ErrorCode::NotFound, 0, "No TrueType outlines in this font"};
  }
  return OutlineReader(glyf_, loca_, limits_).read(gid);
}

}  // namespace vellum::content
