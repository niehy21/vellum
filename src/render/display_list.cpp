#include "vellum/render/display_list.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>

#include "../content/text_position.hpp"
#include "../doc/annotations_internal.hpp"
#include "../doc/layers_internal.hpp"
#include "font_fallback.hpp"
#include "glyph_contour.hpp"
#include "image.hpp"
#include "raster_geometry.hpp"
#include "resource_cache.hpp"
#include "shading.hpp"
#include "vellum/doc/pages.hpp"

namespace vellum::render {
namespace {

using content::ContentOp;
using content::GraphicsState;
using content::InterpreterState;
using cos::CosDict;
using cos::CosObject;
using doc::Document;
using Kind = PathSegment::Kind;

Error invalid(std::string message) {
  return {ErrorCode::SyntaxError, 0, std::move(message)};
}

bool finite(Point p) {
  return std::isfinite(p.x) && std::isfinite(p.y);
}

bool finite(const Matrix3x2& m) {
  return finite(Point{m.a, m.b}) && finite(Point{m.c, m.d}) && finite(Point{m.e, m.f});
}

// A cubic can turn twice in either dimension. Only its endpoints and the
// interior roots of the derivative can attain the true coordinate bounds.
void extrema(double p0, double p1, double p2, double p3, double& lo, double& hi) {
  const double a = -p0 + 3 * (p1 - p2) + p3;
  const double b = p0 - 2 * p1 + p2;
  const double c = p1 - p0;
  const auto sample = [&](double t) {
    if (t > 0 && t < 1) {
      const auto x = p0 + t * (3 * c + t * (3 * b + t * a));
      lo = std::min(lo, x);
      hi = std::max(hi, x);
    }
  };
  if (a == 0) {
    if (b != 0) {
      sample(-c / (2 * b));
    }
  } else if (const double disc = b * b - a * c; disc > 0) {
    const double q = -b - std::copysign(std::sqrt(disc), b);
    sample(q / a);
    sample(c / q);
  }
}

Path rectangle(const Matrix3x2& m, Rect r) {
  return {{{Kind::MoveTo, m.transform_point(r.x0, r.y0)},
           {Kind::LineTo, m.transform_point(r.x1, r.y0)},
           {Kind::LineTo, m.transform_point(r.x1, r.y1)},
           {Kind::LineTo, m.transform_point(r.x0, r.y1)},
           {Kind::Close}}};
}

BlendMode blend_mode(std::string_view name) {
  constexpr std::string_view names[] = {"Normal",    "Multiply",   "Screen",     "Overlay",
                                        "Darken",    "Lighten",    "ColorDodge", "ColorBurn",
                                        "HardLight", "SoftLight",  "Difference", "Exclusion",
                                        "Hue",       "Saturation", "Color",      "Luminosity"};
  const auto* it = std::ranges::find(names, name);
  return it == std::end(names) ? BlendMode::Normal : static_cast<BlendMode>(it - names);
}

Result<StrokeStyle> stroke_style(const GraphicsState& g, const Matrix3x2& m) {
  const double scale = std::sqrt(std::abs(m.determinant()));
  StrokeStyle style{g.line_width * scale,
                    static_cast<LineCap>(g.line_cap),
                    static_cast<LineJoin>(g.line_join),
                    g.miter_limit,
                    g.dash_array,
                    g.dash_phase * scale};
  if (!std::isfinite(style.line_width) || !std::isfinite(style.dash_phase)) {
    return invalid("Non-finite stroke geometry");
  }
  for (auto& n : style.dash_array) {
    n *= scale;
    if (!std::isfinite(n)) {
      return invalid("Non-finite dash length");
    }
  }
  // A circle is invariant under rotation and reflection. For a skewed
  // or stretched pen, preserve the rest of the linear map for stroking.
  if (scale > 0 && (std::hypot(m.a, m.b) != scale || m.a * m.c + m.b * m.d != 0)) {
    style.pen_transform = {m.a / scale, m.b / scale, m.c / scale, m.d / scale, 0, 0};
    if (!style.pen_transform.invert()) {
      return invalid("Non-invertible stroke geometry");
    }
  }
  return style;
}

Result<CosObject> lookup(const Document& doc, const CosDict& dict, std::string_view key) {
  const auto* entry = dict.get(key);
  return entry ? doc.dereference(*entry) : CosObject{};
}

template <typename T, std::size_t N>
Result<std::array<T, N>> fixed_array(const Document& doc, const CosDict& dict, std::string_view key,
                                     std::optional<std::array<T, N>> fallback = {}) {
  auto entry = lookup(doc, dict, key);
  if (!entry) {
    return entry.error();
  }
  if (entry.value().is_null() && fallback) {
    return *fallback;
  }
  const auto* array = entry.value().as_array();
  if (!array || array->elements.size() != N) {
    return invalid("Invalid /" + std::string(key));
  }
  std::array<T, N> result{};
  for (std::size_t i = 0; i < N; ++i) {
    auto direct = doc.dereference(array->elements[i]);
    if (!direct) {
      return direct.error();
    }
    if constexpr (std::is_same_v<T, bool>) {
      auto flag = direct.value().as_bool();
      if (!flag) {
        return invalid("Expected boolean in shading /Extend");
      }
      result[i] = *flag;
    } else {
      auto n = direct.value().as_number();
      if (!n || !std::isfinite(*n)) {
        return invalid("Expected finite number in /" + std::string(key));
      }
      result[i] = *n;
    }
  }
  return result;
}

Result<ShadingDesc> gradient_geometry(const Document& doc, const CosDict& dict, int kind) {
  auto extend = fixed_array<bool, 2>(doc, dict, "Extend", std::array{false, false});
  if (!extend) {
    return extend.error();
  }
  const auto [e0, e1] = extend.value();
  if (kind == 2) {
    auto coords = fixed_array<double, 4>(doc, dict, "Coords");
    if (!coords) {
      return coords.error();
    }
    const auto [x0, y0, x1, y1] = coords.value();
    return ShadingDesc{AxialShading{{x0, y0}, {x1, y1}, e0, e1, {}}};
  }
  auto coords = fixed_array<double, 6>(doc, dict, "Coords");
  if (!coords) {
    return coords.error();
  }
  const auto [x0, y0, r0, x1, y1, r1] = coords.value();
  if (r0 < 0 || r1 < 0) {
    return invalid("Negative shading radius");
  }
  return ShadingDesc{RadialShading{{x0, y0}, r0, {x1, y1}, r1, e0, e1, {}}};
}

Result<ShadingDesc> shading(detail::ResourceStore& cache, const CosObject& object,
                            const CosDict* resources, double alpha,
                            std::optional<RgbaColor> stencil, Matrix3x2 transform, bool pattern,
                            std::size_t triangles, std::size_t& bytes) {
  const auto& doc = cache.doc;
  const auto* stream = object.as_stream();
  const auto& dict = stream ? stream->dict : *object.as_dict();
  auto type = lookup(doc, dict, "ShadingType");
  if (!type) {
    return type.error();
  }
  const auto kind = type.value().as_int().value_or(0);
  if (kind < 1 || kind > 7 || (kind >= 4 && !stream) || !finite(transform)) {
    return invalid("Invalid shading type, stream or transformation");
  }
  auto fn = lookup(doc, dict, "Function");
  if (!fn) {
    return fn.error();
  }
  const auto* cs = dict.get("ColorSpace");
  if (!cs || (kind <= 3 && fn.value().is_null())) {
    return invalid("Missing shading /ColorSpace or /Function");
  }
  auto space = cache.color(*cs, resources);
  if (!space) {
    return space.error();
  }
  if (space.value().is_pattern() || (space.value().is_indexed() && !fn.value().is_null())) {
    return invalid("Invalid color space for shading");
  }
  if (kind == 1 || kind >= 4) {
    if (auto status = cache.charge_color(space.value(), bytes); !status) {
      return status.error();
    }
  }
  // A single vector-valued function or one scalar function per channel.
  const auto* array = fn.value().as_array();
  const auto channels = space.value().components();
  if (array && array->elements.size() != channels) {
    return invalid("Shading function count does not match color space");
  }
  ShadingColor color{std::move(space).value(), {}, {}, stencil, static_cast<float>(alpha)};
  const auto function_count = array ? channels : fn.value().is_null() ? 0U : 1U;
  for (std::size_t i = 0; i < function_count; ++i) {
    auto f = PdfFunction::parse(doc, array ? array->elements[i] : fn.value(), bytes);
    if (!f) {
      return f.error();
    }
    if (f.value().inputs() != (kind == 1 ? 2U : 1U) ||
        f.value().outputs() != (array ? 1 : channels)) {
      return invalid("Invalid shading function dimensions");
    }
    color.functions.push_back(std::move(f).value());
  }
  // ISO 32000-1 Table 78: Background is ignored by the sh operator.
  if (pattern && dict.contains("Background")) {
    auto components = detail::shading_array(doc, dict, "Background", channels);
    if (!components) {
      return components.error();
    }
    auto background = color.space.convert(components.value());
    if (!background) {
      return background.error();
    }
    color.background = stencil.value_or(background.value());
    color.background->a *= color.alpha;
  }
  if (kind >= 4) {
    auto mesh = detail::read_mesh(doc, *stream, static_cast<int>(kind), std::move(color), transform,
                                  triangles, bytes);
    if (!mesh) {
      return mesh.error();
    }
    return ShadingDesc{std::move(mesh).value()};
  }
  if (kind == 1) {
    auto domain = fixed_array<double, 4>(doc, dict, "Domain", std::array{0., 1., 0., 1.});
    auto matrix = fixed_array<double, 6>(doc, dict, "Matrix", std::array{1., 0., 0., 1., 0., 0.});
    if (!domain || !matrix) {
      return !domain ? domain.error() : matrix.error();
    }
    const auto [x0, x1, y0, y1] = domain.value();
    const auto [a, b, c, d, e, f] = matrix.value();
    if (!(x0 < x1 && y0 < y1 && std::isfinite(x1 - x0) && std::isfinite(y1 - y0))) {
      return invalid("Invalid function shading /Domain");
    }
    return ShadingDesc{FunctionShading{std::move(color), {x0, y0, x1, y1}, {a, b, c, d, e, f}}};
  }
  auto geometry = gradient_geometry(doc, dict, static_cast<int>(kind));
  auto domain = fixed_array<double, 2>(doc, dict, "Domain", std::array{0., 1.});
  if (!geometry || !domain) {
    return !geometry ? geometry.error() : domain.error();
  }
  // Sample the endpoints and 255 interior points in the shading's domain.
  // Preserve nonlinear ramps and compact linear ramps to two SVG stops.
  const auto count = std::min<std::size_t>(257, doc.limits().max_container_elements);
  if (count < 2) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Too few gradient stops allowed"};
  }
  auto& stops = kind == 2 ? std::get<AxialShading>(geometry.value()).stops
                          : std::get<RadialShading>(geometry.value()).stops;
  stops.reserve(count);
  for (std::size_t i = 0; i < count; ++i) {
    const double t = static_cast<double>(i) / static_cast<double>(count - 1);
    const double x = std::lerp(domain.value()[0], domain.value()[1], t);
    auto sample = detail::shading_color(color, std::array{x});
    if (!sample) {
      return sample.error();
    }
    stops.push_back({t, sample.value()});
  }
  const auto first = stops.front(), last = stops.back();
  if (std::ranges::all_of(stops, [&](const auto& stop) {
        for (auto c : {&RgbaColor::r, &RgbaColor::g, &RgbaColor::b, &RgbaColor::a}) {
          const auto expected = std::lerp(first.color.*c, last.color.*c, stop.offset);
          if (std::abs(stop.color.*c - expected) > 1e-6) {
            return false;
          }
        }
        return true;
      })) {
    stops = std::vector<GradientStop>{first, last};
  }
  return geometry;
}

// The interpreter owns graphics state. Bind color spaces at selection time
// so a Form's /Resources cannot change its inherited colors.
struct Ink {
  PdfColorSpace space;
  RgbaColor color;
  CosObject pattern;

