#pragma once

/**
 * @file vellum/render/display_list.hpp
 * @ingroup vellum_render
 * @brief Device-independent PDF page paint command IR (DisplayList) and builder.
 */

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "vellum/content/font.hpp"
#include "vellum/content/interpreter.hpp"
#include "vellum/content/truetype.hpp"
#include "vellum/content/vector_font.hpp"
#include "vellum/render/color.hpp"
#include "vellum/render/png_encoder.hpp"

namespace vellum::render {

using content::Matrix3x2;
using content::Point;
using content::Rect;

struct PathSegment {
  enum class Kind { MoveTo, LineTo, CubicTo, Close };
  Kind kind = Kind::MoveTo;
  Point p1{}, p2{}, p3{};  // Move/line destination in p1. Cubics end at p3.
};

struct Path {
  std::vector<PathSegment> segments;
  [[nodiscard]] Rect bounds() const;
};

enum class FillRule { NonZero, EvenOdd };
enum class LineCap { Butt, Round, Square };
enum class LineJoin { Miter, Round, Bevel };
enum class BlendMode {
  Normal,
  Multiply,
  Screen,
  Overlay,
  Darken,
  Lighten,
  ColorDodge,
  ColorBurn,
  HardLight,
  SoftLight,
  Difference,
  Exclusion,
  Hue,
  Saturation,
  Color,
  Luminosity
};

struct StrokeStyle {
  double line_width = 1;
  LineCap cap = LineCap::Butt;
  LineJoin join = LineJoin::Miter;
  double miter_limit = 10;
  std::vector<double> dash_array;
  double dash_phase = 0;
  // The residual linear transform of an anisotropic pen. Measurements
  // above include the uniform scale. Path coordinates remain in page space.
  Matrix3x2 pen_transform{};
};

struct GradientStop {
  double offset = 0;
  RgbaColor color;
};

struct AxialShading {
  Point p0{}, p1{};
  bool extend0 = false, extend1 = false;
  std::vector<GradientStop> stops;
};

struct RadialShading {
  Point c0{};
  double r0 = 0;
  Point c1{};
  double r1 = 0;
  bool extend0 = false, extend1 = false;
  std::vector<GradientStop> stops;
};

// Function inputs or source color components are interpolated before conversion
// to sRGB. A function array maps each channel separately.
struct ShadingColor {
  PdfColorSpace space;
  std::vector<PdfFunction> functions;
  std::optional<RgbaColor> background, stencil;
  float alpha = 1;
};

struct FunctionShading {
  ShadingColor color;
  Rect domain{0, 0, 1, 1};
  Matrix3x2 matrix{};  // Domain to shading space.
};

namespace detail {
struct PatchData;
}

struct MeshGeometry {
  using Triangle = std::array<std::uint32_t, 3>;
  std::vector<Point> vertices;
  std::vector<double> samples;  // Interleaved, one tuple per vertex.
  std::vector<Triangle> triangles;
  // Keep the original control nets to refine the mesh at higher resolutions.
  std::shared_ptr<const detail::PatchData> patches;
};

struct MeshShading {
  ShadingColor color;
  std::shared_ptr<const MeshGeometry> geometry;
};

using ShadingDesc = std::variant<AxialShading, RadialShading, FunctionShading, MeshShading>;

struct PositionedGlyph {
  std::string utf8;
  std::uint32_t gid = 0;
  Point origin{};
  double advance = 0;
  Rect bbox{};
};

struct DrawGlyphRun;

struct PushClip {
  Path path;
  FillRule rule = FillRule::NonZero;
  bool use_text = false;  // At ET, clip to the union of runs shown with Tr 4–7.
  // Pattern masks retain the pen or glyph geometry until the device scale
  // is known. A single-run mask is independent of the pending ET text clip.
  std::shared_ptr<const StrokeStyle> stroke{};
  std::shared_ptr<const DrawGlyphRun> glyphs{};
};
struct PopClip {};

struct PushGroup {
  float alpha = 1;
  BlendMode blend_mode = BlendMode::Normal;
  Rect bbox{};
  bool isolated = false;
  bool knockout = false;
};
struct PopGroup {};

struct DisplayList;
enum class SoftMaskKind { Alpha, Luminosity };

// The Form's geometry is frozen in visual page coordinates at gs. Restoring
// a saved graphics state reuses the immutable commands and transfer function.
struct PushSoftMask {
  std::shared_ptr<const DisplayList> mask_list;
  SoftMaskKind kind = SoftMaskKind::Alpha;
  RgbaColor backdrop{};
  std::optional<PdfFunction> transfer{};
  Rect bbox{};
};
struct PopSoftMask {};

struct FillPath {
  Path path;
  FillRule rule = FillRule::NonZero;
  RgbaColor color;
};

struct StrokePath {
  Path path;
  StrokeStyle style;
  RgbaColor color;
};

struct DrawShading {
  ShadingDesc shading;
  Matrix3x2 transform{};  // Shading space to visual page space.
};

struct DrawImage {
  Pixmap image;
  Matrix3x2 transform{};  // Top-left unit square to visual page space.
  float alpha = 1;
  bool interpolate = true;  // False preserves hard edges of enlarged bi-level images.
};

struct DrawGlyphRun {
  std::vector<PositionedGlyph> glyphs;
  std::string font_family;
  double font_size = 0;
  bool is_bold = false;
  bool is_italic = false;
  int render_mode = 0;
  RgbaColor fill, stroke;
  StrokeStyle stroke_style;
  // Linear part maps font-size-scaled, Y-up glyph coordinates to page
  // displacements. Each glyph's origin already includes the translation.
  Matrix3x2 text_matrix{};
  std::shared_ptr<const content::TrueTypeFont> truetype;
  std::shared_ptr<const content::VectorFont> vector_font;
  // Optional design-space shear for a regular face standing in for an
  // oblique font. It never affects PDF positions, advances or text axes.
  Matrix3x2 font_matrix{};
  // A substitute is visual only. Preserve the original text on SVG paths,
  // including last-resort lettering when no installed face covers the run.
  bool substituted = false;
};

using PaintCommand = std::variant<PushClip, PopClip, PushGroup, PopGroup, FillPath, StrokePath,
                                  DrawShading, DrawImage, DrawGlyphRun, PushSoftMask, PopSoftMask>;

/// Self-contained snapshot in PageText coordinates, with (0,0) at the top
/// left of the rotated crop box. Commands are in PDF painting order.
struct DisplayList {
  double width = 0;
  double height = 0;
  std::vector<PaintCommand> commands;
  // Annotation appearances follow the page artwork. An absent range keeps
  // ordinary page text and manually assembled lists on the native SVG path.
  std::size_t first_annotation = std::numeric_limits<std::size_t>::max();
};

namespace detail {
class ResourceStore;
}

struct DisplayListOptions {
  std::size_t max_content_ops = content::InterpretOptions{}.max_content_ops;
  std::size_t max_form_depth = content::InterpretOptions{}.max_form_depth;
  bool use_system_font_fallbacks = true;
  std::map<cos::CosRef, bool> layer_overrides{};  // Replaces individual /D states for this view.
};

/// For one thread and one unchanged document. Clear before mutating, replacing
/// or destroying the document. Display lists remain usable after clear().
class ResourceCache {
public:
  struct Stats {
    std::size_t image_hits = 0, form_hits = 0, color_hits = 0;
    std::size_t decoded_bytes = 0, icc_hits = 0;
  };

