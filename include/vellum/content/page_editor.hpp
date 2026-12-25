#pragma once

/**
 * @file vellum/content/page_editor.hpp
 * @ingroup vellum_content
 * @brief Direct page text/image object editor, paragraph reflow engine, and CoW Form XObject editor.
 */

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "vellum/content/geometry.hpp"
#include "vellum/doc/document.hpp"
#include "vellum/doc/font_embed.hpp"

namespace vellum::content {

enum class PageObjectKind { Text, Image };

enum class ParagraphAlignment { Left, Center, Right };

/// Optional layout hints from a reflowed line. Lengths are in em units so
/// they follow scaling of the invoking Form. No source string is duplicated.
struct ParagraphLine {
  double width_em = 0;
  double height_em = 0;
  double leading_em = 0;
  ParagraphAlignment alignment = ParagraphAlignment::Left;
  std::size_t index = 0;
  std::size_t marker_offset = 0;
  int separator = 0;  // Negative counts wrap spaces, positive counts explicit breaks.
  std::size_t trailing_breaks = 0;
};

/// One invocation along a path from a page to an editable object. Offsets
/// identify the exact Do in the decoded parent stream, even for repeated
/// invocations with the same name and reference.
struct FormInvocation {
  cos::CosRef ref{};
  std::size_t begin_offset = 0;
  std::size_t end_offset = 0;
  bool operator==(const FormInvocation&) const = default;
};

/// One text showing operation or Image XObject invocation in a page or Form.
/// IDs are local to this snapshot. Refresh after mutating the document.
/// All visual coordinates are points from the top left of the rotated crop box.
struct EditablePageObject {
  std::size_t id = 0;
  PageObjectKind kind = PageObjectKind::Text;
  Rect visual_bbox{};
  std::string text;
  std::string font_name;
  double font_size = 12;  // Visual em height in page points.
  std::array<double, 3> color_rgb{};
  std::string resource_name;
  std::uint32_t pixel_width = 0;
  std::uint32_t pixel_height = 0;
  std::size_t op_index = 0;
  std::size_t begin_offset = 0;  // Half-open span in coalesced page content or innermost Form.
  std::size_t end_offset = 0;
  Matrix3x2 ctm{};                        // Local to PDF user space before the page transform.
  std::vector<FormInvocation> form_path;  // Outermost invocation first.
  Point baseline_origin{};
  Point direction{};
  std::optional<ParagraphLine> paragraph_line{};
  double leading = 0;      // Visual distance corresponding to TL, if set.
  Point line_direction{};  // Unit vector from a baseline to the next (can include shear).
  Rect reading_bbox{};     // Bounds along direction and line_direction, before axis alignment.
};

[[nodiscard]] Result<std::vector<EditablePageObject>> list_page_objects(const doc::Document& doc,
                                                                        std::size_t page_index);
[[nodiscard]] Result<void> move_page_object(doc::Document& doc, std::size_t page_index,
                                            std::size_t object_id, double visual_dx,
                                            double visual_dy);
[[nodiscard]] Result<void> resize_page_image(doc::Document& doc, std::size_t page_index,
                                             std::size_t object_id, Rect new_visual_bbox);
[[nodiscard]] Result<void> replace_page_image(doc::Document& doc, std::size_t page_index,
                                              std::size_t object_id,
                                              std::span<const std::byte> png_or_jpeg_bytes);
/// Paint an upright image above existing page content. Returns its local editable object ID.
[[nodiscard]] Result<std::size_t> insert_page_image(doc::Document& doc, std::size_t page_index,
                                                    Rect visual_rect,
                                                    std::span<const std::byte> png_or_jpeg_bytes);
/// An empty string deletes this run. Without a delta the baseline origin
/// is retained. With a delta the new visual bbox is positioned relative
/// to the old top-left corner, including when size and text also change.
[[nodiscard]] Result<void> edit_page_text(doc::Document& doc, std::size_t page_index,
                                          std::size_t object_id, std::string_view new_utf8_text,
                                          std::optional<double> font_size = {},
                                          std::optional<std::array<double, 3>> color_rgb = {},
                                          std::optional<Point> visual_delta = {},
                                          std::optional<doc::FontSpec> font = {});
[[nodiscard]] Result<void> delete_page_object(doc::Document& doc, std::size_t page_index,
                                              std::size_t object_id);

/// A continuous block in one page or Form invocation. The text is the
/// editable logical string with soft wraps joined and hard breaks retained.
/// The box is in the same visual coordinates as EditablePageObject.
struct EditableParagraph {
  std::size_t id = 0;
  Rect visual_bbox{};
  std::string text;
  std::string font_name;
  double font_size = 12;
  std::array<double, 3> color_rgb{};
  double leading = 0;
  std::vector<std::size_t> object_ids;
  ParagraphAlignment alignment = ParagraphAlignment::Left;
  Rect reading_bbox{};  // Preserves rotated and skewed line lengths across re-edits.
};

/// Reuse an existing list_page_objects snapshot. IDs are paragraph indices
/// valid until the next edit to this page.
[[nodiscard]] std::vector<EditableParagraph> group_page_paragraphs(
    std::span<const EditablePageObject> objects);
[[nodiscard]] Result<std::vector<EditableParagraph>> list_page_paragraphs(const doc::Document& doc,
                                                                          std::size_t page_index);

/// Reflow within the given width. Height grows to accommodate extra lines.
/// Omitting style parameters retains the original style. Empty text deletes.
[[nodiscard]] Result<void> edit_page_paragraph(doc::Document& doc, std::size_t page_index,
                                               std::size_t paragraph_id,
                                               std::string_view new_utf8_text,
                                               std::optional<doc::FontSpec> font = {},
                                               std::optional<double> font_size = {},
                                               std::optional<std::array<double, 3>> color_rgb = {},
                                               std::optional<Rect> visual_rect = {});

}  // namespace vellum::content