  RgbaColor with_alpha(double alpha) const {
    auto value = color;
    value.a *= static_cast<float>(alpha);
    return value;
  }
};

struct MaskBinding {
  CosObject source;
  Matrix3x2 ctm;
  PushSoftMask command;
};

struct PaintState {
  Ink fill, stroke;
  std::size_t clips = 0;
  std::shared_ptr<const MaskBinding> mask;
};

// The current path is independent of q/Q, but local to a Form invocation.
struct Scope {
  Matrix3x2 initial_visual;
  PaintState paint;
  std::vector<PaintState> saved;
  Path path;
  Point current{}, start{};
  std::optional<FillRule> pending;
  bool text_clip = false;
};

struct Cell {
  DisplayList list;
  std::size_t bytes = 0;
  std::size_t tiles = 0;
  std::size_t triangles = 0;
};

// One compiled cell for each stream, initial transform and stencil color.
// All compilers descend from one page, sharing work and memory limits.
using CellKey = std::pair<std::shared_ptr<cos::CosStream>, std::array<double, 10>>;
struct Budget {
  content::InterpretOptions options;
  doc::detail::OptionalContent layers;
  bool use_system_font_fallbacks;
  std::size_t bytes, tiles, ops, content_bytes;
  std::vector<const cos::CosStream*> active{};
  std::map<CellKey, Cell> cells{};
  std::size_t triangles = 0;
};

Rect intersect(Rect a, Rect b) {
  return {std::max(a.x0, b.x0), std::max(a.y0, b.y0), std::min(a.x1, b.x1), std::min(a.y1, b.y1)};
}

Rect stroke_bounds(Rect box, const StrokeStyle& style) {
  const auto pad = detail::stroke_padding(style, 1);
  return {box.x0 - pad, box.y0 - pad, box.x1 + pad, box.y1 + pad};
}

// Cell commands are already in visual space, including their stroke pens,
// glyph matrices and image orientation. Only the lattice offset changes.
void translate(DrawGlyphRun& run, Point delta) {
  const auto m = Matrix3x2::translate(delta.x, delta.y);
  for (auto& glyph : run.glyphs) {
    glyph.origin = m.transform_point(glyph.origin);
    glyph.bbox = m.transform_rect(glyph.bbox);
  }
}

// A Q can restore a shared mask many times. Translate it only once per
// placement, so the expanded cell respects the compiler's byte accounting.
using TileMasks = std::map<const DisplayList*, std::shared_ptr<const DisplayList>>;

void translate(PaintCommand& command, Point delta, TileMasks& masks) {
  const auto m = Matrix3x2::translate(delta.x, delta.y);
  std::visit(
      [&](auto& item) {
        using T = std::decay_t<decltype(item)>;
        if constexpr (std::is_same_v<T, PushClip> || std::is_same_v<T, FillPath> ||
                      std::is_same_v<T, StrokePath>) {
          for (auto& segment : item.path.segments) {
            segment.p1 = m.transform_point(segment.p1);
            if (segment.kind == Kind::CubicTo) {
              segment.p2 = m.transform_point(segment.p2);
              segment.p3 = m.transform_point(segment.p3);
            }
          }
          if constexpr (std::is_same_v<T, PushClip>) {
            if (item.glyphs) {
              auto run = std::make_shared<DrawGlyphRun>(*item.glyphs);
              translate(*run, delta);
              item.glyphs = std::move(run);
            }
          }
        } else if constexpr (std::is_same_v<T, PushGroup>) {
          item.bbox = m.transform_rect(item.bbox);
        } else if constexpr (std::is_same_v<T, PushSoftMask>) {
          item.bbox = m.transform_rect(item.bbox);
          auto& translated = masks[item.mask_list.get()];
          if (!translated) {
            auto list = std::make_shared<DisplayList>(*item.mask_list);
            for (auto& nested : list->commands) {
              translate(nested, delta, masks);
            }
            translated = std::move(list);
          }
          item.mask_list = translated;
        } else if constexpr (std::is_same_v<T, DrawImage> || std::is_same_v<T, DrawShading>) {
          item.transform = Matrix3x2::multiply(item.transform, m);
        } else if constexpr (std::is_same_v<T, DrawGlyphRun>) {
          translate(item, delta);
        }
      },
      command);
}

struct TileRange {
  double first;
  std::size_t count;
};

Result<TileRange> tile_range(double lo, double hi, double b0, double b1, double step,
                             std::size_t limit) {
  // b0 + i*step < hi && b1 + i*step > lo. Negative steps generate the
  // identical lattice. Iterate bounded integer counts, including for huge
  // translations where adding one to a double would make no progress.
  const double first = std::floor((lo - b1) / step) + 1;
  const double end = std::ceil((hi - b0) / step);
  const auto count = end - first;
  if (!std::isfinite(count) || std::abs(first) >= 0x1p53 || std::abs(end) >= 0x1p53 ||
      count > static_cast<double>(limit)) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Pattern tile limit exceeded"};
  }
  return TileRange{first, static_cast<std::size_t>(std::max(0., count))};
}

