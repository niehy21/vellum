#pragma once

/**
 * @file vellum/content/extractor.hpp
 * @ingroup vellum_content
 * @brief Glyph-accurate PDF text extractor honoring CTM, fonts, CMap/ToUnicode, and OCG visibility.
 */

#include <cstddef>
#include <map>
#include <span>
#include <string>
#include <vector>

#include "vellum/content/interpreter.hpp"

namespace vellum::content {

class FontCache;

struct ExtractOptions {
  bool include_invisible_text = false;  // Include arbitrary Tr = 3 text in addition to OCR layers.
  bool clip_to_crop_box = true;         // False preserves off-page bounds in the same coordinates.
  InterpretOptions interpret{};
  bool include_free_text = false;    // Also read visible FreeText normal appearance streams.
  bool include_form_fields = false;  // Read visible Widget appearances, never raw field values.
  std::map<cos::CosRef, bool> layer_overrides{};  // Replaces individual /D states for this read.
};

/// One decoded code (possibly a ligature) or a complete /ActualText replacement.
/// All coordinates and distances use the visual coordinate system of PageText.
struct TextGlyph {
  std::string utf8;
  Rect bbox{};
  Point baseline_origin{};  // Risen writing origin, before the vertical /W2 position correction.
  std::string font_name;
  double font_size = 0;  // Effective height of one em after text and graphics transforms.
  bool is_bold = false;
  bool is_italic = false;
  bool is_space = false;     // Decoded space. PDF Tw uses the original single-byte code instead.
  bool is_vertical = false;  // Font writing mode, independent of rotation.
  int render_mode = 0;
  Point direction{};        // Unit vector along the writing direction, zero when unspecified.
  double space_width = 0;   // Nominal space width in visual units.
  double advance = 0;       // Glyph displacement along direction, excluding Tc, Tw and TJ.
  double char_spacing = 0;  // Signed contribution of Tc along direction.
  std::size_t source_offset = 0;  // Page content show, or outermost Form invocation.
};

/// A text-show operation or a replacement, indexed into PageText::glyphs.
struct TextSpan {
  std::string utf8_text;
  Rect bbox{};
  std::string font_name;
  double font_size = 0.0;
  std::size_t first_glyph = 0;
  std::size_t glyph_count = 0;
};

/// Visual coordinates have (0,0) at the top left of the visible page after
/// /CropBox (default /MediaBox) and clockwise /Rotate. X increases rightward,
/// Y downward. Width and height reflect rotation. Glyphs are in content order.
struct PageText {
  std::size_t page_index = 0;
  double page_width = 0;
  double page_height = 0;
  std::vector<TextGlyph> glyphs;
  std::vector<TextSpan> spans;
};

class TextExtractor {
public:
  /// Reuse a cache across pages of the same unchanged document. A null cache
  /// or one belonging to another document selects a local cache.
  [[nodiscard]] Result<PageText> extract_page(const doc::Document& document, std::size_t page_index,
                                              ExtractOptions opts = {},
                                              FontCache* font_cache = nullptr) const;
  /// Empty indices select all pages. Otherwise preserve zero-based order and repetitions.
  /// Output is limited to max_container_elements glyphs per page, max_object_count
  /// glyphs overall and max_decompressed_bytes of glyph text and font names.
  [[nodiscard]] Result<std::vector<PageText>> extract_document(
      const doc::Document& document, std::span<const std::size_t> page_indices = {},
      ExtractOptions opts = {}, FontCache* font_cache = nullptr) const;
};

}  // namespace vellum::content
