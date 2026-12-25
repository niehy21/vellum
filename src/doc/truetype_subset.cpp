#include "truetype_subset.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <limits>
#include <span>
#include <utility>

#include "../core/sfnt_cmap.hpp"
#include "cff_subset.hpp"
#include "utf8.hpp"
#include "vellum/core/byte_reader.hpp"

namespace vellum::doc::detail {
namespace {

using core::sfnt::Bytes;
using core::sfnt::s16;
using core::sfnt::u16;
using core::sfnt::u32;
using Codes = std::map<std::uint32_t, std::uint16_t>;

Error invalid(std::string message) {
  return {ErrorCode::SyntaxError, 0, std::move(message)};
}

Error too_large() {
  return {ErrorCode::DecompressionLimitExceeded, 0, "TrueType subset exceeds byte limit"};
}

void put16(FontBytes& bytes, std::size_t pos, std::uint16_t value) {
  bytes[pos] = static_cast<std::byte>(value >> 8);
  bytes[pos + 1] = static_cast<std::byte>(value & 255);
}

void put32(FontBytes& bytes, std::size_t pos, std::uint32_t value) {
  put16(bytes, pos, static_cast<std::uint16_t>(value >> 16));
  put16(bytes, pos + 2, static_cast<std::uint16_t>(value));
}

void word(FontBytes& bytes, std::uint16_t value) {
  bytes.resize(bytes.size() + 2);
  put16(bytes, bytes.size() - 2, value);
}

void pad(FontBytes& bytes) {
  while (bytes.size() % 4) bytes.push_back(std::byte{});
}

Result<Codes> lookup_glyphs(std::string_view text, Bytes cmap, std::size_t count,
                            const SecurityLimits& limits, SystemFontCoverage coverage) {
  Codes requested;
  while (!text.empty()) {
    auto scalar = next_scalar(text);
    if (!scalar)
      return scalar.error();
    const auto cp = scalar.value();
    if (cp != '\r' && cp != '\n')
      requested.try_emplace(cp == '\t' ? ' ' : cp, 0);
    if (requested.size() >= 65535 || requested.size() >= limits.max_container_elements)
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many characters in font subset"};
  }

  auto maps = core::sfnt::cmaps(cmap, limits);
  if (!maps)
    return maps.error();
  const auto& [full, bmp] = maps.value();
  if (full.data.empty() && bmp.data.empty())
    return invalid("OpenType font has no supported character map");
  auto remaining = limits.max_container_elements;
  auto assign = [&](std::uint32_t cp, std::uint16_t gid) {
    if (auto it = requested.find(cp); it != requested.end() && !it->second)
      it->second = gid;
  };
  if (auto status = visit_cmap(full, count, limits, remaining, assign); !status)
    return status.error();
  if (full.data.empty() || bmp.priority >= 8) {
    if (auto status = visit_cmap(bmp, count, limits, remaining, assign); !status)
      return status.error();
  }
  if (coverage == SystemFontCoverage::Available) {
    std::erase_if(requested, [](const auto& entry) { return !entry.second; });
    return requested;
  }
  for (const auto& [cp, gid] : requested) {
    if (!gid) {
      char hex[8];
      auto end = std::to_chars(hex, hex + sizeof(hex), cp, 16).ptr;
      return Error{ErrorCode::NotFound, 0, "Font has no glyph for U+" + std::string(hex, end)};
    }
  }
  return requested;
}

struct Glyph {
  std::uint16_t source = 0;
  bool active = false;
  std::size_t expanded = 0, depth = 0, points = 0, contours = 0;
  // Byte offsets relative to the beginning of this glyf record.
  std::vector<std::pair<std::size_t, std::uint16_t>> components;
};

bool skip_instructions(ByteReader& reader) {
  const auto length = reader.read_slice(2);
  return length && reader.skip(u16(*length, 0));
}

// Validate the complete record before copying it. Count coordinate bytes
// directly from the compressed flags without expanding the point array.
bool simple(ByteReader& reader, Glyph& glyph) {
  if (!glyph.contours && reader.at_eof())
    return true;
  const auto ends = reader.read_slice(glyph.contours * 2);
  if (!ends || !skip_instructions(reader))
    return false;
  for (std::size_t i = 0; i < glyph.contours; ++i) {
    const std::size_t points = u16(*ends, i * 2) + 1U;
    if (points <= glyph.points)
      return false;
    glyph.points = points;
  }
  std::size_t coordinates = 0;
  for (std::size_t i = 0; i < glyph.points;) {
    const auto flags = reader.read_byte();
    if (!flags)
      return false;
    std::size_t run = 1;
    if (*flags & 8) {
      const auto repeat = reader.read_byte();
      if (!repeat || *repeat >= glyph.points - i)
        return false;
      run += *repeat;
    }
    coordinates += run * ((*flags & 2) ? 1U : (*flags & 16) ? 0U : 2U);
    coordinates += run * ((*flags & 4) ? 1U : (*flags & 32) ? 0U : 2U);
    i += run;
  }
  return reader.skip(coordinates);
}

class GlyphSet {
public:
  GlyphSet(Bytes glyf, std::size_t count, const SecurityLimits& limits)
      : glyf_(glyf),
        limits_(limits),
        remap_(count, 0xffff),
        remaining_(limits.max_container_elements),
        remaining_bytes_(limits.max_decompressed_bytes) {}