class Compiler final : public content::IContentSink {
public:
  Compiler(detail::ResourceStore& cache, DisplayList& list, Matrix3x2 visual, Rect bounds,
           Budget& budget, std::optional<RgbaColor> stencil = {})
      : doc_(cache.doc),
        list_(list),
        visual_(visual),
        cache_(cache),
        bounds_(bounds),
        budget_(budget),
        stencil_(stencil) {
    scopes_.back().initial_visual = visual;
    if (stencil) {
      auto& paint = scopes_.back().paint;
      paint.fill.color = paint.stroke.color = *stencil;
    }
  }

  Result<void> finish() {
    if (!error_) {
      restore_clips(0);
      set_mask({});
    }
    return error_ ? Result<void>{*error_} : Result<void>{};
  }

  Result<void> annotations(const CosDict& page, const CosDict& resources);

private:
  Result<bool> optional_content_visible(const CosObject& membership) override {
    return budget_.layers.visible(membership);
  }

  Result<void> annotation(const CosObject& entry, const CosDict& resources,
                          std::size_t& remaining_points);

  Matrix3x2 matrix(const InterpreterState& state) const {
    return Matrix3x2::multiply(state.graphics.ctm, visual_);
  }

  bool spend(std::size_t bytes) {
    if (error_) {
      return false;
    }
    if (bytes > budget_.bytes) {
      error_ = Error{ErrorCode::DecompressionLimitExceeded, 0, "Display list byte limit exceeded"};
      return false;
    }
    budget_.bytes -= bytes;
    spent_ += bytes;
    return true;
  }

  void emit(PaintCommand command) {
    if (!spend(sizeof(PaintCommand))) {
      return;
    }
    if (list_.commands.size() >= doc_.limits().max_container_elements) {
      error_ = Error{ErrorCode::ContainerLimitExceeded, 0, "Too many paint commands"};
      return;
    }
    list_.commands.push_back(std::move(command));
  }

  void draw(PaintCommand command, const GraphicsState& g) {
    const auto blend = blend_mode(g.blend_mode);
    if (blend != BlendMode::Normal) {
      emit(PushGroup{1, blend, bounds_});
    }
    emit(std::move(command));
    if (blend != BlendMode::Normal) {
      emit(PopGroup{});
    }
  }

  // Masks can change inside a clip and survive its removal. Keep the
  // binding separate from the geometric clip stack on each group layer.
  void set_mask(std::shared_ptr<const MaskBinding> next) {
    auto& current = scopes_.back().paint.mask;
    if (current == next) {
      return;
    }
    if (current) {
      emit(PopSoftMask{});
    }
    current = std::move(next);
    if (current) {
      emit(current->command);
    }
  }

  Result<void> select_mask(const GraphicsState& graphics, const CosDict& resources,
                           Matrix3x2 visual);

  void restore_clips(std::size_t n) {
    auto& clips = scopes_.back().paint.clips;
    while (clips > n) {
      emit(PopClip{});
      --clips;
    }
  }

  void push_clip(PushClip clip) {
    ++scopes_.back().paint.clips;
    emit(std::move(clip));
  }

  void on_operator(const ContentOp&, const InterpreterState&) override;
  void on_path_op(const ContentOp&, const InterpreterState&) override;
  void on_begin_form_xobject(std::string_view, cos::CosRef, const cos::CosStream&,
                             const InterpreterState&) override;
  void on_end_form_xobject(std::string_view, cos::CosRef, const cos::CosStream&,
                           const InterpreterState&) override;
  void on_shading(std::string_view, const CosObject&, const InterpreterState&) override;
  void draw_shading(const CosObject&, const CosDict*, const GraphicsState&, Matrix3x2, double,
                    bool pattern = false);
  void pattern(const Ink&, PushClip, Rect, const InterpreterState&, bool stroke);
  Result<void> paint_pattern(const Ink&, Rect, const InterpreterState&, bool stroke);
  Result<void> tile(const Ink&, Matrix3x2, Rect, const GraphicsState&, double);
  Result<void> compile_cell(Cell&, const cos::CosStream&, Matrix3x2, Rect,
                            std::optional<RgbaColor>);
  Result<Point> show_text(const ContentOp&, const InterpreterState&) override;
  void paint_text(DrawGlyphRun&&, const InterpreterState&, std::size_t bytes);

  Result<FormBytes> decode_form(const Document&, cos::CosRef ref,
                                const cos::CosStream& stream) override {
    if (error_) {
      return *error_;
    }
    auto data = cache_.form(ref, stream);
    if (!data) {
      return data.error();
    }
    // Every appearance runs in a fresh interpreter. Charge even cache hits
    // against one page-wide budget, including nested Forms.
    if (data.value()->size() > budget_.content_bytes) {
      return Error{ErrorCode::DecompressionLimitExceeded, 0, "Form byte limit exceeded"};
    }
    budget_.content_bytes -= data.value()->size();
    return data;
  }

  template <typename Decode>
  void image(const InterpreterState& state, Decode decode) {
    if (error_) {
      return;
    }
    // PDF places the top row at y = 1 in the image's unit square.
    const auto m = Matrix3x2::multiply({1, 0, 0, -1, 0, 1}, matrix(state));
    if (!finite(m)) {
      error_ = invalid("Non-finite image transformation");
      return;
    }
    auto command = decode(scopes_.back().paint.fill.color);
    if (!command) {
      error_ = command.error();
      return;
    }
    if (spend(command.value().image.rgba.size())) {
      if (stencil_) {
        auto& rgba = command.value().image.rgba;
        const auto color = stencil_->to_u8();
        for (std::size_t i = 0; i < rgba.size(); i += 4) {
          std::copy_n(color.begin(), 3, rgba.begin() + static_cast<std::ptrdiff_t>(i));
        }
      }
      command.value().transform = m;
      command.value().alpha = static_cast<float>(state.graphics.fill_alpha);
      draw(std::move(command).value(), state.graphics);
    }
  }
  void on_inline_image(const content::InlineImageData& data,
                       const InterpreterState& state) override {
    image(state, [&](RgbaColor fill) { return decode_image(cache_, data, state.resources, fill); });
  }
  void on_xobject_image(std::string_view, cos::CosRef ref, const cos::CosStream& stream,
                        const InterpreterState& state) override {
    image(state, [&](RgbaColor fill) { return cache_.image(ref, stream, state.resources, fill); });
  }

  const Document& doc_;
  DisplayList& list_;
  Matrix3x2 visual_;
  detail::ResourceStore& cache_;
  Rect bounds_;
  Budget& budget_;
  std::optional<RgbaColor> stencil_;
  std::size_t spent_ = 0, tiles_ = 0, depth_ = 0;
  std::vector<Scope> scopes_{1};
  std::optional<Rect> root_form_bounds_;
  std::optional<Error> error_;
};

