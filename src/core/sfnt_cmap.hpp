#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include "vellum/core/result.hpp"

namespace vellum::core::sfnt {
using Bytes = std::span<const std::byte>;

// Fixed-size fields are read only after validating their containing record.
inline std::uint16_t u16(Bytes bytes, std::size_t offset) {
  return static_cast<std::uint16_t>((std::to_integer<unsigned>(bytes[offset]) << 8) |
                                    std::to_integer<unsigned>(bytes[offset + 1]));
}

inline std::int16_t s16(Bytes bytes, std::size_t offset) {
  return static_cast<std::int16_t>(u16(bytes, offset));
}

inline std::uint32_t u32(Bytes bytes, std::size_t offset) {
  return (static_cast<std::uint32_t>(u16(bytes, offset)) << 16) | u16(bytes, offset + 2);
}

// Platform 1, encoding 0 uses Mac OS Roman, which includes characters absent
// from PDF MacRomanEncoding. Only use it when no Unicode cmap is available.
inline constexpr std::uint16_t kMacRomanHigh[] = {
    0x00C4, 0x00C5, 0x00C7, 0x00C9, 0x00D1, 0x00D6, 0x00DC, 0x00E1, 0x00E0, 0x00E2, 0x00E4, 0x00E3,
    0x00E5, 0x00E7, 0x00E9, 0x00E8, 0x00EA, 0x00EB, 0x00ED, 0x00EC, 0x00EE, 0x00EF, 0x00F1, 0x00F3,
    0x00F2, 0x00F4, 0x00F6, 0x00F5, 0x00FA, 0x00F9, 0x00FB, 0x00FC, 0x2020, 0x00B0, 0x00A2, 0x00A3,
    0x00A7, 0x2022, 0x00B6, 0x00DF, 0x00AE, 0x00A9, 0x2122, 0x00B4, 0x00A8, 0x2260, 0x00C6, 0x00D8,
    0x221E, 0x00B1, 0x2264, 0x2265, 0x00A5, 0x00B5, 0x2202, 0x2211, 0x220F, 0x03C0, 0x222B, 0x00AA,
    0x00BA, 0x03A9, 0x00E6, 0x00F8, 0x00BF, 0x00A1, 0x00AC, 0x221A, 0x0192, 0x2248, 0x2206, 0x00AB,
    0x00BB, 0x2026, 0x00A0, 0x00C0, 0x00C3, 0x00D5, 0x0152, 0x0153, 0x2013, 0x2014, 0x201C, 0x201D,
    0x2018, 0x2019, 0x00F7, 0x25CA, 0x00FF, 0x0178, 0x2044, 0x20AC, 0x2039, 0x203A, 0xFB01, 0xFB02,
    0x2021, 0x00B7, 0x201A, 0x201E, 0x2030, 0x00C2, 0x00CA, 0x00C1, 0x00CB, 0x00C8, 0x00CD, 0x00CE,
    0x00CF, 0x00CC, 0x00D3, 0x00D4, 0xF8FF, 0x00D2, 0x00DA, 0x00DB, 0x00D9, 0x0131, 0x02C6, 0x02DC,
    0x00AF, 0x02D8, 0x02D9, 0x02DA, 0x00B8, 0x02DD, 0x02DB, 0x02C7,
};

inline constexpr std::uint32_t kUnmapped = 0x110000;

struct Subtable {
  Bytes data;
  unsigned priority = 0;
  bool mac_roman = false;
};

Result<void> visit_cmap(const Subtable& table, std::size_t num_glyphs, const SecurityLimits& limits,
                        std::size_t& remaining, auto&& visit) {
  if (table.data.empty()) {
    return {};
  }
  const auto data = table.data;
  const auto format = u16(data, 0);
  const Error invalid{ErrorCode::SyntaxError, 0, "Invalid SFNT cmap subtable"};
  const Error limit{ErrorCode::ContainerLimitExceeded, 0, "SFNT cmap expansion limit exceeded"};
  auto add = [&](std::uint32_t cp, std::uint32_t gid) {
    if (gid && gid < num_glyphs && !(cp >= 0xD800 && cp <= 0xDFFF)) {
      if (table.mac_roman && cp >= 128 && cp < 256) {
        cp = kMacRomanHigh[cp - 128];
      }
      --remaining;
      visit(cp, static_cast<std::uint16_t>(gid));
    }
  };
  if (format == 0 || format == 6) {
    if (data.size() < (format == 0 ? 262U : 10U)) {
      return invalid;
    }
    const std::size_t count = format == 0 ? 256U : u16(data, 8);
    const std::uint32_t start = format == 0 ? 0U : u16(data, 6);
    if (format == 6 && (count > (data.size() - 10) / 2 || count > 65536 - start)) {
      return invalid;
    }
    if (count > remaining) {
      return limit;
    }
    for (std::uint32_t i = 0; i < count; ++i) {
      add(start + i, format == 0 ? std::to_integer<unsigned>(data[6 + i]) : u16(data, 10 + i * 2));
    }
    return {};
  }
  if (format == 12) {
    if (data.size() < 16 || u32(data, 12) > (data.size() - 16) / 12) {
      return invalid;
    }
    const std::size_t count = u32(data, 12);
    if (count > limits.max_container_elements) {
      return limit;
    }
    std::uint32_t previous = 0;
    for (std::size_t i = 0; i < count; ++i) {
      const auto pos = 16 + 12 * i;
      const auto first = u32(data, pos);
      const auto last = u32(data, pos + 4);
      const auto gid = u32(data, pos + 8);
      if (first > last || last > 0x10FFFF || (i && first <= previous) || gid >= num_glyphs ||
          last - first >= num_glyphs - gid) {
        return invalid;
      }
      if (last - first + 1 > remaining) {
        return limit;
      }
      for (auto cp = first; cp <= last; ++cp) {
        add(cp, gid + (cp - first));
      }
      previous = last;
    }
    return {};
  }
  // Format 4. idRangeOffset is measured from its own word, and a zero
  // glyphIdArray entry remains .notdef even with a nonzero idDelta.
  if (data.size() < 16 || u16(data, 6) % 2 != 0) {
    return invalid;
  }
  const std::size_t segments = u16(data, 6) / 2;
  if (!segments || segments > (data.size() - 16) / 8 || u16(data, 12 + segments * 2) != 0xFFFF) {
    return invalid;
  }
  if (segments > limits.max_container_elements) {
    return limit;
  }
  std::uint32_t previous = 0;
  for (std::size_t i = 0; i < segments; ++i) {
    const std::uint32_t first = u16(data, 16 + segments * 2 + i * 2);
    const std::uint32_t last = u16(data, 14 + i * 2);
    const auto delta = u16(data, 16 + segments * 4 + i * 2);
    const auto pos = 16 + segments * 6 + i * 2;
    const auto offset = u16(data, pos);
    if (first > last || (i && first <= previous) ||
        (offset && (offset % 2 || pos + offset < 16 + segments * 8 ||
                    pos + offset + 2 * (last - first + 1) > data.size()))) {
      return invalid;
    }
    if (last - first + 1 > remaining) {
      return limit;
    }
    for (auto cp = first; cp <= last; ++cp) {
      const auto glyph = offset ? u16(data, pos + offset + 2 * (cp - first)) : cp;
      if (!offset || glyph) {
        add(cp, (glyph + delta) & 0xFFFF);
      }
    }
    previous = last;
  }
  return {};
}

struct Cmaps {
  Subtable full, bmp;
};

// Share validation and subtable priority between extraction and embedding.
// Callers visit the full map first and use BMP entries to fill holes only.
inline Result<Cmaps> cmaps(Bytes data, const SecurityLimits& limits) {
  if (data.size() < 4 || u16(data, 0) != 0 || u16(data, 2) > (data.size() - 4) / 8) {
    return Error{ErrorCode::InvalidHeader, 0, "Invalid SFNT cmap header"};
  }
  const std::size_t count = u16(data, 2);
  if (count > limits.max_container_elements) {
    return Error{ErrorCode::ContainerLimitExceeded, 2, "Too many SFNT cmap subtables"};
  }
  Subtable full, bmp;
  for (std::size_t i = 0; i < count; ++i) {
    const auto pos = 4 + 8 * i;
    const auto platform = u16(data, pos);
    const auto encoding = u16(data, pos + 2);
    const auto offset = u32(data, pos + 4);
    if (offset < 4 + 8 * count || offset > data.size() - 2) {
      return Error{ErrorCode::SyntaxError, pos, "Invalid SFNT cmap offset"};
    }
    const auto sub = data.subspan(offset);
    const auto format = u16(sub, 0);
    if (format != 0 && format != 4 && format != 6 && format != 12) {
      continue;
    }
    if (sub.size() < (format == 12 ? 8U : 4U)) {
      return Error{ErrorCode::UnexpectedEof, offset, "Truncated SFNT cmap subtable"};
    }
    const auto length = format == 12 ? u32(sub, 4) : u16(sub, 2);
    if (length < 4 || length > sub.size()) {
      return Error{ErrorCode::SyntaxError, offset, "Invalid SFNT cmap length"};
    }
    const bool unicode = platform == 0 || (platform == 3 && (encoding == 1 || encoding == 10));
    const bool symbol = platform == 3 && encoding == 0;
    const bool roman = platform == 1 && encoding == 0;
    if (!unicode && !symbol && !roman) {
      continue;
    }
    auto& best = format == 12 ? full : bmp;
    const unsigned rank = (unicode  ? 8U
                           : symbol ? 4U
                                    : 0U) +
                          (format == 4   ? 3U
                           : format == 6 ? 2U
                                         : 1U);
    if (rank > best.priority && (format != 12 || unicode)) {
      best = {sub.first(length), rank, roman};
    }
  }
  return Cmaps{full, bmp};
}

}  // namespace vellum::core::sfnt