  Result<void> collect(Bytes loca, bool long_offsets, Codes& codes) {
    for (std::size_t i = 0; i <= remap_.size(); ++i) {
      const auto pos = long_offsets ? u32(loca, i * 4) : 2U * u16(loca, i * 2);
      if (pos > glyf_.size() || (i && pos < offsets_.back()))
        return invalid("Invalid TrueType loca offset");
      offsets_.push_back(pos);
    }
    // GID zero is always .notdef. Distinct Unicode scalars can alias the
    // same outline. Give each its own CID/GID to keep ToUnicode reversible.
    add(0);
    for (auto& [cp, gid] : codes) gid = add(gid);
    for (std::size_t i = 0; i < glyphs.size(); ++i) {
      if (auto status = visit(i, 0); !status)
        return status.error();
    }
    return {};
  }

  Bytes data(std::size_t gid) const {
    return glyf_.subspan(offsets_[gid], offsets_[gid + 1] - offsets_[gid]);
  }

  std::vector<Glyph> glyphs;

private:
  Bytes glyf_;
  const SecurityLimits& limits_;
  std::vector<std::uint16_t> remap_;
  std::vector<std::size_t> offsets_;
  std::size_t remaining_;
  std::size_t remaining_bytes_;

  std::uint16_t add(std::uint16_t source) {
    const auto id = static_cast<std::uint16_t>(glyphs.size());
    if (remap_[source] == 0xffff)
      remap_[source] = id;
    glyphs.emplace_back().source = source;
    return id;
  }

  Result<void> visit(std::size_t id, std::size_t depth) {
    const auto max_depth = std::min<std::size_t>(64, limits_.max_nesting_depth);
    if (depth + glyphs[id].depth > max_depth)
      return Error{ErrorCode::NestingDepthExceeded, 0, "Composite glyph depth exceeded"};
    if (glyphs[id].active)
      return Error{ErrorCode::CycleDetected, 0, "Cyclic composite glyph"};
    if (glyphs[id].expanded)
      return {};
    glyphs[id].active = true;
    // Recursive visits can reallocate glyphs. Accumulate in a local value.
    Glyph glyph;
    glyph.source = glyphs[id].source;
    glyph.expanded = 1;
    ByteReader reader(data(glyph.source));
    // Bound work before traversing outlines duplicated by Unicode aliases.
    if (reader.size() > remaining_bytes_)
      return too_large();
    remaining_bytes_ -= reader.size();
    if (!reader.at_eof()) {
      const auto header = reader.read_slice(10);
      if (!header)
        return invalid("Truncated TrueType glyph");
      const auto contours = s16(*header, 0);
      if (contours >= 0) {
        glyph.contours = static_cast<std::size_t>(contours);
        if (!simple(reader, glyph))
          return invalid("Malformed simple TrueType glyph");
      } else if (auto status = composite(reader, glyph, depth); !status) {
        return status.error();
      }
      if (glyph.points > limits_.max_container_elements || glyph.points > 65535)
        return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many TrueType points"};
    }
    glyphs[id] = std::move(glyph);
    return {};
  }

