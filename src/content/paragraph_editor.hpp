#pragma once

#include "vellum/content/content_stream.hpp"
#include "vellum/content/font.hpp"
#include "vellum/content/page_editor.hpp"

namespace vellum::content::detail {

std::optional<ParagraphLine> paragraph_hint(const ContentOp& op);
Matrix3x2 reading_axes(const EditablePageObject& item);

struct ParagraphPaint {
  const EditableParagraph& paragraph;
  const PdfFont& font;
  std::string_view text;  // Normalized UTF-8, including hard breaks.
  std::string_view raw;   // Font-encoded bytes, excluding hard breaks.
  double size;
  Rect box;
  Matrix3x2 axes;
  double horizontal_scale;
  Matrix3x2 visual_to_local;
  std::size_t max_lines;
};

Result<std::vector<ContentOp>> reflow(const ParagraphPaint& paint);

}  // namespace vellum::content::detail
