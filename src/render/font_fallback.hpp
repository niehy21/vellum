#pragma once

#include "vellum/content/font.hpp"

namespace vellum::render::detail {

// The SFNT supplies the Unicode cmap for both outline formats. An OpenType
// CFF glyph is addressed by that GID directly, independently of its charset.
struct SubstituteFont {
  std::shared_ptr<const content::TrueTypeFont> sfnt;
  std::shared_ptr<const content::VectorFont> cff;

  explicit operator bool() const noexcept { return static_cast<bool>(sfnt); }
};

struct SubstituteGlyph {
  std::shared_ptr<const content::TrueTypeFont> font;
  std::uint32_t gid = 0;
  std::shared_ptr<const content::VectorFont> vector_font{};

  [[nodiscard]] content::Matrix3x2 font_matrix(bool italic) const noexcept {
    content::Matrix3x2 matrix;
    if (italic && font && !font->is_italic()) {
      matrix.c = .2125;
    }
    return matrix;
  }
};

// Resolve once per text show, then consult the immutable cmap without
// touching the process cache unless the primary face lacks a character.
class FontFallback {
public:
  explicit FontFallback(const content::FontMetrics& metrics);
  [[nodiscard]] SubstituteGlyph glyph(const content::DecodedGlyph& code) const;

private:
  SubstituteFont primary_;
  bool bold_, italic_, symbol_ = false;
};

}  // namespace vellum::render::detail
