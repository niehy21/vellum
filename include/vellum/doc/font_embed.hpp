#pragma once

/**
 * @file vellum/doc/font_embed.hpp
 * @ingroup vellum_doc
 * @brief Built-in Standard 14 lookup, OS TrueType/OTF CFF font discovery, and Unicode font subset embedding.
 */

#include <cstdint>
#include <filesystem>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "vellum/core/result.hpp"
#include "vellum/cos/object.hpp"

namespace vellum::doc {

class Document;

enum class FontKind { Builtin, System };

struct FontSpec {
  FontKind kind = FontKind::Builtin;
  std::string name;  // Standard 14 PostScript name or system display name.
  std::filesystem::path file_path{};
  std::uint32_t face_index = 0;
  bool operator==(const FontSpec&) const = default;
};

struct SystemFontInfo {
  std::string display_name;
  std::string family;
  std::string subfamily;
  std::string postscript_name;
  std::filesystem::path file_path;
  std::uint32_t face_index = 0;
  bool is_bold = false;
  bool is_italic = false;
  std::vector<std::string> localized_names{};
};

[[nodiscard]] std::span<const std::string_view> builtin_font_names() noexcept;
[[nodiscard]] std::vector<SystemFontInfo> discover_system_fonts();

struct EmbeddedFont {
  cos::CosObject font_resource;
  std::string pdf_base_font;
  bool is_composite = false;
  double ascent_em = 0.8;
  double descent_em = -0.2;
  std::map<std::uint32_t, std::uint16_t> unicode_to_code;
  std::map<std::uint16_t, double> code_width_em;

  /// Encode a single line as raw PDF string bytes. Missing characters use
  /// '?' for simple fonts and .notdef for subsets. Check can_encode for lossless edits.
  [[nodiscard]] std::string encode_utf8(std::string_view utf8) const;
  [[nodiscard]] bool can_encode(std::string_view utf8) const;
  [[nodiscard]] double width_em(std::string_view utf8) const;
};

/// A system face is subsetted to the requested text. Only the resulting PDF
/// resources, never the local font path, are stored in the document.
[[nodiscard]] Result<EmbeddedFont> embed_font_for_text(Document& doc, const FontSpec& spec,
                                                       std::string_view utf8_text);

/// A multi-face compositor may request only the supported scalars of a system
/// font and assign the rest to other fonts using unicode_to_code. In Available
/// mode an entirely uncovered request returns an empty face with no resource.
/// Standard 14 faces always retain their fixed encodings.
enum class SystemFontCoverage { RequireAll, Available };
[[nodiscard]] Result<EmbeddedFont> embed_font_for_text(Document& doc, const FontSpec& spec,
                                                       std::string_view utf8_text,
                                                       SystemFontCoverage coverage);

/// Query a Standard 14 encoding and its metrics without opening a document.
[[nodiscard]] Result<EmbeddedFont> builtin_font(std::string_view name);

}  // namespace vellum::doc
