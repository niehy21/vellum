#pragma once

/**
 * @file vellum/doc/annotations.hpp
 * @ingroup vellum_doc
 * @brief PDF annotation CRUD, markup/shape/callout/stamp/link models, measurement metadata, and appearance generation.
 */

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "vellum/doc/font_embed.hpp"
#include "vellum/doc/pages.hpp"

namespace vellum::doc {

using AnnotationPoint = std::array<double, 2>;
using AnnotationPath = std::vector<AnnotationPoint>;
using InkStrokes = std::vector<AnnotationPath>;
enum class LineEnding { None, OpenArrow, ClosedArrow, Circle, Diamond };
using LineEndings = std::array<LineEnding, 2>;  // Start, end.

struct MeasureScale {
  std::string unit = "pt";  // pt, mm, cm, in or m
  double ratio = 1;         // Real length / paper length (1 cm = 1 m gives 100).
  bool operator==(const MeasureScale&) const = default;
};

struct Measurement {
  double distance = 0;   // Open path length.
  double perimeter = 0;  // Includes the closing edge of a polygon.
  double area = 0;       // In square units, independent of orientation.
};

/// Input points are in PDF points. Two points give a distance, three or more
/// give a polygon's perimeter and area in addition to the open path length.
[[nodiscard]] Result<Measurement> measure_geometry(std::span<const AnnotationPoint> points,
                                                   const MeasureScale& scale = {});
[[nodiscard]] std::string measurement_label(const Measurement& result, const MeasureScale& scale,
                                            bool area);

/// Page indices and /Annots positions are zero-based. Rectangles are in PDF
/// user space. Text strings use UTF-8. URI actions retain their original bytes.
struct AnnotationInfo {
  std::size_t index = 0;
  cos::CosRef ref{};  // {0, 0} for a direct annotation dictionary.
  std::string subtype;
  PageBox rect{};
  std::optional<std::string> contents{};
  std::optional<std::string> author{};
  std::optional<std::string> uri{};
  std::optional<std::size_t> dest_page{};
  std::optional<std::string> overlay_text{};
  std::vector<PageBox> quad_rects{};
  std::optional<std::array<double, 3>> color_rgb{};
  std::optional<std::array<double, 3>> interior_color_rgb{};
  double opacity = 1;
  double border_width = 1;
  double font_size = 12;
  InkStrokes ink_strokes{};
  std::uint32_t flags = 0;
  int rotation = 0;
  std::string font_name{};  // FreeText /BaseFont, including any subset tag.
  bool font_is_composite = false;
  std::optional<Destination> destination{};  // When present, dest_page is destination->page.
  AnnotationPath vertices{};
  LineEndings line_endings{};
  double cloudy_intensity = 0;
  AnnotationPath callout{};
  std::optional<PageBox> text_box{};
  std::string stamp_name{};
  std::optional<MeasureScale> measure{};
};

struct NewAnnotation {
  // Link, Text, Highlight, Underline, StrikeOut, Ink, FreeText, Square, Circle,
  // Line, Polygon, PolyLine, Stamp or Redact.
  std::string subtype;
  PageBox rect{};
  std::optional<std::string> contents{};
  std::optional<std::string> author{};
  std::optional<std::string> uri{};  // Non-empty Link URI, exclusive with an internal target.
  std::optional<std::array<double, 3>> color_rgb{};
  std::optional<std::string> overlay_text{};
  std::optional<std::array<double, 3>> interior_color_rgb{};
  std::optional<double> opacity{};       // Defaults to 0.35 for Highlight, 1 otherwise.
  std::optional<double> border_width{};  // FreeText and Link default to no border.
  double font_size = 12;
  std::vector<PageBox> quad_rects{};
  InkStrokes ink_strokes{};
  std::uint32_t flags = 4;                 // Print.
  std::optional<std::size_t> dest_page{};  // Internal Link, exclusive with uri.
  int rotation = 0;                // Counterclockwise text / markup rotation in PDF user space.
  std::optional<FontSpec> font{};  // FreeText defaults to Helvetica.
  std::optional<Destination> destination{};  // Takes priority over dest_page (whole page).
  AnnotationPath vertices{};                 // Ordered /L endpoints or polygon / polyline vertices.
  LineEndings line_endings{};
  double cloudy_intensity = 0;        // 0 disables cloudy borders. Maximum 2.
  AnnotationPath callout{};           // FreeText leader, target, optional knee, box edge.
  std::optional<PageBox> text_box{};  // FreeText box inside the complete callout rect.
  std::string stamp_name{};           // Approved, Confidential, Draft, Reviewed, Final or Custom.
  std::optional<MeasureScale> measure{};  // Line or Polygon. Generates a dimension caption.
  std::vector<std::byte> stamp_image{};   // PNG or JPEG. Built-ins take localized contents.
};

/// Unspecified properties are preserved. Changing rect scales existing quads
/// and paths to fit unless explicit replacement geometry is provided. For Link,
/// set a non-empty uri, destination or dest_page to replace the entire target.
struct AnnotationPatch {
  std::optional<PageBox> rect{};
  std::optional<std::string> contents{};
  std::optional<std::string> author{};
  std::optional<std::string> uri{};
  std::optional<std::array<double, 3>> color_rgb{};
  std::optional<std::string> overlay_text{};
  std::optional<std::array<double, 3>> interior_color_rgb{};
  std::optional<double> opacity{};
  std::optional<double> border_width{};
  std::optional<double> font_size{};
  std::optional<std::vector<PageBox>> quad_rects{};
  std::optional<InkStrokes> ink_strokes{};
  std::optional<std::uint32_t> flags{};
  std::optional<std::size_t> dest_page{};
  std::optional<int> rotation{};
  std::optional<FontSpec> font{};            // Omit to reuse the current FreeText font.
  std::optional<Destination> destination{};  // Takes priority over dest_page (whole page).
  std::optional<AnnotationPath> vertices{};
  std::optional<LineEndings> line_endings{};
  std::optional<double> cloudy_intensity{};
  std::optional<AnnotationPath> callout{};
  std::optional<PageBox> text_box{};
  std::optional<std::string> stamp_name{};
  std::optional<MeasureScale> measure{};
  std::optional<std::vector<std::byte>> stamp_image{};
  bool clear_interior = false;
};

[[nodiscard]] Result<std::vector<AnnotationInfo>> list_annotations(const Document& doc,
                                                                   std::size_t page_index);
[[nodiscard]] Result<cos::CosRef> add_annotation(Document& doc, std::size_t page_index,
                                                 const NewAnnotation& annotation);
[[nodiscard]] Result<void> update_annotation(Document& doc, std::size_t page_index,
                                             std::size_t annot_index, const AnnotationPatch& patch);
/// Detach matching annotations from this page. Unreferenced objects are collected
/// on a full write with garbage collection enabled.
[[nodiscard]] Result<std::size_t> remove_annotations(
    Document& doc, std::size_t page_index, const std::function<bool(const AnnotationInfo&)>& pred);

}  // namespace vellum::doc