Result<RgbaColor> mask_backdrop(detail::ResourceStore& cache, const CosDict& mask,
                                const CosDict& form, const CosDict& resources) {
  const auto& doc = cache.doc;
  auto bc = lookup(doc, mask, "BC");
  if (!bc) {
    return bc.error();
  }
  if (bc.value().is_null()) {
    return RgbaColor{};  // Initial black.
  }
  const auto* values = bc.value().as_array();
  if (!values || values->elements.empty() || values->elements.size() > 32) {
    return invalid("Invalid soft mask /BC");
  }
  auto group = lookup(doc, form, "Group");
  auto local = lookup(doc, form, "Resources");
  if (!group || !local) {
    return !group ? group.error() : local.error();
  }
  const auto* dict = group.value().as_dict();
  const auto* cs = dict ? dict->get("CS") : nullptr;
  const auto n = values->elements.size();
  auto space = cache.color(cs ? *cs
                              : CosObject::make_name(n == 1   ? "DeviceGray"
                                                     : n == 4 ? "DeviceCMYK"
                                                              : "DeviceRGB"),
                           local.value().is_dict() ? local.value().as_dict() : &resources);
  if (!space) {
    return space.error();
  }
  if (space.value().is_pattern() || n != space.value().components()) {
    return invalid("Soft mask /BC does not match group color space");
  }
  std::vector<double> components;
  for (const auto& value : values->elements) {
    auto direct = doc.dereference(value);
    if (!direct) {
      return direct.error();
    }
    auto number = direct.value().as_number();
    if (!number || !std::isfinite(*number)) {
      return invalid("Invalid soft mask backdrop component");
    }
    components.push_back(*number);
  }
  return space.value().convert(components);
}

Result<void> Compiler::select_mask(const GraphicsState& graphics, const CosDict& resources,
                                   Matrix3x2 visual) {
  const auto* mask = graphics.soft_mask.as_dict();
  if (!mask) {
    set_mask({});
    return {};
  }
  const auto& current = scopes_.back().paint.mask;
  if (current && current->source.as_dict() == mask && current->ctm == visual) {
    return {};  // A gs changing only alpha or blend mode preserves the mask.
  }
  const auto depth = depth_ + scopes_.size();
  if (depth > std::min({doc_.limits().max_nesting_depth, budget_.options.max_form_depth,
                        std::size_t{32}})) {
    return Error{ErrorCode::NestingDepthExceeded, 0, "Soft mask nesting limit exceeded"};
  }
  auto subtype = lookup(doc_, *mask, "S");
  auto group = lookup(doc_, *mask, "G");
  auto tr = lookup(doc_, *mask, "TR");
  if (!subtype || !group || !tr) {
    return !subtype ? subtype.error() : !group ? group.error() : tr.error();
  }
  const auto* name = subtype.value().as_name();
  const auto* stream = group.value().as_stream();
  if (!name || (name->value != "Alpha" && name->value != "Luminosity") || !stream) {
    return invalid("Expected soft mask /S /Alpha or /Luminosity and /G Form");
  }
  auto type = lookup(doc_, stream->dict, "Subtype");
  if (!type) {
    return type.error();
  }
  if (!type.value().is_null() &&
      (!type.value().is_name() || type.value().as_name()->value != "Form")) {
    return invalid("Soft mask /G must be a Form");
  }
  if (std::ranges::find(budget_.active, stream) != budget_.active.end()) {
    return Error{ErrorCode::CycleDetected, 0, "Recursive soft mask Form"};
  }
  PushSoftMask command;
  if (name->value == "Luminosity") {
    command.kind = SoftMaskKind::Luminosity;
    auto backdrop = mask_backdrop(cache_, *mask, stream->dict, resources);
    if (!backdrop) {
      return backdrop.error();
    }
    command.backdrop = backdrop.value();
  }
  if (!tr.value().is_null() &&
      !(tr.value().is_name() && tr.value().as_name()->value == "Identity")) {
    auto transfer = PdfFunction::parse(doc_, tr.value(), budget_.bytes);
    if (!transfer) {
      return transfer.error();
    }
    if (transfer.value().inputs() != 1 || transfer.value().outputs() != 1) {
      return invalid("Expected scalar soft mask /TR");
    }
    command.transfer = std::move(transfer).value();
  }
  auto list = std::make_shared<DisplayList>();
  list->width = list_.width;
  list->height = list_.height;
  Compiler child(cache_, *list, visual, bounds_, budget_);
  // The interpreter counts /G itself as a Form. Carry its ancestors across
  // the new interpreter boundary, including enclosing patterns and masks.
  child.depth_ = depth - 1;
  child.tiles_ = tiles_;
  auto options = budget_.options;
  options.max_content_ops = budget_.ops;
  options.max_form_depth =
      std::min(options.max_form_depth, doc_.limits().max_nesting_depth) - child.depth_;
  budget_.active.push_back(stream);
  auto status =
      content::ContentInterpreter::interpret_form(doc_, *mask->get("G"), resources, child, options);
  budget_.active.pop_back();
  if (!status) {
    return status;
  }
  if (auto done = child.finish(); !done) {
    return done;
  }
  if (!child.root_form_bounds_) {
    return invalid("Missing soft mask Form /BBox");
  }
  tiles_ = child.tiles_;
  spent_ += child.spent_;
  command.bbox = *child.root_form_bounds_;
  command.mask_list = std::move(list);
  set_mask(
      std::make_shared<MaskBinding>(MaskBinding{graphics.soft_mask, visual, std::move(command)}));
  return {};
}

Result<void> Compiler::annotation(const CosObject& entry, const CosDict& resources,
                                  std::size_t& remaining_points) {
  auto value = doc_.dereference(entry);
  if (!value) {
    return value.error();
  }
  const auto* dict = value.value().as_dict();
  if (!dict) {
    return {};
  }
  if (const auto* oc = dict->get("OC")) {
    auto visible = budget_.layers.visible(*oc);
    if (!visible) {
      return visible.error();
    }
    if (!visible.value()) {
      return {};
    }
  }
  auto flags = lookup(doc_, *dict, "F");
  if (!flags) {
    return flags.error();
  }
  if (flags.value().as_int().value_or(0) & (2 | 32)) {  // Hidden or NoView.
    return {};
  }
  auto corners = fixed_array<double, 4>(doc_, *dict, "Rect");
  if (!corners) {
    return corners.error();
  }
  const auto [x0, y0, x1, y1] = corners.value();
  const Rect rect{std::min(x0, x1), std::min(y0, y1), std::max(x0, x1), std::max(y0, y1)};
  const auto area = intersect(visual_.transform_rect(rect), bounds_);
  if (rect.empty() || area.empty()) {
    return {};
  }
  auto alpha = lookup(doc_, *dict, "CA");
  if (!alpha) {
    return alpha.error();
  }
  const auto paint = [&](const CosObject& form) -> Result<void> {
    // New state per annotation, independent of the last page path, clip,
    // CTM, text and colors. A failed attempt cannot leave unmatched clips.
    const auto start = list_.commands.size();
    Compiler child(cache_, list_, visual_, area, budget_);
    child.tiles_ = tiles_;
    auto options = budget_.options;
    options.max_content_ops = budget_.ops;
    auto status = content::ContentInterpreter::interpret_appearance(
        doc_, form, resources, rect, alpha.value().as_number().value_or(1), child, options);
    tiles_ = child.tiles_;
    if (auto done = child.finish();
        !done && (status || doc::detail::annotation_limit_exceeded(done.error()))) {
      status = std::move(done);
    }
    if (!status) {
      list_.commands.resize(start);
    }
    return status;
  };
  auto normal = doc::detail::normal_appearance(doc_, *dict);
  if (!normal || !normal.value().is_null()) {
    auto status = normal ? paint(normal.value()) : Result<void>{normal.error()};
    if (status || !doc::detail::recover_annotation(doc_, status.error())) {
      return status;
    }
  }
  // Reuse the writer's vector appearance, without allocating any PDF objects.
  auto fallback = doc::detail::annotation_appearance(doc_, *dict, &remaining_points);
  if (!fallback) {
    return fallback.error();
  }
  return fallback.value().is_null() ? Result<void>{} : paint(fallback.value());
}

