#pragma once

#include "vellum/doc/annotations.hpp"

namespace vellum::doc::detail {

using Quad = std::array<std::array<double, 2>, 4>;

// Preserve the actual vertices for painting and resizing skewed markup.
[[nodiscard]] Result<void> read_visual(const Document& doc, const cos::CosDict& dict,
                                       AnnotationInfo& info, std::size_t& remaining_points,
                                       std::vector<Quad>* quads = nullptr);
[[nodiscard]] Quad markup_quad(PageBox box, int rotation);
[[nodiscard]] Result<void> read_shape(const Document& doc, const cos::CosDict& dict,
                                      AnnotationInfo& info, std::size_t& remaining);
[[nodiscard]] Result<PageBox> put_shape(const Document& doc, cos::CosDict& dict,
                                        const NewAnnotation& annotation);
[[nodiscard]] double cloud_diameter(double intensity);
[[nodiscard]] double ending_size(double width);
[[nodiscard]] std::array<double, 3> stamp_color(std::string_view name);

struct DimensionCaption {
  PageBox box;
  std::string text;
  EmbeddedFont font;
  static constexpr double size = 10;
};
[[nodiscard]] Result<DimensionCaption> dimension_caption(std::span<const AnnotationPoint> points,
                                                         const MeasureScale& scale, int rotation);
[[nodiscard]] std::array<double, 3> default_annotation_color(std::string_view subtype);
[[nodiscard]] std::string rgb_operands(std::array<double, 3> color);

/// Resolve the current normal appearance, preserving its original stream reference.
[[nodiscard]] Result<cos::CosObject> normal_appearance(const Document& doc,
                                                       const cos::CosDict& annotation);
[[nodiscard]] bool annotation_limit_exceeded(const Error& error);
[[nodiscard]] bool recover_annotation(const Document& doc, const Error& error);

/// Build a self-contained normal appearance in local coordinates without
/// modifying the document. Returns null for types with no synthesized visual.
[[nodiscard]] Result<cos::CosObject> annotation_appearance(const Document& doc,
                                                           const cos::CosDict& annotation,
                                                           std::size_t* remaining_points = nullptr,
                                                           std::span<const EmbeddedFont> fonts = {},
                                                           cos::CosObject stamp_image = {});

// Bulk edits already have validated page refs and do not need destinations.
// Avoid walking the page tree a second time for each annotation array.
[[nodiscard]] Result<std::vector<AnnotationInfo>> page_annotations(const Document& doc,
                                                                   cos::CosRef page);
[[nodiscard]] Result<std::size_t> remove_page_annotations(
    Document& doc, cos::CosRef page, const std::function<bool(const AnnotationInfo&)>& pred);

}  // namespace vellum::doc::detail
