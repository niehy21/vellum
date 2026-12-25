#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <string>
#include <string_view>

namespace vellum::studio::detail {

// Locale-independent full case folding, without normalization. Folding an entire
// glyph at once lets callers map expanded strings back to the original bounds.
inline void append_folded(std::string& out, std::string_view utf8) {
  struct Mapping {
    std::uint32_t first, last, destination;
    std::uint32_t step = 1;               // Alternating upper/lower pairs have step 2.
    std::uint32_t second = 0, third = 0;  // Only for one-to-many mappings.
  };
  static constexpr Mapping mappings[]{
#include "case_fold.inc"
  };

  const auto append = [&](std::uint32_t scalar) {
    if (scalar < 128) {
      out += static_cast<char>(scalar);
      return;
    }
    const auto bits = scalar < 0x800 ? 6U : scalar < 0x10000 ? 12U : 18U;
    const auto lead = bits == 6 ? 0xc0U : bits == 12 ? 0xe0U : 0xf0U;
    out += static_cast<char>(lead | (scalar >> bits));
    for (auto shift = bits; shift != 0; shift -= 6) {
      out += static_cast<char>(0x80U | ((scalar >> (shift - 6)) & 63U));
    }
  };

  while (!utf8.empty()) {
    const auto lead = static_cast<unsigned char>(utf8.front());
    if (lead < 128) {
      out += static_cast<char>(lead >= 'A' && lead <= 'Z' ? lead + ('a' - 'A') : lead);
      utf8.remove_prefix(1);
      continue;
    }
    const std::size_t size = lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
    std::uint32_t scalar = lead & (0x7fU >> size);
    bool valid = lead >= 0xc2 && lead <= 0xf4 && utf8.size() >= size;
    for (std::size_t i = 1; valid && i < size; ++i) {
      const auto next = static_cast<unsigned char>(utf8[i]);
      valid = (next & 0xc0U) == 0x80U;
      scalar = (scalar << 6) | (next & 63U);
    }
    if (!valid || (size == 3 && scalar < 0x800) || (size == 4 && scalar < 0x10000) ||
        (scalar >= 0xd800 && scalar <= 0xdfff) || scalar > 0x10ffff) {
      // Preserve malformed input byte-for-byte instead of swallowing adjacent text.
      out += utf8.front();
      utf8.remove_prefix(1);
      continue;
    }
    auto it = std::ranges::lower_bound(mappings, scalar, {}, &Mapping::last);
    if (it == std::end(mappings) || scalar < it->first || (scalar - it->first) % it->step) {
      out += utf8.substr(0, size);
    } else {
      append(it->destination + (scalar - it->first));
      if (it->second) {
        append(it->second);
      }
      if (it->third) {
        append(it->third);
      }
    }
    utf8.remove_prefix(size);
  }
}

}  // namespace vellum::studio::detail