  Result<void> composite(ByteReader& reader, Glyph& glyph, std::size_t depth) {
    bool more = true, instructions = false;
    while (more) {
      if (!remaining_ || glyph.components.size() >= 65535)
        return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many TrueType components"};
      --remaining_;
      const auto index = reader.position() + 2;
      const auto record = reader.read_slice(4);
      if (!record)
        return invalid("Truncated TrueType component");
      const auto flags = u16(*record, 0), source = u16(*record, 2);
      more = (flags & 0x20) != 0;
      instructions |= (flags & 0x100) != 0;
      const bool words = (flags & 1) != 0;
      const auto args = reader.read_slice(words ? 4 : 2);
      const auto scale = flags & 0xc8U;
      const auto transform_bytes = scale == 8 ? 2U : scale == 64 ? 4U : 8U;
      if (!args || source >= remap_.size() ||
          (scale && (!std::has_single_bit(scale) || !reader.skip(transform_bytes)))) {
        return invalid("Invalid TrueType component");
      }
      auto child = remap_[source];
      if (child == 0xffff) {
        if (glyphs.size() >= 65535 || glyphs.size() >= limits_.max_container_elements)
          return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many glyphs in font subset"};
        child = add(source);
      }
      if (auto status = visit(child, depth + 1); !status)
        return status.error();
      const auto& part = glyphs[child];
      if (!(flags & 2)) {
        const auto first = words ? u16(*args, 0) : std::to_integer<std::uint16_t>((*args)[0]);
        const auto second = words ? u16(*args, 2) : std::to_integer<std::uint16_t>((*args)[1]);
        if (first >= glyph.points || second >= part.points)
          return invalid("Invalid TrueType component attachment");
      }
      // Bound the fully expanded outline, including repeated shared components.
      if (part.expanded > limits_.max_container_elements - glyph.expanded ||
          part.points > 65535 - glyph.points)
        return Error{ErrorCode::ContainerLimitExceeded, 0, "TrueType composite is too large"};
      glyph.expanded += part.expanded;
      glyph.points += part.points;
      glyph.contours += part.contours;
      glyph.depth = std::max(glyph.depth, part.depth + 1);
      glyph.components.emplace_back(index, child);
    }
    if (instructions && !skip_instructions(reader))
      return invalid("Truncated TrueType composite instructions");
    return {};
  }
};

void search_fields(FontBytes& table, std::size_t start, std::size_t count, std::size_t stride) {
  const auto power = std::bit_floor(count);
  put16(table, start, static_cast<std::uint16_t>(power * stride));
  put16(table, start + 2, static_cast<std::uint16_t>(std::bit_width(power) - 1));
  put16(table, start + 4, static_cast<std::uint16_t>((count - power) * stride));
}

// The retained text glyphs are sorted by scalar and assigned sequential IDs,
// so an entire contiguous run can be represented by one cmap segment.
FontBytes character_map(const Codes& codes) {
  struct Range {
    std::uint32_t first, last;
    std::uint16_t gid;
  };
  std::vector<Range> ranges;
  for (const auto& [cp, gid] : codes) {
    if (!ranges.empty() && ranges.back().last + 1 == cp && cp != 0xffff)
      ranges.back().last = cp;
    else
      ranges.push_back({cp, cp, gid});
  }
  std::size_t bmp = 0;
  while (bmp < ranges.size() && ranges[bmp].last < 0xffff) ++bmp;
  const bool use4 = bmp < 8189;  // 16-bit length, plus final 0xffff segment
  const bool use12 = !use4 || bmp != ranges.size();
  FontBytes cmap(use4 && use12 ? 20 : 12);
  put16(cmap, 2, use4 && use12 ? 2 : 1);
  if (use4) {
    put16(cmap, 4, 3);
    put16(cmap, 6, 1);
    const auto base = cmap.size(), n = bmp + 1, bytes = 16 + 8 * n;
    put32(cmap, 8, static_cast<std::uint32_t>(base));
    cmap.resize(base + bytes);
    put16(cmap, base, 4);
    put16(cmap, base + 2, static_cast<std::uint16_t>(bytes));
    put16(cmap, base + 6, static_cast<std::uint16_t>(n * 2));
    search_fields(cmap, base + 8, n, 2);
    for (std::size_t i = 0; i < n; ++i) {
      const auto range = i == bmp ? Range{0xffff, 0xffff, 0} : ranges[i];
      put16(cmap, base + 14 + i * 2, static_cast<std::uint16_t>(range.last));
      put16(cmap, base + 16 + (n + i) * 2, static_cast<std::uint16_t>(range.first));
      put16(cmap, base + 16 + (n * 2 + i) * 2, static_cast<std::uint16_t>(range.gid - range.first));
    }
  }
  if (use12) {
    const std::size_t pos = use4 ? 12 : 4;
    put16(cmap, pos, 3);
    put16(cmap, pos + 2, 10);
    const auto base = cmap.size(), bytes = 16 + ranges.size() * 12;
    put32(cmap, pos + 4, static_cast<std::uint32_t>(base));
    cmap.resize(base + bytes);
    put16(cmap, base, 12);
    put32(cmap, base + 4, static_cast<std::uint32_t>(bytes));
    put32(cmap, base + 12, static_cast<std::uint32_t>(ranges.size()));
    for (std::size_t i = 0; i < ranges.size(); ++i) {
      put32(cmap, base + 16 + i * 12, ranges[i].first);
      put32(cmap, base + 20 + i * 12, ranges[i].last);
      put32(cmap, base + 24 + i * 12, ranges[i].gid);
    }
  }
  return cmap;
}

std::string subset_name(const SystemFontInfo& info, std::string_view fallback, std::uint32_t seed,
                        const Codes& codes) {
  std::string name;
  std::string_view raw = info.postscript_name.empty() ? info.display_name : info.postscript_name;
  if (raw.empty())
    raw = fallback;
  for (const char c : raw) {
    if (c > 32 && c < 127 && std::string_view("[](){}<>/%#+").find(c) == std::string_view::npos)
      name += c;
    if (name.size() == 56)
      break;
  }
  if (name.empty())
    name = "VellumFont";
  // Stable six-letter PDF subset tag derived from the face and scalar set.
  for (const auto c : name) seed = (seed ^ static_cast<unsigned char>(c)) * 16777619U;
  for (const auto& [cp, gid] : codes) seed = (seed ^ cp) * 16777619U;
  std::string tag(6, 'A');
  for (auto& c : tag) {
    c = static_cast<char>('A' + seed % 26);
    seed /= 26;
  }
  return tag + "+" + name;
}

FontBytes name_table(const std::string& name) {
  // Windows Unicode records for family, subfamily, unique, full and PS name.
  constexpr std::uint16_t ids[] = {1, 2, 3, 4, 6};
  constexpr std::size_t start = 6 + 12 * std::size(ids);
  FontBytes table(start);
  put16(table, 2, std::size(ids));
  put16(table, 4, start);
  for (std::size_t i = 0; i < std::size(ids); ++i) {
    const auto pos = 6 + i * 12;
    const std::string_view value =
        ids[i] == 2 ? std::string_view("Regular") : std::string_view(name);
    put16(table, pos, 3);
    put16(table, pos + 2, 1);
    put16(table, pos + 4, 0x409);
    put16(table, pos + 6, ids[i]);
    put16(table, pos + 8, static_cast<std::uint16_t>(value.size() * 2));
    put16(table, pos + 10, static_cast<std::uint16_t>(table.size() - start));
    for (char c : value) word(table, static_cast<std::uint16_t>(c));
  }
  return table;
}

std::uint32_t checksum(Bytes data) {
  std::uint32_t sum = 0;
  for (std::size_t i = 0; i < data.size(); i += 4) sum += u32(data, i);
  return sum;
}

Result<FontBytes> assemble(const FontTables& tables, std::size_t limit) {
  FontBytes bytes(12 + tables.size() * 16);
  put32(bytes, 0, 0x10000);
  put16(bytes, 4, static_cast<std::uint16_t>(tables.size()));
  search_fields(bytes, 6, tables.size(), 16);
  std::size_t record = 12, adjustment = 0;
  for (const auto& [tag, data] : tables) {
    const auto start = bytes.size();
    if (start > limit || data.size() > limit - start)
      return too_large();
    if (tag == "head")
      adjustment = start + 8;
    bytes.insert(bytes.end(), data.begin(), data.end());
    pad(bytes);
    if (bytes.size() > limit)
      return too_large();
    for (std::size_t i = 0; i < 4; ++i) bytes[record + i] = static_cast<std::byte>(tag[i]);
    put32(bytes, record + 4, checksum(Bytes(bytes).subspan(start)));
    put32(bytes, record + 8, static_cast<std::uint32_t>(start));
    put32(bytes, record + 12, static_cast<std::uint32_t>(data.size()));
    record += 16;
  }
  // The directory checksum for head is computed with checkSumAdjustment zero.
  put32(bytes, adjustment, 0xb1b0afbaU - checksum(bytes));
  return bytes;
}

Result<void> write_glyphs(FontTables& tables, const GlyphSet& set, FontSubset& subset,
                          std::size_t limit) {
  auto& head = tables["head"];
  auto& hhea = tables["hhea"];
  auto& maxp = tables["maxp"];
  const auto count = static_cast<std::uint16_t>(set.glyphs.size());
  const auto units = u16(head, 18);
  const std::size_t long_metrics = u16(hhea, 34);
  const Bytes metrics = tables["hmtx"];
  FontBytes loca, glyf, hmtx;
  std::uint16_t max_advance = 0;
  std::array<int, 4> bounds{32767, 32767, -32768, -32768};
  int min_lsb = 32767, min_rsb = 32767, max_extent = -32768;
  // Keep the source hint interpreter limits. Recompute the geometry maxima
  // over this set, including the full transitive shape of composite glyphs.
  maxp.resize(32);
  put32(maxp, 0, 0x10000);
  put16(maxp, 4, count);
  put32(maxp, 6, 0);
  put32(maxp, 10, 0);
  put32(maxp, 28, 0);
  auto raise_max = [&](std::size_t field, std::size_t value) {
    if (value > u16(maxp, field))
      put16(maxp, field, static_cast<std::uint16_t>(value));
  };
  raise_max(14, 1);
  for (const auto& glyph : set.glyphs) {
    const std::size_t source = glyph.source;
    const auto raw = set.data(source);
    const auto start = glyf.size();
    if (start > limit || raw.size() > limit - start)
      return too_large();
    word(loca, static_cast<std::uint16_t>(start >> 16));
    word(loca, static_cast<std::uint16_t>(start));
    glyf.insert(glyf.end(), raw.begin(), raw.end());
    for (const auto& [pos, gid] : glyph.components) put16(glyf, start + pos, gid);
    pad(glyf);
    if (glyf.size() > limit)
      return too_large();
    raise_max(glyph.depth ? 10 : 6, glyph.points);
    raise_max(glyph.depth ? 12 : 8, glyph.contours);
    raise_max(28, glyph.components.size());
    raise_max(30, glyph.depth);

    const auto advance = u16(metrics, std::min(source, long_metrics - 1) * 4);
    const int lsb =
        s16(metrics, source < long_metrics ? source * 4 + 2 : (source + long_metrics) * 2);
    word(hmtx, advance);
    word(hmtx, static_cast<std::uint16_t>(lsb));
    subset.widths_em.push_back(static_cast<double>(advance) / units);
    max_advance = std::max(max_advance, advance);
    if (glyph.contours) {
      const int extent = lsb + s16(raw, 6) - s16(raw, 2);
      min_lsb = std::min(min_lsb, lsb);
      min_rsb = std::min(min_rsb, advance - extent);
      max_extent = std::max(max_extent, extent);
      bounds[0] = std::min<int>(bounds[0], s16(raw, 2));
      bounds[1] = std::min<int>(bounds[1], s16(raw, 4));
      bounds[2] = std::max<int>(bounds[2], s16(raw, 6));
      bounds[3] = std::max<int>(bounds[3], s16(raw, 8));
    }
  }
  word(loca, static_cast<std::uint16_t>(glyf.size() >> 16));
  word(loca, static_cast<std::uint16_t>(glyf.size()));
  if (glyf.empty())
    glyf.resize(4);  // Empty .notdef or whitespace-only subset.
  tables["glyf"] = std::move(glyf);
  tables["loca"] = std::move(loca);
  tables["hmtx"] = std::move(hmtx);

  put32(head, 8, 0);
  put16(head, 50, 1);  // 32-bit loca offsets
  put16(hhea, 10, max_advance);
  put16(hhea, 34, count);
  if (bounds[0] <= bounds[2]) {
    for (std::size_t i = 0; i < 4; ++i)
      put16(head, 36 + i * 2, static_cast<std::uint16_t>(bounds[i]));
    put16(hhea, 12, static_cast<std::uint16_t>(min_lsb));
    put16(hhea, 14, static_cast<std::uint16_t>(min_rsb));
    put16(hhea, 16, static_cast<std::uint16_t>(max_extent));
  }
  for (std::size_t i = 0; i < 4; ++i)
    subset.bbox_em[i] = static_cast<double>(s16(head, 36 + 2 * i)) / units;
  return {};
}

void read_metrics(FontTables& tables, FontSubset& subset) {
  const auto units = u16(tables["head"], 18);
  const Bytes hhea = tables["hhea"], os2 = tables["OS/2"], post = tables["post"];
  if (s16(hhea, 4) > s16(hhea, 6)) {
    subset.ascent_em = static_cast<double>(s16(hhea, 4)) / units;
    subset.descent_em = static_cast<double>(s16(hhea, 6)) / units;
  }
  subset.cap_height_em = os2.size() >= 90 && s16(os2, 88) > 0
                             ? static_cast<double>(s16(os2, 88)) / units
                             : subset.ascent_em;
  if (!post.empty()) {
    subset.italic_angle = static_cast<std::int32_t>(u32(post, 4)) / 65536.0;
    subset.italic |= subset.italic_angle != 0;
    subset.fixed_pitch = u32(post, 12) != 0;
  }
}

void finish_truetype_tables(FontTables& tables, const FontSubset& subset) {
  const Bytes hhea = tables["hhea"];
  auto& os2 = tables["OS/2"];
  if (os2.empty()) {
    os2.resize(78);
    put16(os2, 4, subset.bold ? 700 : 400);
    put16(os2, 6, 5);
    put16(os2, 68, u16(hhea, 4));
    put16(os2, 70, u16(hhea, 6));
    put16(os2, 74, static_cast<std::uint16_t>(std::max<int>(0, s16(hhea, 4))));
    put16(os2, 76, static_cast<std::uint16_t>(std::max(0, -s16(hhea, 6))));
  }
  if (!subset.unicode_to_code.empty()) {
    const auto& codes = subset.unicode_to_code;
    put16(os2, 64, static_cast<std::uint16_t>(std::min(codes.begin()->first, 65535U)));
    put16(os2, 66, static_cast<std::uint16_t>(std::min(codes.rbegin()->first, 65535U)));
  } else {
    put32(os2, 64, 0);
  }
  auto& post = tables["post"];
  post.resize(32);
  put32(post, 0, 0x30000);  // No glyph names keyed by the source GIDs.
}

}  // namespace

Result<FontSubset> subset_sfnt(const FontSpec& spec, std::string_view utf8,
                               const SecurityLimits& limits, SystemFontCoverage coverage) {
  auto face = load_sfnt(spec, limits);
  if (!face)
    return face.error();
  auto& [info, tables] = face.value();
  const auto count = u16(tables["maxp"], 4);
  auto codes = lookup_glyphs(utf8, tables["cmap"], count, limits, coverage);
  if (!codes)
    return codes.error();
  FontSubset subset;
  if (coverage == SystemFontCoverage::Available && codes.value().empty())
    return subset;
  subset.bold = info.is_bold;
  subset.italic = info.is_italic;
  subset.unicode_to_code = std::move(codes.value());
  subset.base_font = subset_name(info, spec.name, u32(tables["head"], 8) ^ spec.face_index,
                                 subset.unicode_to_code);
  read_metrics(tables, subset);
  if (tables.contains("CFF ")) {
    if (auto status = subset_cff_font(tables, subset, limits); !status)
      return status.error();
    return subset;
  }
  const auto limit = std::min<std::size_t>(limits.max_decompressed_bytes,
                                           std::numeric_limits<std::uint32_t>::max());
  {
    GlyphSet set(tables["glyf"], count, limits);
    if (auto status =
            set.collect(tables["loca"], u16(tables["head"], 50) != 0, subset.unicode_to_code);
        !status)
      return status.error();
    if (auto status = write_glyphs(tables, set, subset, limit); !status)
      return status.error();
  }
  tables["name"] = name_table(subset.base_font);
  tables["cmap"] = character_map(subset.unicode_to_code);
  finish_truetype_tables(tables, subset);
  auto bytes = assemble(tables, limit);
  if (!bytes)
    return bytes.error();
  subset.bytes = std::move(bytes.value());
  return subset;
}

}  // namespace vellum::doc::detail