Result<void> Compiler::annotations(const CosDict& page, const CosDict& resources) {
  auto entries = lookup(doc_, page, "Annots");
  if (!entries) {
    return entries.error();
  }
  const auto* annots = entries.value().as_array();
  if (!annots) {
    return {};
  }
  auto remaining_points = doc_.limits().max_container_elements;
  if (annots->elements.size() > remaining_points) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many page annotations"};
  }
  for (const auto& entry : annots->elements) {
    auto status = annotation(entry, resources, remaining_points);
    if (!status && !doc::detail::recover_annotation(doc_, status.error())) {
      return status;
    }
  }
  return {};
}

void Compiler::on_operator(const ContentOp& instruction, const InterpreterState& state) {
  if (!budget_.ops) {
    error_ = Error{ErrorCode::ContainerLimitExceeded, 0, "Content operation limit exceeded"};
    return;
  }
  --budget_.ops;
  if (error_) {
    return;
  }
  const std::string_view op = instruction.op;
  auto& scope = scopes_.back();
  auto& paint = scope.paint;
  if (op == "q") {
    scope.saved.push_back(paint);
  } else if (op == "Q" && !scope.saved.empty()) {
    restore_clips(scope.saved.back().clips);
    set_mask(scope.saved.back().mask);
    paint = std::move(scope.saved.back());
    scope.saved.pop_back();
  } else if (op == "gs") {
    const auto m = Matrix3x2::multiply(state.graphics.soft_mask_ctm, visual_);
    if (auto status = select_mask(state.graphics, *state.resources, m); !status) {
      error_ = status.error();
    }
  } else if (op == "ET" && scope.text_clip) {
    push_clip({{}, FillRule::NonZero, true});
    scope.text_clip = false;
  } else if (op == "cm" && !finite(matrix(state))) {
    error_ = invalid("Non-finite transformation matrix");
  } else if (op == "cs" || op == "CS" || op == "g" || op == "G" || op == "rg" || op == "RG" ||
             op == "k" || op == "K" || op == "sc" || op == "SC" || op == "scn" || op == "SCN") {
    if (stencil_) {
      return;
    }
    const bool fill = op.front() >= 'a';
    const auto& value = fill ? state.graphics.fill_color : state.graphics.stroke_color;
    auto& ink = fill ? paint.fill : paint.stroke;
    const bool selecting = op != "sc" && op != "SC" && op != "scn" && op != "SCN";
    if (selecting) {
      auto selected = cache_.color(CosObject::make_name(value.space_name), state.resources);
      if (!selected) {
        error_ = selected.error();
        return;
      }
      ink.space = std::move(selected).value();
    }
    ink.pattern = {};
    if (ink.space.is_pattern()) {
      // The initial Pattern color paints nothing until scn/SCN selects a
      // resource. Keep that resource bound across q/Q and nested Forms.
      ink.color = {0, 0, 0, 0};
      if (selecting) {
        return;
      }
      if (!value.pattern_name || value.components.size() != ink.space.components()) {
        error_ = invalid("Invalid pattern name or base components");
        return;
      }
      auto patterns = lookup(doc_, *state.resources, "Pattern");
      if (!patterns) {
        error_ = patterns.error();
        return;
      }
      const auto* dict = patterns.value().as_dict();
      if (!dict || !dict->contains(*value.pattern_name)) {
        error_ = Error{ErrorCode::NotFound, 0, "Missing pattern /" + *value.pattern_name};
        return;
      }
      auto resource = lookup(doc_, *dict, *value.pattern_name);
      if (!resource) {
        error_ = resource.error();
        return;
      }
      ink.pattern = std::move(resource).value();
      if (!ink.pattern.is_stream() && !ink.pattern.is_dict()) {
        error_ = invalid("Expected pattern dictionary or stream");
        return;
      }
      if (value.components.empty()) {
        return;
      }
    } else if (value.pattern_name) {
      error_ = invalid("Pattern name in non-pattern color space");
      return;
    }
    auto converted = value.components.empty() ? ink.space.convert(ink.space.initial_color())
                                              : ink.space.convert(value.components);
    if (!converted) {
      error_ = converted.error();
      return;
    }
    ink.color = converted.value();
  }
}

void Compiler::on_begin_form_xobject(std::string_view, cos::CosRef, const cos::CosStream&,
                                     const InterpreterState& state) {
  if (error_) {
    return;
  }
  const auto m = matrix(state);
  const auto bbox = state.form_bbox ? m.transform_rect(*state.form_bbox) : bounds_;
  if (!finite(m) || !std::isfinite(bbox.width()) || !std::isfinite(bbox.height())) {
    error_ = invalid("Non-finite Form geometry");
    return;
  }
  auto inherited = scopes_.back().paint;
  inherited.clips = 0;
  if (scopes_.size() == 1 && state.form_bbox) {
    root_form_bounds_ = bbox;
  }
  if (state.form_group) {
    inherited.mask.reset();  // The parent applies its mask once at PopGroup.
  }
  auto& scope = scopes_.emplace_back();
  scope.paint = std::move(inherited);
  scope.initial_visual = m;
  if (state.form_group) {
    emit(PushGroup{static_cast<float>(state.graphics.fill_alpha),
                   blend_mode(state.graphics.blend_mode), bbox, state.form_group->isolated,
                   state.form_group->knockout});
  }
  if (state.form_bbox && spend(5 * sizeof(PathSegment))) {
    push_clip({rectangle(m, *state.form_bbox)});
  }
}

void Compiler::on_end_form_xobject(std::string_view, cos::CosRef, const cos::CosStream&,
                                   const InterpreterState& state) {
  if (error_) {
    return;
  }
  restore_clips(0);
  if (state.form_group) {
    set_mask({});
    emit(PopGroup{});
  } else {
    set_mask(scopes_[scopes_.size() - 2].paint.mask);
  }
  scopes_.pop_back();
}

