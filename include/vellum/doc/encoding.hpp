#pragma once

/**
 * @file vellum/doc/encoding.hpp
 * @ingroup vellum_doc
 * @brief PDF simple font encoding tables (WinAnsi, MacRoman, Standard, PDFDoc) and /Differences resolution.
 */

#include <array>
#include <bitset>
#include <cstdint>
#include <string>
#include <string_view>

#include "vellum/core/result.hpp"
#include "vellum/cos/object.hpp"

namespace vellum::doc {
class Document;
}

namespace vellum::doc {

using EncodingTable = std::array<std::string_view, 256>;

/// ISO 32000 Annex D. Unassigned positions contain ".notdef".
/// The returned table has static lifetime. Unknown names return nullptr.
[[nodiscard]] const EncodingTable* standard_encoding(std::string_view name) noexcept;

/// Adobe Glyph List 2.0, including the ITC Zapf Dingbats extension.
/// Unrecognized components contribute an empty string.
[[nodiscard]] std::string glyph_name_to_utf8(std::string_view name);

struct SimpleEncoding {
  std::array<std::string, 256> names;
  std::bitset<256> differences;
  const EncodingTable* base = nullptr;
  [[nodiscard]] std::string utf8(std::uint8_t code) const;
};

/// A null /Encoding or absent /BaseEncoding uses the font's built-in encoding.
/// Provide the document to follow indirect dictionary values and array entries.
[[nodiscard]] Result<SimpleEncoding> resolve_encoding(
    const cos::CosObject& encoding, std::string_view built_in = "StandardEncoding",
    const doc::Document* document = nullptr);

}  // namespace vellum::doc