  /// The byte budget covers decoded images, Forms and ICC profiles. FontCache has
  /// its own limit, so large bitmaps cannot displace frequently used fonts.
  static constexpr std::size_t default_budget = 64U * 1024 * 1024;
  explicit ResourceCache(std::size_t decoded_budget = default_budget);
  explicit ResourceCache(const doc::Document& doc, std::size_t decoded_budget = default_budget);
  ~ResourceCache();
  void clear();
  [[nodiscard]] Stats stats() const;
  [[nodiscard]] content::FontCache& font_cache(const doc::Document& doc);

private:
  friend Result<DisplayList> build_display_list(const doc::Document&, std::size_t,
                                                DisplayListOptions, ResourceCache*);
  detail::ResourceStore& bind(const doc::Document& doc);
  std::size_t budget_;
  std::unique_ptr<detail::ResourceStore> store_;
};

[[nodiscard]] Result<DisplayList> build_display_list(const doc::Document& doc,
                                                     std::size_t page_index,
                                                     DisplayListOptions opts = {},
                                                     ResourceCache* cache = nullptr);

// Preserve callers sharing a typed interpreter budget with text extraction.
[[nodiscard]] inline Result<DisplayList> build_display_list(
    const doc::Document& doc, std::size_t page_index,
    std::same_as<content::InterpretOptions> auto opts, ResourceCache* cache = nullptr) {
  return build_display_list(doc, page_index, {opts.max_content_ops, opts.max_form_depth}, cache);
}

}  // namespace vellum::render