void Compiler::on_path_op(const ContentOp& instruction, const InterpreterState& state) {
  if (error_) {
    return;
  }
  const std::string_view op = instruction.op;
  auto& scope = scopes_.back();
  auto& path = scope.path;
  auto& segments = path.segments;
  const auto m = matrix(state);
  const auto number = [&](std::size_t i) { return *instruction.operands[i].as_number(); };
  const auto point = [&](std::size_t i) { return m.transform_point(number(i), number(i + 1)); };
  const auto add = [&](PathSegment item) {
    if (error_) {
      return;
    }
    if (!finite(item.p1) || !finite(item.p2) || !finite(item.p3)) {
      error_ = invalid("Non-finite path geometry");
    } else if (segments.size() >= doc_.limits().max_container_elements) {
      error_ = Error{ErrorCode::ContainerLimitExceeded, 0, "Too many path segments"};
    } else if (spend(sizeof(PathSegment))) {
      segments.push_back(item);
      if (item.kind == Kind::MoveTo) {
        scope.start = item.p1;
      }
      scope.current = item.kind == Kind::Close     ? scope.start
                      : item.kind == Kind::CubicTo ? item.p3
                                                   : item.p1;
    }
  };
  if (op == "m") {
    add({Kind::MoveTo, point(0)});
  } else if (op == "re") {
    const auto x = number(0), y = number(1);
    for (const auto& item : rectangle(m, {x, y, x + number(2), y + number(3)}).segments) {
      add(item);
    }
  } else if (op == "l" || op == "c" || op == "v" || op == "y" || op == "h") {
    if (segments.empty()) {
      if (doc_.parse_mode() == ParseMode::Strict) {
        error_ = invalid("Missing current point for " + instruction.op);
      } else {
        doc_.add_diagnostic({0, "Ignoring path segment without current point"});
      }
    } else if (op == "l") {
      add({Kind::LineTo, point(0)});
    } else if (op == "c") {
      add({Kind::CubicTo, point(0), point(2), point(4)});
    } else if (op == "v") {
      add({Kind::CubicTo, scope.current, point(0), point(2)});
    } else if (op == "y") {
      add({Kind::CubicTo, point(0), point(2), point(2)});
    } else if (segments.back().kind != Kind::Close) {
      add({Kind::Close});
    }
  } else if (op == "W" || op == "W*") {
    scope.pending = op == "W*" ? FillRule::EvenOdd : FillRule::NonZero;
  } else {
    const auto& g = state.graphics;
    const auto& paint = scope.paint;
    const bool both = op.starts_with('B') || op.starts_with('b');
    const bool stroke = state.visible() && (both || op == "s" || op == "S");
    const bool fill = state.visible() && (both || op == "F" || op.starts_with('f'));
    if (!segments.empty() && (op == "s" || op.starts_with('b')) &&
        segments.back().kind != Kind::Close) {
      add({Kind::Close});
    }
    // Paint against the *previous* clip, even for W B*. Move the path
    // into its last consumer and budget additional copies explicitly.
    const auto bytes = segments.size() * sizeof(PathSegment);
    if (fill && !segments.empty()) {
      const bool copy = stroke || scope.pending;
      if (copy && !spend(bytes)) {
        return;
      }
      const auto rule = op.ends_with('*') ? FillRule::EvenOdd : FillRule::NonZero;
      if (!paint.fill.pattern.is_null()) {
        const auto bounds = path.bounds();
        pattern(paint.fill, {copy ? path : std::move(path), rule}, bounds, state, false);
      } else {
        draw(FillPath{copy ? path : std::move(path), rule, paint.fill.with_alpha(g.fill_alpha)}, g);
      }
    }
    if (stroke && !segments.empty()) {
      if ((scope.pending && !spend(bytes)) || !spend(g.dash_array.size() * sizeof(double))) {
        return;
      }
      auto style = stroke_style(g, m);
      if (!style) {
        error_ = style.error();
        return;
      }
      if (!paint.stroke.pattern.is_null()) {
        if (!spend(sizeof(StrokeStyle))) {
          return;
        }
        const auto bounds = stroke_bounds(path.bounds(), style.value());
        PushClip clip{scope.pending ? path : std::move(path)};
        clip.stroke = std::make_shared<StrokeStyle>(std::move(style).value());
        pattern(paint.stroke, std::move(clip), bounds, state, true);
      } else {
        draw(StrokePath{scope.pending ? path : std::move(path), std::move(style).value(),
                        paint.stroke.with_alpha(g.stroke_alpha)},
             g);
      }
    }
    if (scope.pending) {
      push_clip({std::move(path), *scope.pending});
      scope.pending.reset();
    }
    path = {};
  }
}

void Compiler::pattern(const Ink& ink, PushClip clip, Rect target, const InterpreterState& state,
                       bool stroke) {
  if (error_) {
    return;
  }
  if (!std::isfinite(target.width()) || !std::isfinite(target.height())) {
    error_ = invalid("Non-finite pattern target");
    return;
  }
  target = intersect(target, bounds_);
  if (target.empty()) {
    return;
  }
  emit(std::move(clip));
  auto result = paint_pattern(ink, target, state, stroke);
  if (!result) {
    error_ = result.error();
    return;
  }
  emit(PopClip{});
}

Result<void> Compiler::paint_pattern(const Ink& ink, Rect target, const InterpreterState& state,
                                     bool stroke) {
  const auto* stream = ink.pattern.as_stream();
  const auto& dict = stream ? stream->dict : *ink.pattern.as_dict();
  auto type = lookup(doc_, dict, "PatternType");
  if (!type) {
    return type.error();
  }
  auto values = fixed_array<double, 6>(doc_, dict, "Matrix", std::array{1., 0., 0., 1., 0., 0.});
  if (!values) {
    return values.error();
  }
  const auto [a, b, c, d, e, f] = values.value();
  // ISO 32000-1 8.7.2 anchors a pattern in the initial coordinate system
  // of the page, Form or pattern stream. A later cm moves only the mask.
  const auto m = Matrix3x2::multiply({a, b, c, d, e, f}, scopes_.back().initial_visual);
  if (!finite(m) || !m.invert()) {
    return invalid("Invalid pattern transform");
  }
  const auto& g = state.graphics;
  const auto alpha = stroke ? g.stroke_alpha : g.fill_alpha;
  if (type.value().as_int() == 1 && stream) {
    return tile(ink, m, target, g, alpha);
  }
  if (type.value().as_int() != 2 || stream || ink.space.components()) {
    return invalid("Invalid pattern type or color space");
  }
  auto value = lookup(doc_, dict, "Shading");
  if (!value) {
    return value.error();
  }
  if (!value.value().is_dict() && !value.value().is_stream()) {
    return invalid("Missing or invalid pattern /Shading");
  }
  GraphicsState params;
  params.blend_mode = g.blend_mode;
  const auto inherited = scopes_.back().paint.mask;
  if (dict.contains("ExtGState")) {
    auto extra = lookup(doc_, dict, "ExtGState");
    if (!extra) {
      return extra.error();
    }
    if (!extra.value().is_dict()) {
      return invalid("Invalid pattern /ExtGState");
    }
    auto status = content::apply_ext_gstate(params, *extra.value().as_dict(), &doc_);
    if (!status) {
      return status.error();
    }
    if (extra.value().as_dict()->contains("SMask")) {
      if (auto selected = select_mask(params, *state.resources, m); !selected) {
        return selected.error();
      }
    }
  }
  draw_shading(value.value(), state.resources, params, m,
               alpha * (stroke ? params.stroke_alpha : params.fill_alpha), true);
  set_mask(inherited);
  return {};
}

Result<void> Compiler::compile_cell(Cell& cell, const cos::CosStream& stream, Matrix3x2 m, Rect box,
                                    std::optional<RgbaColor> stencil) {
  // A nested interpreter starts with an empty Form stack. Carry its caller's
  // depth across that boundary so alternating Forms and cells cannot evade it.
  const auto depth = depth_ + scopes_.size();
  if (depth > doc_.limits().max_nesting_depth || budget_.active.size() >= 32) {
    return Error{ErrorCode::NestingDepthExceeded, 0, "Pattern nesting limit exceeded"};
  }
  auto resources = lookup(doc_, stream.dict, "Resources");
  if (!resources) {
    return resources.error();
  }
  if (!resources.value().is_dict()) {
    return invalid("Expected pattern /Resources dictionary");
  }
  auto data = doc_.decode_stream(stream);
  if (!data) {
    return data.error();
  }
  if (data.value().size() > budget_.bytes || data.value().size() > budget_.content_bytes) {
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "Pattern stream exceeds byte limit"};
  }
  budget_.bytes -= data.value().size();
  budget_.content_bytes -= data.value().size();
  const auto bounds = m.transform_rect(box);
  if (!std::isfinite(bounds.width()) || !std::isfinite(bounds.height())) {
    return invalid("Non-finite pattern boundary");
  }
  cell.list.width = bounds.width();
  cell.list.height = bounds.height();
  Compiler child(cache_, cell.list, m, bounds, budget_, stencil);
  const auto triangles_before = budget_.triangles;
  child.depth_ = depth;
  if (!child.spend(5 * sizeof(PathSegment))) {
    return *child.error_;
  }
  child.push_clip({rectangle(m, box)});
  auto options = budget_.options;
  options.max_content_ops = budget_.ops;
  options.max_form_depth =
      std::min(options.max_form_depth, doc_.limits().max_nesting_depth - depth);
  budget_.active.push_back(&stream);
  auto status = content::ContentInterpreter::interpret_stream(
      doc_, data.value(), *resources.value().as_dict(), child, options);
  budget_.active.pop_back();
  if (!status) {
    return status.error();
  }
  status = child.finish();
  if (!status) {
    return status.error();
  }
  cell.bytes = child.spent_;
  cell.tiles = child.tiles_ + 1;
  cell.triangles = budget_.triangles - triangles_before;
  budget_.triangles = triangles_before;  // The tile expansion charges each placement.
  return {};
}

