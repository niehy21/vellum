#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "vellum/core/result.hpp"

namespace vellum::doc::detail {

inline Result<std::uint32_t> next_scalar(std::string_view& text) {
  if (text.empty()) {
    return Error{ErrorCode::UnexpectedEof, 0, "Expected UTF-8 code point"};
  }
  const auto first = static_cast<unsigned char>(text.front());
  text.remove_prefix(1);
  if ((first >= 0x80 && first < 0xc2) || first >= 0xf5) {
    return Error{ErrorCode::SyntaxError, 0, "Invalid UTF-8 leading byte"};
  }
  const unsigned n = first < 0x80 ? 0U : first < 0xe0 ? 1U : first < 0xf0 ? 2U : 3U;
  std::uint32_t cp = first & (0x7fU >> n);
  for (unsigned i = 0; i < n; ++i) {
    if (text.empty() || (static_cast<unsigned char>(text.front()) & 0xc0U) != 0x80U) {
      return Error{ErrorCode::SyntaxError, 0, "Invalid UTF-8 continuation byte"};
    }
    cp = (cp << 6) | (static_cast<unsigned char>(text.front()) & 0x3fU);
    text.remove_prefix(1);
  }
  if ((n == 2 && cp < 0x800) || (n == 3 && cp < 0x10000) || (cp >= 0xd800 && cp <= 0xdfff) ||
      cp > 0x10ffff) {
    return Error{ErrorCode::SyntaxError, 0, "Invalid UTF-8 code point"};
  }
  return cp;
}

/// Append a validated Unicode scalar.
inline void append_utf8(std::string& out, std::uint32_t cp) {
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

}  // namespace vellum::doc::detail