Result<void> Compiler::tile(const Ink& ink, Matrix3x2 m, Rect target, const GraphicsState& g,
                            double alpha) {
  const auto& stream = std::get<std::shared_ptr<cos::CosStream>>(ink.pattern.storage());
  if (std::ranges::find(budget_.active, stream.get()) != budget_.active.end()) {
    return Error{ErrorCode::CycleDetected, 0, "Recursive tiling pattern"};
  }
  const auto& dict = stream->dict;
  auto paint = lookup(doc_, dict, "PaintType");
  auto tiling = lookup(doc_, dict, "TilingType");
  auto xs = lookup(doc_, dict, "XStep");
  auto ys = lookup(doc_, dict, "YStep");
  if (!paint || !tiling || !xs || !ys) {
    return !paint ? paint.error() : !tiling ? tiling.error() : !xs ? xs.error() : ys.error();
  }
  const bool stencil = ink.space.components() != 0;
  const auto style = tiling.value().as_int().value_or(0);
  const double dx = std::abs(xs.value().as_number().value_or(0));
  const double dy = std::abs(ys.value().as_number().value_or(0));
  if (paint.value().as_int() != (stencil ? 2 : 1) || style < 1 || style > 3 || !std::isfinite(dx) ||
      !std::isfinite(dy) || dx == 0 || dy == 0) {
    return invalid("Invalid tiling pattern parameters");
  }
  auto bbox = fixed_array<double, 4>(doc_, dict, "BBox");
  if (!bbox) {
    return bbox.error();
  }
  const auto [x0, y0, x1, y1] = bbox.value();
  const Rect box{std::min(x0, x1), std::min(y0, y1), std::max(x0, x1), std::max(y0, y1)};
  if (box.empty()) {
    return invalid("Empty pattern /BBox");
  }
  const auto area = m.invert()->transform_rect(target);
  const auto remaining = budget_.tiles - tiles_;
  auto columns = tile_range(area.x0, area.x1, box.x0, box.x1, dx, remaining);
  if (!columns) {
    return columns.error();
  }
  const auto [left, width] = columns.value();
  if (!width) {
    return {};
  }
  auto rows = tile_range(area.y0, area.y1, box.y0, box.y1, dy, remaining / width);
  if (!rows) {
    return rows.error();
  }
  const auto [top, height] = rows.value();
  if (!height) {
    return {};
  }
  const auto& c = ink.color;
  const CellKey key{stream, {m.a, m.b, m.c, m.d, m.e, m.f, c.r, c.g, c.b, c.a}};
  auto [it, inserted] = budget_.cells.try_emplace(key);
  auto& cell = it->second;
  if (inserted) {
    auto compiled = compile_cell(cell, *stream, m, box, stencil ? std::optional{c} : std::nullopt);
    if (!compiled) {
      budget_.cells.erase(it);
      return compiled.error();
    }
  }
  const auto count = width * height;
  const auto blend = blend_mode(g.blend_mode);
  const bool group = blend != BlendMode::Normal || alpha != 1 || scopes_.back().paint.mask;
  if (group) {
    emit(PushGroup{static_cast<float>(alpha), blend, target});
  }
  // Account for descendants before copying any commands, including a
  // nested cell's own tile count, images, gradient stops and glyph data.
  if (cell.tiles > remaining / count ||
      cell.triangles > (doc_.limits().max_mesh_triangles - budget_.triangles) / count ||
      cell.list.commands.size() >
          (doc_.limits().max_container_elements - list_.commands.size()) / count) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Pattern expansion limit exceeded"};
  }
  if (cell.bytes > budget_.bytes / count) {
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "Pattern expansion exceeds byte limit"};
  }
  if (!spend(cell.bytes * count)) {
    return *error_;
  }
  tiles_ += cell.tiles * count;
  budget_.triangles += cell.triangles * count;
  for (std::size_t y = 0; y < height; ++y) {
    for (std::size_t x = 0; x < width; ++x) {
      const auto tx = (left + static_cast<double>(x)) * dx;
      const auto ty = (top + static_cast<double>(y)) * dy;
      const Point delta{tx * m.a + ty * m.c, tx * m.b + ty * m.d};
      if (!finite(delta)) {
        return invalid("Non-finite tile offset");
      }
      TileMasks masks;
      for (const auto& command : cell.list.commands) {
        translate(list_.commands.emplace_back(command), delta, masks);
      }
    }
  }
  if (group) {
    emit(PopGroup{});
  }
  return {};
}

void Compiler::on_shading(std::string_view, const CosObject& value, const InterpreterState& state) {
  draw_shading(value, state.resources, state.graphics, matrix(state), state.graphics.fill_alpha);
}

void Compiler::draw_shading(const CosObject& value, const CosDict* resources,
                            const GraphicsState& graphics, Matrix3x2 m, double alpha,
                            bool pattern) {
  if (error_) {
    return;
  }
  const auto& dict = value.is_stream() ? value.as_stream()->dict : *value.as_dict();
  auto desc = shading(cache_, value, resources, alpha, stencil_, m, pattern,
                      doc_.limits().max_mesh_triangles - budget_.triangles, budget_.bytes);
  if (!desc) {
    error_ = desc.error();
    return;
  }
  const auto bytes = std::visit(
      [&](const auto& s) {
        if constexpr (requires { s.stops; }) {
          return s.stops.size() * sizeof(GradientStop);
        } else {
          auto size = s.color.functions.size() * sizeof(PdfFunction);
          if constexpr (requires { s.geometry; }) {
            size += detail::mesh_bytes(*s.geometry);
            budget_.triangles += s.geometry->triangles.size();
          }
          return size;
        }
      },
      desc.value());
  if (!spend(bytes)) {
    return;
  }
  if (dict.contains("BBox")) {
    auto box = fixed_array<double, 4>(doc_, dict, "BBox");
    if (!box) {
      error_ = box.error();
      return;
    }
    if (!spend(5 * sizeof(PathSegment))) {
      return;
    }
    const auto [x0, y0, x1, y1] = box.value();
    const auto bounds = m.transform_rect({x0, y0, x1, y1});
    if (!std::isfinite(bounds.width()) || !std::isfinite(bounds.height())) {
      error_ = invalid("Non-finite shading boundary");
      return;
    }
    emit(PushClip{rectangle(m, {x0, y0, x1, y1})});
  }
  draw(DrawShading{std::move(desc).value(), m}, graphics);
  if (dict.contains("BBox")) {
    emit(PopClip{});
  }
}

Result<Point> Compiler::show_text(const ContentOp& op, const InterpreterState& state) {
  if (error_) {
    return *error_;
  }
  auto selected = content::detail::selected_font(cache_.fonts, state);
  if (!selected) {
    return selected.error();
  }
  const auto& font = *selected.value();
  const auto& metrics = font.metrics();
  const auto& g = state.graphics;
  const auto& ts = g.text_state;
  if (!state.visible() && ts.render_mode < 4) {
    // Hidden text still advances Tm. No glyph outlines or substitutions needed.
    return content::detail::position_text(font, op, state, visual_,
                                          [](const auto&...) { return Result<void>{}; });
  }
  const auto& paint = scopes_.back().paint;
  const auto& family = metrics.base_font.empty() ? ts.font_name : metrics.base_font;
  const double sign = std::copysign(1.0, ts.font_size);
  const auto text_matrix =
      Matrix3x2::multiply({sign * ts.horizontal_scale / 100, 0, 0, sign, 0, ts.rise},
                          Matrix3x2::multiply(state.text.text_matrix, matrix(state)));
  if (!finite(text_matrix)) {
    return content::detail::invalid_geometry();
  }
  std::optional<detail::FontFallback> fallback;
  if (budget_.use_system_font_fallbacks && !metrics.truetype && !metrics.vector_font &&
      !font.is_type3()) {
    fallback.emplace(metrics);
  }
  DrawGlyphRun run;
  std::size_t before = spent_;
  const auto visit = [&](const content::TextGlyph& glyph, const content::DecodedGlyph& code,
                         std::size_t, std::size_t, double) -> Result<void> {
    // Split only when the program changes. A missing character can use a
    // secondary face or lettering without changing the PDF text cursor.
    const auto substitute = fallback ? fallback->glyph(code) : detail::SubstituteGlyph{};
    const auto& face = fallback ? substitute.font : metrics.truetype;
    const auto& outlines = fallback ? substitute.vector_font : metrics.vector_font;
    if (!run.glyphs.empty() && (run.truetype != face || run.vector_font != outlines)) {
      paint_text(std::move(run), state, spent_ - before);
      run = {};
      before = spent_;
    }
    if (run.glyphs.empty()) {
      if (!spend(family.size()) || !spend(g.dash_array.size() * sizeof(double))) {
        return *error_;
      }
      auto style = stroke_style(g, matrix(state));
      if (!style) {
        return style.error();
      }
      run.font_family = family;
      run.font_size = std::abs(ts.font_size);
      run.is_bold = metrics.is_bold;
      run.is_italic = metrics.is_italic;
      run.render_mode = ts.render_mode;
      run.fill = paint.fill.with_alpha(g.fill_alpha);
      run.stroke = paint.stroke.with_alpha(g.stroke_alpha);
      run.stroke_style = std::move(style).value();
      run.truetype = face;
      run.vector_font = outlines;
      run.text_matrix = text_matrix;
      run.font_matrix = substitute.font_matrix(metrics.is_italic);
      run.substituted = fallback.has_value();
    }
    if (run.glyphs.size() >= doc_.limits().max_container_elements) {
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many glyphs in run"};
    }
    if (!spend(sizeof(PositionedGlyph)) || !spend(code.utf8.size())) {
      return *error_;
    }
    auto origin = glyph.baseline_origin;
    if (metrics.vertical_mode) {
      const auto v = font.vertical_origin_em(code.cid);
      const auto& m = run.text_matrix;
      origin.x -= (v.x * m.a + v.y * m.c) * run.font_size;
      origin.y -= (v.x * m.b + v.y * m.d) * run.font_size;
    }
    if (!finite(origin) || !std::isfinite(glyph.advance) || !std::isfinite(glyph.bbox.width()) ||
        !std::isfinite(glyph.bbox.height())) {
      return content::detail::invalid_geometry();
    }
    run.glyphs.push_back(
        {code.utf8, fallback ? substitute.gid : code.gid, origin, glyph.advance, glyph.bbox});
    return {};
  };
  auto advance = content::detail::position_text(font, op, state, visual_, visit);
  if (!advance) {
    return advance.error();
  }
  if (!run.glyphs.empty()) {
    paint_text(std::move(run), state, spent_ - before);
  }
  return advance;
}

void Compiler::paint_text(DrawGlyphRun&& run, const InterpreterState& state, std::size_t bytes) {
  const auto& g = state.graphics;
  const auto& ts = g.text_state;
  const auto& paint = scopes_.back().paint;
  scopes_.back().text_clip |= ts.render_mode >= 4;
  if (!state.visible()) {
    run.render_mode = 7;  // Only the clipping effect of modes 4–7 survives.
    emit(std::move(run));
    return;
  }
  const int mode = ts.render_mode & 3;
  const bool fill = mode == 0 || mode == 2;
  const bool stroke = mode == 1 || mode == 2;
  if ((!fill || paint.fill.pattern.is_null()) && (!stroke || paint.stroke.pattern.is_null())) {
    draw(std::move(run), g);
  } else {
    // Split mixed fill/stroke paint in PDF order. A mode-7 run contributes
    // the original glyph interiors separately to the union consumed by ET.
    const auto bounds = detail::glyph_ink_bounds(run);
    bool first = true;
    const auto part = [&](const Ink& ink, bool outline) {
      if (!first && !spend(bytes)) {
        return;
      }
      first = false;
      run.render_mode = outline ? 1 : 0;
      if (ink.pattern.is_null()) {
        draw(run, g);
      } else if (spend(sizeof(DrawGlyphRun))) {
        PushClip clip;
        clip.glyphs = std::make_shared<DrawGlyphRun>(run);
        pattern(ink, std::move(clip), outline ? stroke_bounds(bounds, run.stroke_style) : bounds,
                state, outline);
      }
    };
    if (fill) {
      part(paint.fill, false);
    }
    if (stroke) {
      part(paint.stroke, true);
    }
    if (ts.render_mode >= 4 && spend(bytes)) {
      run.render_mode = 7;
      emit(std::move(run));
    }
  }
}

}  // namespace

Rect Path::bounds() const {
  if (segments.empty()) {
    return {};
  }
  Point current = segments.front().p1, start = current;
  Rect box{current.x, current.y, current.x, current.y};
  for (const auto& s : segments) {
    // A NaN can otherwise disappear in min/max and turn malformed geometry
    // into an apparently valid off-screen path before raster validation.
    if ((s.kind != Kind::Close && !finite(s.p1)) ||
        (s.kind == Kind::CubicTo && (!finite(s.p2) || !finite(s.p3)))) {
      return {0, 0, std::numeric_limits<double>::quiet_NaN(), 0};
    }
    if (s.kind == Kind::CubicTo) {
      extrema(current.x, s.p1.x, s.p2.x, s.p3.x, box.x0, box.x1);
      extrema(current.y, s.p1.y, s.p2.y, s.p3.y, box.y0, box.y1);
      current = s.p3;
    } else if (s.kind == Kind::Close) {
      current = start;
    } else {
      current = s.p1;
      if (s.kind == Kind::MoveTo) {
        start = current;
      }
    }
    box.x0 = std::min(box.x0, current.x);
    box.y0 = std::min(box.y0, current.y);
    box.x1 = std::max(box.x1, current.x);
    box.y1 = std::max(box.y1, current.y);
  }
  return box;
}

Result<DisplayList> build_display_list(const doc::Document& doc, std::size_t page_index,
                                       DisplayListOptions opts, ResourceCache* cache) {
  auto page = doc::resolve_page(doc, page_index);
  if (!page) {
    return page.error();
  }
  const auto& info = page.value().info;
  const auto box = info.crop_box.value_or(info.media_box);
  DisplayList list;
  list.width = box.x1 - box.x0;
  list.height = box.y1 - box.y0;
  if (!std::isfinite(list.width) || !std::isfinite(list.height) || list.width <= 0 ||
      list.height <= 0) {
    return invalid("Invalid page dimensions");
  }
  if (info.rotate == 90 || info.rotate == 270) {
    std::swap(list.width, list.height);
  }
  const auto& limits = doc.limits();
  Budget budget{{opts.max_content_ops, opts.max_form_depth},
                {doc, opts.layer_overrides},
                opts.use_system_font_fallbacks,
                limits.max_decompressed_bytes,
                std::min(limits.max_container_elements, limits.max_pattern_tiles),
                std::min(limits.max_content_ops, opts.max_content_ops),
                limits.max_decompressed_bytes};
  detail::ResourceStore local(doc, 0);
  Compiler sink(cache ? cache->bind(doc) : local, list,
                content::detail::visual_transform(box, info.rotate),
                {0, 0, list.width, list.height}, budget);
  const auto& dict = page.value().dict;
  auto resources = lookup(doc, dict, "Resources");
  if (!resources) {
    return resources.error();
  }
  const CosDict empty;
  const auto* active = resources.value().as_dict();
  const auto& scope = active ? *active : empty;
  {
    // Account for /Contents together with all invoked Forms and appearances.
    // Release the coalesced page buffer before synthesizing any annotations.
    auto data = doc::page_content_bytes(doc, dict);
    if (!data) {
      return data.error();
    }
    if (data.value().size() > budget.content_bytes) {
      return Error{ErrorCode::DecompressionLimitExceeded, 0, "Page contents exceed byte limit"};
    }
    budget.content_bytes -= data.value().size();
    auto result = content::ContentInterpreter::interpret_stream(doc, data.value(), scope, sink,
                                                                budget.options);
    if (!result) {
      return result.error();
    }
  }
  auto status = sink.finish();
  if (!status) {
    return status.error();
  }
  const auto start = list.commands.size();
  if (auto painted = sink.annotations(dict, scope); !painted) {
    return painted.error();
  }
  if (list.commands.size() > start) {
    list.first_annotation = start;
  }
  return list;
}

}  // namespace vellum::render
