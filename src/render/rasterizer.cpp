#include "vellum/render/rasterizer.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <exception>
#ifndef __EMSCRIPTEN__
#include <thread>
#endif
#include <limits>
#include <map>
#include <span>
#include <utility>

#include "glyph_contour.hpp"
#include "raster_glyph.hpp"
#include "raster_sampling.hpp"
#include "raster_scan.hpp"
#include "raster_window.hpp"
#include "shading.hpp"
#include "vellum/doc/document.hpp"

namespace vellum::render {
namespace {

using detail::Clip;
using detail::Pixel;
using detail::Polylines;
using detail::Window;
using Mask = std::vector<float>;

Error invalid(const char* message) {
  return {ErrorCode::SyntaxError, 0, message};
}

bool finite(const Matrix3x2& m) {
  return std::isfinite(m.a) && std::isfinite(m.b) && std::isfinite(m.c) && std::isfinite(m.d) &&
         std::isfinite(m.e) && std::isfinite(m.f);
}

// Validate scope order before allocating surfaces. Bound the working set
// using the *peak* simultaneous layers, including knockout shapes, a pending
// text clip and the scan converter's difference row.
struct BandPlan {
  std::size_t rows;
  std::size_t depth;
  unsigned workers;
};

struct WorkingSet {
  std::size_t peak, row_bytes, depth;
  bool masks;
};

Result<WorkingSet> measure(const DisplayList& list, const SecurityLimits& limits,
                           std::size_t& commands_left, std::size_t ancestors = 0) {
  if (list.commands.size() > commands_left) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many raster commands"};
  }
  commands_left -= list.commands.size();
  constexpr auto clip = sizeof(float);
  constexpr auto group = sizeof(Pixel) + sizeof(float);
  std::size_t bytes = sizeof(Pixel) + clip;
  auto peak = bytes;
  std::size_t row_bytes = sizeof(double);
  std::size_t depth = 0;
  struct Scope {
    std::size_t bytes;
    bool parent_mask;
  };
  std::vector<Scope> stack;
  bool masked = false, has_masks = false;
  std::size_t nested_rows = 0;
  for (const auto& op : list.commands) {
    if (std::holds_alternative<DrawImage>(op)) {
      row_bytes = sizeof(double) + sizeof(Pixel) + sizeof(detail::ImageSampler::Column);
    } else if (const auto* draw = std::get_if<DrawShading>(&op)) {
      if (std::holds_alternative<MeshShading>(draw->shading)) {
        peak = std::max(peak, bytes + sizeof(RgbaColor));
      }
    } else if (const auto* mask = std::get_if<PushSoftMask>(&op)) {
      if (masked || !mask->mask_list ||
          (mask->transfer && (mask->transfer->inputs() != 1 || mask->transfer->outputs() != 1)) ||
          !std::isfinite(mask->bbox.width()) || !std::isfinite(mask->bbox.height())) {
        return invalid("Invalid display list soft mask");
      }
      const auto level = ancestors + stack.size() + 1;
      if (level > std::min<std::size_t>(limits.max_nesting_depth, 64)) {
        return Error{ErrorCode::NestingDepthExceeded, 0, "Raster soft mask nesting limit"};
      }
      const auto nested = measure(*mask->mask_list, limits, commands_left, level);
      if (!nested) {
        return nested.error();
      }
      masked = has_masks = true;
      bytes += sizeof(float);
      peak = std::max(peak, bytes + nested.value().peak);
      nested_rows = std::max(nested_rows, nested.value().row_bytes);
      depth = std::max({depth, level, nested.value().depth});
    } else if (std::holds_alternative<PopSoftMask>(op)) {
      if (!masked) {
        return invalid("Unmatched display list soft mask");
      }
      masked = false;
      bytes -= sizeof(float);
    }
    const auto push = std::holds_alternative<PushGroup>(op)  ? group
                      : std::holds_alternative<PushClip>(op) ? clip
                                                             : 0;
    const auto pop = std::holds_alternative<PopGroup>(op)  ? group
                     : std::holds_alternative<PopClip>(op) ? clip
                                                           : 0;
    if (push) {
      if (ancestors + stack.size() >= limits.max_nesting_depth) {
        return Error{ErrorCode::NestingDepthExceeded, 0, "Raster group or clip nesting limit"};
      }
      const auto* path = std::get_if<PushClip>(&op);
      const bool scissor = path && !path->use_text && !path->stroke && !path->glyphs &&
                           detail::rectangle(path->path);
      stack.push_back({scissor ? 0 : push, masked});
      if (push == group) {
        masked = false;
      }
      depth = std::max(depth, ancestors + stack.size());
      bytes += stack.back().bytes;
      peak = std::max(peak, bytes);
    } else if (pop) {
      if (stack.empty() || (stack.back().bytes == group) != (pop == group) ||
          (pop == group && masked)) {
        return invalid("Mismatched display list group or clip");
      }
      if (pop == group) {
        masked = stack.back().parent_mask;
      }
      bytes -= stack.back().bytes;
      stack.pop_back();
    }
  }
  if (!stack.empty() || masked) {
    return invalid("Unclosed display list group, clip or soft mask");
  }
  return WorkingSet{peak, row_bytes + nested_rows, depth, has_masks};
}

Result<BandPlan> band_height(const DisplayList& list, std::uint32_t width,
                             const SecurityLimits& limits, bool cropped, unsigned workers) {
  auto commands_left = limits.max_container_elements;
  auto usage = measure(list, limits, commands_left);
  if (!usage) {
    return usage.error();
  }
  const auto [peak, row_bytes, depth, masks] = usage.value();
  constexpr std::size_t scratch = 128ULL * 1024 * 1024;
  if (peak + row_bytes > scratch / width ||
      (masks && peak + row_bytes > limits.max_decompressed_bytes / width)) {
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "Raster row exceeds working memory"};
  }
  // Keep viewport layers small. A cropped pass can cheaply skip everything
  // outside each band and the image filter levels are shared across bands.
  constexpr std::size_t tile_scratch = 12ULL * 1024 * 1024;
  const auto budget = cropped ? std::min(tile_scratch, limits.max_decompressed_bytes)
                              : limits.max_decompressed_bytes;
  // Share scratch across concurrent strips, including one set of scan
  // and sampling buffers per worker. Always allow a single float row.
  const auto per_column = std::max(peak + row_bytes, std::min(scratch, budget) / width);
  workers = static_cast<unsigned>(std::min<std::size_t>(workers, per_column / (peak + row_bytes)));
  return BandPlan{(per_column / workers - row_bytes) / peak, depth, workers};
}

// Each group accumulates only its own contribution over transparent black.
// A non-isolated group's initial backdrop is consulted for blending, but is
// never baked into this buffer or painted a second time on PopGroup.
struct Layer {
  PushGroup group;
  std::vector<Pixel> pixels;
  std::vector<Clip> clips;
  Mask shape;      // Propagate geometric coverage up to any knockout ancestor.
  Mask soft_mask;  // Opacity only. Never bake this into the geometric clip or shape.

  Window base;
  Window clip_window() const { return clips.empty() ? base : clips.back().window; }
  bool masked() const {
    return !clips.empty() && (clips.back().mask_depth || !clips.back().border.solid());
  }

  bool simple() const { return !masked() && !group.knockout && shape.empty() && soft_mask.empty(); }

  // Callers trim whole spans to clip_window() before compositing.
  float coverage(std::uint32_t x, std::uint32_t y) const {
    const auto& clip = clips.back();
    float value = 1;
    if (clip.mask_depth) {
      const auto& mask = clips[clip.mask_depth - 1];
      value = mask.pixels[mask.index(x, y)];
    }
    if (!clip.border.solid()) {
      value *= clip.border.horizontal(clip.window, x) * clip.border.vertical(clip.window, y);
    }
    return value;
  }
};

struct ImageLevels {
  std::map<const DrawImage*, detail::ImageSampler> samplers;
  std::vector<Window> text_bounds;
  std::size_t depth;
  detail::MeshCache meshes{};
  std::map<const DisplayList*, std::unique_ptr<ImageLevels>> masks{};
};

bool valid(Rect box) {
  return std::isfinite(box.width()) && std::isfinite(box.height());
}

const StrokeStyle* clip_stroke(const PushClip& cmd) {
  return cmd.glyphs && cmd.glyphs->render_mode == 1 ? &cmd.glyphs->stroke_style : cmd.stroke.get();
}

Result<Window> clip_bounds(const PushClip& cmd, Window parent, double scale,
                           const SecurityLimits& limits, bool aa) {
  if (cmd.glyphs && cmd.glyphs->glyphs.size() > limits.max_container_elements) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many clip glyphs"};
  }
  if (cmd.path.segments.size() > limits.max_container_elements) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many clip segments"};
  }
  const auto box = cmd.glyphs ? detail::glyph_ink_bounds(*cmd.glyphs) : cmd.path.bounds();
  const auto* stroke = clip_stroke(cmd);
  const auto pad = stroke ? detail::stroke_padding(*stroke, scale) : 0.;
  if (!valid(box) || !std::isfinite(pad)) {
    return invalid("Non-finite clip bounds");
  }
  if (!cmd.glyphs && !stroke && detail::rectangle(cmd.path)) {
    const auto& segments = cmd.path.segments;
    const auto points =
        segments.size() - (segments.back().kind == PathSegment::Kind::Close ? 1U : 0U);
    if (points > limits.max_decompressed_bytes / (sizeof(Point) + sizeof(detail::Polyline))) {
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many clip points"};
    }
    detail::intersect_rectangle(parent, box, scale, aa, true);
    return parent;
  }
  return parent.crop(box, scale, pad);
}

// A serial pass establishes conservative visibility and spends the single
// filter budget in command order. All worker access after this is read-only.
Result<ImageLevels> prepare(const DisplayList& list, Window window, double scale,
                            const SecurityLimits& limits, std::size_t depth, bool aa,
                            std::size_t& remaining, std::size_t& triangles_left) {
  ImageLevels levels{{}, {}, depth};
  std::vector<Window> parents;
  parents.reserve(depth);
  auto visible = window;
  Rect text{};
  for (const auto& op : list.commands) {
    if (const auto* mask = std::get_if<PushSoftMask>(&op)) {
      // Q can reactivate the same Form under a different clip. Prepare
      // its immutable resources once for the whole requested window.
      auto& child = levels.masks[mask->mask_list.get()];
      if (!child) {
        auto nested =
            prepare(*mask->mask_list, window, scale, limits, depth, aa, remaining, triangles_left);
        if (!nested) {
          return nested.error();
        }
        child = std::make_unique<ImageLevels>(std::move(nested).value());
      }
    } else if (const auto* clip = std::get_if<PushClip>(&op)) {
      parents.push_back(visible);
      if (clip->use_text) {
        visible = visible.crop(text, scale);
        levels.text_bounds.push_back(visible);
        text = {};
      } else if (!visible.empty()) {
        auto bounds = clip_bounds(*clip, visible, scale, limits, aa);
        if (!bounds) {
          return bounds.error();
        }
        visible = bounds.value();
      }
    } else if (const auto* group = std::get_if<PushGroup>(&op)) {
      parents.push_back(visible);
      if (!group->bbox.empty() && valid(group->bbox)) {
        visible = visible.crop(group->bbox, scale);
      }
    } else if (std::holds_alternative<PopClip>(op) || std::holds_alternative<PopGroup>(op)) {
      visible = parents.back();
      parents.pop_back();
    } else if (visible.empty()) {
      continue;
    } else if (const auto* draw = std::get_if<DrawShading>(&op)) {
      if (const auto* mesh = std::get_if<MeshShading>(&draw->shading)) {
        auto status = levels.meshes.prepare(*draw, *mesh, scale, limits, remaining, triangles_left);
        if (!status) {
          return status.error();
        }
      }
    } else if (const auto* run = std::get_if<DrawGlyphRun>(&op); run && run->render_mode >= 4) {
      if (run->glyphs.size() > limits.max_container_elements) {
        return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many raster glyphs"};
      }
      const auto box = detail::glyph_ink_bounds(*run);
      if (!valid(box)) {
        return invalid("Non-finite text clip bounds");
      }
      text = text.union_with(box);
    } else if (const auto* cmd = std::get_if<DrawImage>(&op)) {
      const auto& m = cmd->transform;
      if (!finite(m) || !std::isfinite(cmd->alpha)) {
        return invalid("Invalid image transform or opacity");
      }
      const auto bounds = m.transform_rect({0, 0, 1, 1});
      if (!valid(bounds)) {
        return invalid("Invalid image bounds");
      }
      if (!bounds.intersects(visible.points(scale))) {
        continue;
      }
      const auto& image = cmd->image;
      if (!image.width || !image.height ||
          image.width > limits.max_decompressed_bytes / 4 / image.height ||
          image.rgba.size() != static_cast<std::size_t>(image.width) * image.height * 4) {
        return Error{ErrorCode::InvalidStreamLength, 0, "Invalid RGBA image size"};
      }
      if (const auto inverse = m.invert()) {
        auto it = levels.samplers.try_emplace(cmd, *cmd).first;
        auto status = it->second.prepare(*inverse, scale, visible.points(scale), remaining);
        if (!status) {
          return status.error();
        }
      }
    }
  }
  levels.text_bounds.push_back(window.crop(text, scale));
  return levels;
}

struct RasterWork {
  std::atomic_size_t crossings{256ULL * 1024 * 1024};
  std::atomic_size_t shading_samples{256ULL * 1024 * 1024};
};

class SoftwareRasterizer {
public:
  SoftwareRasterizer(Window window, const ImageLevels& levels, std::uint32_t top,
                     std::uint32_t bottom, const RasterOptions& opts, const SecurityLimits& limits,
                     RasterWork& work, detail::GlyphCache& glyphs)
      : left_(window.left),
        width_(window.right - window.left),
        output_top_(window.top),
        top_(top),
        bottom_(bottom),
        count_(static_cast<std::size_t>(bottom - top) * width_),
        paper_(Pixel::from(opts.background)),
        scale_(opts.dpi / 72),
        limits_(limits),
        levels_(levels),
        opts_(opts),
        work_(work),
        aa_(opts.enable_antialiasing),
        glyphs_(glyphs),
        scan_(left_, width_, top, bottom, scale_, opts.enable_antialiasing, work.crossings) {
    auto& layer = layers_.emplace_back();
    layer.base = {left_, top_, left_ + width_, bottom_};
    layer.clips.reserve(levels_.depth);
  }

  Result<void> render(const DisplayList& list, Pixmap& output) {
    auto* dst = output.rgba.data() + static_cast<std::size_t>(top_ - output_top_) * width_ * 4;
    // A scanned page often contains only one upright image. Stream the
    // samples over the background straight to RGBA8, retaining just a row.
    if (list.commands.size() == 1 && !levels_.samplers.empty()) {
      const auto& [cmd, sampler] = *levels_.samplers.begin();
      const auto& m = cmd->transform;
      const auto inverse = m.invert();
      if (upright(m, *inverse) && blit(sampler, *inverse, m.transform_rect({0, 0, 1, 1}),
                                       std::clamp(cmd->alpha, 0.F, 1.F), dst)) {
        return {};
      }
    }
    if (auto status = replay(list, paper_); !status) {
      return status;
    }
    for (const auto& pixel : layers_.front().pixels) {
      store_pixel(dst, pixel);
      dst += 4;
    }
    return {};
  }

private:
  std::uint32_t left_, width_, output_top_, top_, bottom_;
  std::size_t count_;
  Pixel paper_;
  double scale_;
  const SecurityLimits& limits_;
  const ImageLevels& levels_;
  const RasterOptions& opts_;
  RasterWork& work_;
  bool aa_;
  detail::GlyphCache& glyphs_;
  detail::ScanConverter scan_;
  std::vector<Layer> layers_;
  std::vector<detail::ImageSampler::Column> columns_;
  std::vector<Pixel> row_;
  Clip text_clip_{};
  std::size_t text_index_ = 0;

  Result<void> replay(const DisplayList& list, Pixel background) {
    layers_.front().pixels.assign(count_, background);
    for (const auto& op : list.commands) {
      auto result = std::visit([this](const auto& command) { return paint(command); }, op);
      if (!result) {
        return result.error();
      }
    }
    return {};
  }

  static void store_pixel(std::uint8_t* dst, Pixel pixel) {
    if (pixel.a == 1) {
      const auto byte = [](float value) {
        return static_cast<std::uint8_t>(std::min(1.F, std::max(0.F, value)) * 255 + .5F);
      };
      dst[0] = byte(pixel.r);
      dst[1] = byte(pixel.g);
      dst[2] = byte(pixel.b);
      dst[3] = 255;
      return;
    }
    const auto bytes = pixel.straight().to_u8();
    if (bytes[3] == 0) {
      std::fill_n(dst, 4, 0);
    } else {
      std::copy(bytes.begin(), bytes.end(), dst);
    }
  }

  std::size_t index(std::uint32_t x, std::uint32_t y) const {
    return static_cast<std::size_t>(y - top_) * width_ + (x - left_);
  }

  Pixel backdrop(std::size_t i) const {
    Pixel result{};
    for (auto it = layers_.rbegin(); it != layers_.rend(); ++it) {
      if (!it->group.knockout) {
        result = result + it->pixels[i] * (1 - result.a);
      }
      if (it->group.isolated || result.a >= 1) {
        break;
      }
    }
    return result;
  }

  void composite(std::uint32_t x, std::uint32_t y, Pixel source, float coverage,
                 BlendMode mode = BlendMode::Normal, float shape = 1) {
    auto& layer = layers_.back();
    if (layer.masked()) {
      coverage *= layer.coverage(x, y);
    }
    const auto i = index(x, y);
    if (coverage <= 0) {
      return;
    }
    if (mode != BlendMode::Normal) {
      source = detail::blend(source, backdrop(i), mode);
    }
    const auto opacity = layer.soft_mask.empty() ? 1.F : layer.soft_mask[i];
    source = source * (opacity * coverage);
    shape *= coverage;
    if (!layer.shape.empty()) {
      layer.shape[i] += (1 - layer.shape[i]) * shape;
    }
    // SrcOver. In a knockout group the object's shape removes prior
    // siblings even where the object's opacity is below one.
    auto& dst = layer.pixels[i];
    dst = source + dst * (1 - (layer.group.knockout ? shape : source.a));
  }

  Result<void> solid(const Polylines& lines, FillRule rule, RgbaColor color, bool fill = true,
                     bool collect_text = false) {
    const auto ink = Pixel::from(color);
    auto& layer = layers_.back();
    const auto w = layer.clip_window();
    const bool simple = layer.simple();
    return scan_.scan(lines, rule, [&](auto y, auto x, std::span<const double> span) {
      if (collect_text) {
        auto column = x;
        const auto part = text_clip_.window.trim(y, column, span);
        for (auto value : part) {
          auto& dest = text_clip_.pixels[text_clip_.index(column++, y)];
          dest = std::max(dest, static_cast<float>(value));
        }
      }
      if (fill) {
        const auto part = w.trim(y, x, span);
        if (simple && !part.empty()) {
          // Hoist mask and knockout checks out of ordinary filled spans.
          auto* dst = layer.pixels.data() + index(x, y);
          for (auto value : part) {
            const auto src = ink * static_cast<float>(value);
            *dst = src + *dst * (1 - src.a);
            ++dst;
          }
        } else {
          for (auto value : part) {
            composite(x++, y, ink, static_cast<float>(value));
          }
        }
      }
    });
  }

  Result<void> stroke(const Polylines& lines, const StrokeStyle& style, RgbaColor color) {
    auto outline = detail::stroke_outline(lines, style, scale_, limits_);
    if (!outline) {
      return outline.error();
    }
    return solid(outline.value(), FillRule::NonZero, color);
  }

  bool outside(Rect box, double pad = 0) const {
    if (!valid(box) || !std::isfinite(pad)) {
      return false;
    }
    const auto w = layers_.back().clip_window();
    return (box.x1 + pad) * scale_ <= w.left || (box.x0 - pad) * scale_ >= w.right ||
           (box.y1 + pad) * scale_ <= w.top || (box.y0 - pad) * scale_ >= w.bottom;
  }

  Result<void> paint(const FillPath& cmd) {
    if (layers_.back().clip_window().empty() || outside(cmd.path.bounds())) {
      return {};
    }
    auto lines = detail::flatten(cmd.path, scale_, limits_);
    if (!lines) {
      return lines.error();
    }
    return solid(lines.value(), cmd.rule, cmd.color);
  }

  Result<void> paint(const StrokePath& cmd) {
    if (layers_.back().clip_window().empty() ||
        outside(cmd.path.bounds(), detail::stroke_padding(cmd.style, scale_))) {
      return {};
    }
    auto lines = detail::flatten(cmd.path, scale_, limits_);
    if (!lines) {
      return lines.error();
    }
    return stroke(lines.value(), cmd.style, cmd.color);
  }

  Result<void> paint(const PushClip& cmd) {
    auto& layer = layers_.back();
    const auto parent = layer.clip_window();
    if (cmd.use_text) {
      ++text_index_;
      auto mask = std::exchange(text_clip_, {});
      const auto w = mask.window.intersect(parent);
      // Text can be collected across several runs and blend groups. Apply
      // the effective parent exactly once, at ET.
      if (w.empty()) {
        layer.clips.push_back(Clip{Window{}});
        return {};
      }
      if (layer.masked() || w.left != mask.window.left || w.right != mask.window.right ||
          w.top != mask.window.top || w.bottom != mask.window.bottom) {
        std::size_t i = 0;
        for (auto y = w.top; y < w.bottom; ++y) {
          for (auto x = w.left; x < w.right; ++x) {
            const auto value = mask.pixels[mask.index(x, y)];
            mask.pixels[i++] = layer.masked() ? value * layer.coverage(x, y) : value;
          }
        }
        mask.pixels.resize(i);
      }
      mask.window = w;
      mask.mask_depth = layer.clips.size() + 1;
      layer.clips.push_back(std::move(mask));
      return {};
    }
    if (parent.empty()) {
      layer.clips.push_back(Clip{Window{}});
      return {};
    }
    const auto* stroke_style = clip_stroke(cmd);
    if (!cmd.glyphs && !stroke_style && detail::rectangle(cmd.path)) {
      Clip scissor{parent};
      scissor.border =
          detail::intersect_rectangle(scissor.window, cmd.path.bounds(), scale_, aa_, true);
      if (!layer.clips.empty()) {
        scissor.inherit(layer.clips.back());
      }
      layer.clips.push_back(std::move(scissor));
      return {};
    }
    auto bounds = clip_bounds(cmd, parent, scale_, limits_, aa_);
    if (!bounds) {
      return bounds.error();
    }
    const auto w = bounds.value();
    Clip mask{w};
    if (w.empty()) {
      layer.clips.push_back(std::move(mask));
      return {};
    }
    mask.pixels.resize(w.area());
    mask.mask_depth = layer.clips.size() + 1;
    const auto collect = [&](const Polylines& lines) -> Result<void> {
      const auto scan = [&](const Polylines& shape) {
        return scan_.scan(shape, cmd.rule, [&](auto y, auto x, std::span<const double> span) {
          for (auto value : w.trim(y, x, span)) {
            auto& dest = mask.pixels[mask.index(x, y)];
            auto coverage = static_cast<float>(value);
            if (layer.masked()) {
              coverage *= layer.coverage(x, y);
            }
            dest = std::max(dest, coverage);
            ++x;
          }
        });
      };
      if (!stroke_style) {
        return scan(lines);
      }
      auto outline = detail::stroke_outline(lines, *stroke_style, scale_, limits_);
      if (!outline) {
        return outline.error();
      }
      return scan(outline.value());
    };
    if (cmd.glyphs) {
      const auto& run = *cmd.glyphs;
      for (const auto& glyph : run.glyphs) {
        if (outside(detail::glyph_ink_bounds(run, glyph),
                    stroke_style ? detail::stroke_padding(*stroke_style, scale_) : 0)) {
          continue;
        }
        auto paths = glyphs_.paths(run, glyph);
        if (!paths) {
          return paths.error();
        }
        const auto& [contours, centerlines] = paths.value();
        auto status = collect(centerlines.empty() ? contours : centerlines);
        if (!status) {
          return status.error();
        }
      }
    } else {
      auto lines = detail::flatten(cmd.path, scale_, limits_);
      if (!lines) {
        return lines.error();
      }
      auto status = collect(lines.value());
      if (!status) {
        return status.error();
      }
    }
    layer.clips.push_back(std::move(mask));
    return {};
  }

  Result<void> paint(const PopClip&) {
    layers_.back().clips.pop_back();
    return {};
  }

  Result<void> paint(const PushSoftMask& cmd) {
    // Reuse the absolute device window, crossing budget and glyph cache.
    // Each worker holds only its strip, including for nested masks.
    if (auto status = detail::reserve_samples(work_.shading_samples, count_); !status) {
      return status.error();
    }
    const auto& levels = *levels_.masks.at(cmd.mask_list.get());
    const Window band{left_, top_, left_ + width_, bottom_};
    SoftwareRasterizer child(band, levels, top_, bottom_, opts_, limits_, work_, glyphs_);
    if (!cmd.bbox.empty()) {
      child.layers_.front().base = band.crop(cmd.bbox, scale_);
    }
    const bool alpha = cmd.kind == SoftMaskKind::Alpha;
    auto status = child.replay(*cmd.mask_list, alpha ? Pixel{} : Pixel::from(cmd.backdrop));
    if (!status) {
      return status;
    }
    auto& mask = layers_.back().soft_mask;
    mask.resize(count_);
    float previous = -1, mapped = 0;
    for (std::size_t i = 0; i < count_; ++i) {
      const auto pixel = child.layers_.front().pixels[i];
      const auto value = alpha ? pixel.a : detail::luminosity(pixel.straight());
      if (!cmd.transfer) {
        mask[i] = value;
        continue;
      }
      if (value != previous) {
        auto result = cmd.transfer->evaluate({value});
        if (!result) {
          return result.error();
        }
        previous = value;
        mapped = static_cast<float>(std::clamp(result.value().front(), 0., 1.));
      }
      mask[i] = mapped;
    }
    return {};
  }

  Result<void> paint(const PopSoftMask&) {
    Mask{}.swap(layers_.back().soft_mask);
    return {};
  }

  Result<void> paint(const PushGroup& cmd) {
    if (!std::isfinite(cmd.alpha) || !std::isfinite(cmd.bbox.width()) ||
        !std::isfinite(cmd.bbox.height())) {
      return invalid("Invalid transparency group");
    }
    const auto track_shape = layers_.back().group.knockout || !layers_.back().shape.empty();
    const auto parent = layers_.back().clip_window();
    auto& layer = layers_.emplace_back();
    layer.group = cmd;
    layer.base = cmd.bbox.empty() ? parent : parent.crop(cmd.bbox, scale_);
    layer.clips.reserve(levels_.depth);
    if (layer.base.empty()) {
      return {};
    }
    layer.pixels.resize(count_);
    if (track_shape) {
      layer.shape.resize(count_);
    }
    return {};
  }

  Result<void> paint(const PopGroup&) {
    auto layer = std::move(layers_.back());
    layers_.pop_back();
    const auto& group = layer.group;
    const auto alpha = std::clamp(group.alpha, 0.F, 1.F);
    // Form commands carry a precise transformed clip inside the group.
    // The enclosing bbox only restricts which pixels need compositing.
    const auto w = layer.base;
    for (auto y = w.top; y < w.bottom; ++y) {
      for (auto x = w.left; x < w.right; ++x) {
        const auto i = index(x, y);
        const auto src = layer.pixels[i];
        const auto shape = layer.shape.empty() ? 1.F : layer.shape[i];
        if (src.a > 0 || (!layer.shape.empty() && shape > 0)) {
          composite(x, y, src * alpha, 1, group.blend_mode, shape);
        }
      }
    }
    return {};
  }

  Result<void> paint(const DrawShading& cmd) {
    const auto window = layers_.back().clip_window();
    if (window.empty()) {
      return {};
    }
    if (!finite(cmd.transform)) {
      return invalid("Invalid shading transform");
    }
    const auto inverse = cmd.transform.invert();
    if (!inverse) {
      return {};  // A collapsed transformation paints no area.
    }
    if (const auto* mesh = std::get_if<MeshShading>(&cmd.shading)) {
      if (window.area() > limits_.max_decompressed_bytes / sizeof(RgbaColor)) {
        return Error{ErrorCode::DecompressionLimitExceeded, 0, "Mesh band exceeds byte limit"};
      }
      auto samples = levels_.meshes.sample(cmd, *mesh, scale_, window, work_.shading_samples);
      if (!samples) {
        return samples.error();
      }
      std::size_t i = 0;
      for (auto y = window.top; y < window.bottom; ++y) {
        for (auto x = window.left; x < window.right; ++x) {
          const auto color = samples.value()[i++];
          if (color.a >= 0) {
            composite(x, y, Pixel::from(color), 1);
          }
        }
      }
      return {};
    }
    if (const auto* fn = std::get_if<FunctionShading>(&cmd.shading)) {
      if (!valid(fn->domain) || fn->domain.empty() || !finite(fn->matrix)) {
        return invalid("Invalid function shading");
      }
      const auto matrix = Matrix3x2::multiply(fn->matrix, cmd.transform);
      const auto local = matrix.invert();
      if (!local) {
        return {};
      }
      const auto bounds = matrix.transform_rect(fn->domain);
      if (!valid(bounds)) {
        return invalid("Invalid transformed function domain");
      }
      const auto w = fn->color.background ? window : window.crop(bounds, scale_);
      if (auto status = detail::reserve_samples(work_.shading_samples, w.area()); !status) {
        return status.error();
      }
      for (auto y = w.top; y < w.bottom; ++y) {
        for (auto x = w.left; x < w.right; ++x) {
          const auto p = local->transform_point((x + .5) / scale_, (y + .5) / scale_);
          if (fn->domain.contains(p)) {
            auto sample = detail::shading_color(fn->color, std::array{p.x, p.y});
            if (!sample) {
              return sample.error();
            }
            composite(x, y, Pixel::from(sample.value()), 1);
          } else if (fn->color.background) {
            composite(x, y, Pixel::from(*fn->color.background), 1);
          }
        }
      }
      return {};
    }
    const auto* axial = std::get_if<AxialShading>(&cmd.shading);
    const auto gradient =
        axial ? detail::Gradient(*axial) : detail::Gradient(std::get<RadialShading>(cmd.shading));
    if (!gradient.valid()) {
      return invalid("Invalid gradient geometry or stops");
    }
    if (!gradient.intersects(inverse->transform_rect(window.points(scale_)))) {
      return {};
    }
    for (auto y = window.top; y < window.bottom; ++y) {
      const double py = (y + .5) / scale_;
      for (auto x = window.left; x < window.right; ++x) {
        if (!layers_.back().masked() || layers_.back().coverage(x, y) > 0) {
          const auto p = inverse->transform_point((x + .5) / scale_, py);
          if (auto sample = gradient.sample(p)) {
            composite(x, y, *sample, 1);
          }
        }
      }
    }
    return {};
  }

  bool upright(const Matrix3x2& m, const Matrix3x2& inverse) const {
    return m.b == 0 && m.c == 0 && std::isfinite(inverse.a / scale_) &&
           std::isfinite(inverse.d / scale_);
  }

  bool blit(const detail::ImageSampler& sampler, const Matrix3x2& inverse, Rect box, float opacity,
            std::uint8_t* output = nullptr) {
    auto& layer = layers_.back();
    auto w = layer.clip_window();
    const auto edge = detail::intersect_rectangle(w, box, scale_, aa_, false);
    if (w.empty() || (output && w.area() != count_)) {
      return false;
    }
    const auto size = w.right - w.left;
    columns_.resize(size);
    row_.resize(size);
    sampler.columns(columns_, w.left, inverse, scale_);
    const bool simple = layer.simple();
    for (auto y = w.top; y < w.bottom; ++y) {
      const auto v = inverse.d * ((y + .5) / scale_) + inverse.f;
      sampler.sample_row(row_, columns_, v);
      const auto dy = edge.vertical(w, y);
      if (simple) {
        row_.front() = row_.front() * edge.left;
        row_.back() = row_.back() * edge.right;
        if (output) {
          for (auto pixel : row_) {
            const auto src = pixel * (opacity * dy);
            store_pixel(output, src + paper_ * (1 - src.a));
            output += 4;
          }
          continue;
        }
        auto* dst = layer.pixels.data() + index(w.left, y);
        for (std::size_t i = 0; i < size; ++i) {
          const auto src = row_[i] * (opacity * dy);
          dst[i] = src + dst[i] * (1 - src.a);
        }
      } else {
        for (auto x = w.left; x < w.right; ++x) {
          composite(x, y, row_[x - w.left] * opacity, dy * edge.horizontal(w, x));
        }
      }
    }
    return true;
  }

  Result<void> paint(const DrawImage& cmd) {
    const auto w = layers_.back().clip_window();
    if (w.empty()) {
      return {};
    }
    const auto& m = cmd.transform;
    const auto box = m.transform_rect({0, 0, 1, 1});
    if (outside(box)) {
      return {};
    }
    const auto it = levels_.samplers.find(&cmd);
    if (it == levels_.samplers.end()) {
      return {};  // Singular or entirely outside the prepared window.
    }
    const auto& sampler = it->second;
    const auto inverse = m.invert();
    const auto opacity = std::clamp(cmd.alpha, 0.F, 1.F);
    if (upright(m, *inverse)) {
      blit(sampler, *inverse, box, opacity);
      return {};
    }
    const Polylines quad{{{m.transform_point(0, 0), m.transform_point(1, 0),
                           m.transform_point(1, 1), m.transform_point(0, 1)},
                          true}};
    return scan_.scan(quad, FillRule::NonZero, [&](auto y, auto x, std::span<const double> span) {
      for (auto coverage : w.trim(y, x, span)) {
        if (coverage > 0) {
          const auto uv = inverse->transform_point((x + .5) / scale_, (y + .5) / scale_);
          if (std::isfinite(uv.x) && std::isfinite(uv.y)) {
            composite(x, y, sampler.sample(uv) * opacity, static_cast<float>(coverage));
          }
        }
        ++x;
      }
    });
  }

  void blit(const detail::GlyphMaskView& mask, Pixel ink) {
    auto& layer = layers_.back();
    const auto w = layer.clip_window();
    const auto left = std::max<std::int64_t>(w.left, mask.left);
    const auto top = std::max<std::int64_t>(w.top, mask.top);
    const auto right = std::min<std::int64_t>(w.right, mask.left + mask.width);
    const auto bottom = std::min<std::int64_t>(w.bottom, mask.top + mask.height);
    if (left >= right || top >= bottom) {
      return;
    }
    const bool simple = layer.simple();
    for (auto y = static_cast<std::uint32_t>(top); y < bottom; ++y) {
      const auto* alpha = mask.pixels.data() + (y - mask.top) * mask.width + (left - mask.left);
      auto i = index(static_cast<std::uint32_t>(left), y);
      for (auto x = static_cast<std::uint32_t>(left); x < right; ++x, ++i) {
        const auto byte = *alpha++;
        if (byte == 0) {
          continue;
        }
        if (!simple) {
          composite(x, y, ink, byte / 255.F);
        } else if (byte == 255 && ink.a == 1) {
          layer.pixels[i] = ink;
        } else {
          const auto src = ink * (byte / 255.F);
          layer.pixels[i] = src + layer.pixels[i] * (1 - src.a);
        }
      }
    }
  }

  Result<void> paint(const DrawGlyphRun& run) {
    if (layers_.back().clip_window().empty()) {
      return {};
    }
    if (!finite(run.text_matrix) || !std::isfinite(run.font_size) || run.render_mode < 0 ||
        run.render_mode > 7) {
      return invalid("Invalid glyph run");
    }
    if (run.glyphs.size() > limits_.max_container_elements) {
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many raster glyphs"};
    }
    if (run.render_mode == 3 || run.font_size == 0) {
      return {};
    }
    const int mode = run.render_mode & 3;
    const bool fill = mode == 0 || mode == 2;
    const bool clip = run.render_mode >= 4;
    if (clip && text_clip_.pixels.empty()) {
      // Text clipping takes effect at ET, across runs and any intervening
      // blend groups. Collect the glyph interiors regardless of paint mode.
      text_clip_.window = layers_.front().base.intersect(levels_.text_bounds[text_index_]);
      text_clip_.pixels.resize(text_clip_.window.area());
    }
    const double pad = mode == 1 || mode == 2 ? detail::stroke_padding(run.stroke_style, scale_)
                       : run.render_mode == 0 ? .125 / scale_
                                              : 0;
    for (const auto& glyph : run.glyphs) {
      if (outside(detail::glyph_ink_bounds(run, glyph), pad)) {
        continue;
      }
      if (run.render_mode == 0) {
        auto mask = glyphs_.mask(run, glyph);
        if (!mask) {
          return mask.error();
        }
        if (mask.value()) {
          blit(*mask.value(), Pixel::from(run.fill));
          continue;
        }
      }
      auto paths = glyphs_.paths(run, glyph);
      if (!paths) {
        return paths.error();
      }
      const auto& [contours, centerlines] = paths.value();
      if (fill || clip) {
        auto status = solid(contours, FillRule::NonZero, run.fill, fill, clip);
        if (!status) {
          return status.error();
        }
      }
      if (mode == 1 || mode == 2) {
        auto status =
            stroke(centerlines.empty() ? contours : centerlines, run.stroke_style, run.stroke);
        if (!status) {
          return status.error();
        }
      }
    }
    return {};
  }
};

Result<Window> pixel_window(const DisplayList& list, const RasterOptions& opts) {
  if (!(std::isfinite(list.width) && list.width > 0 && std::isfinite(list.height) &&
        list.height > 0 && std::isfinite(opts.dpi) && opts.dpi / 72 > 0)) {
    return invalid("Raster dimensions and DPI must be finite and positive");
  }
  // Multiply before dividing so integral sizes stay exact at common DPIs.
  const auto w = std::ceil(list.width * opts.dpi / 72);
  const auto h = std::ceil(list.height * opts.dpi / 72);
  constexpr auto max = std::numeric_limits<std::uint32_t>::max();
  if (w < 1 || h < 1 || w > max || h > max) {
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "Device coordinates out of range"};
  }
  Window window{0, 0, static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h)};
  if (opts.region_pt) {
    const auto r = *opts.region_pt;
    if (!std::isfinite(r.x0) || !std::isfinite(r.x1) || !std::isfinite(r.y0) ||
        !std::isfinite(r.y1) || !r.intersects({0, 0, list.width, list.height})) {
      return invalid("Invalid or empty raster region");
    }
    const auto edge = [&](double pt, double limit, bool upper) {
      const double px = std::clamp(pt * opts.dpi / 72, 0., limit);
      // A returned covered_pt can be reused without a one-pixel drift from
      // floating-point division. Preserve outward rounding for other inputs.
      const double nearest = std::round(px);
      if (pt == nearest / (opts.dpi / 72)) {
        return static_cast<std::uint32_t>(nearest);
      }
      return static_cast<std::uint32_t>(upper ? std::ceil(px) : std::floor(px));
    };
    window = {edge(r.x0, w, false), edge(r.y0, h, false), edge(r.x1, w, true), edge(r.y1, h, true)};
  }
  if (window.right <= window.left || window.bottom <= window.top ||
      window.right - window.left > opts.max_dimension ||
      window.bottom - window.top > opts.max_dimension) {
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "Raster dimension limit exceeded"};
  }
  return window;
}

Result<Pixmap> render_list(const DisplayList& list, const RasterOptions& opts,
                           const SecurityLimits& limits, Window window) {
  const auto width = window.right - window.left;
  const auto height = window.bottom - window.top;
  if (width > std::min(opts.max_pixels, limits.max_decompressed_bytes / 4) / height) {
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "Raster pixel limit exceeded"};
  }
  unsigned requested = 1;
#ifndef __EMSCRIPTEN__
  constexpr unsigned max_workers = 8;
  if (height >= 256 && window.area() >= 262144 && opts.max_threads != 1) {
    requested = std::min({std::max(1U, std::thread::hardware_concurrency()), max_workers,
                          opts.max_threads ? opts.max_threads : max_workers});
  }
#endif
  const auto rows = band_height(list, width, limits, opts.region_pt.has_value(), requested);
  if (!rows) {
    return rows.error();
  }
  const double scale = opts.dpi / 72;
  auto remaining = limits.max_decompressed_bytes;
  auto triangles_left = limits.max_mesh_triangles;
  const auto levels = prepare(list, window, scale, limits, rows.value().depth,
                              opts.enable_antialiasing, remaining, triangles_left);
  if (!levels) {
    return levels.error();
  }
  Pixmap image{width, height, {}};
  image.rgba.resize(window.area() * 4);
  RasterWork work;
  const auto workers = rows.value().workers;
  const auto band_rows = rows.value().rows;
  const auto boundary = [&](unsigned i) {
    return window.top +
           static_cast<std::uint32_t>(static_cast<std::uint64_t>(height) * i / workers);
  };
  const auto strip = [&](unsigned i) -> Result<void> {
    detail::GlyphCache glyphs(scale, opts.enable_antialiasing, limits, work.crossings);
    const auto end = boundary(i + 1);
    for (auto top = boundary(i); top < end;) {
      const auto bottom =
          top + static_cast<std::uint32_t>(std::min<std::size_t>(end - top, band_rows));
      SoftwareRasterizer raster(window, levels.value(), top, bottom, opts, limits, work, glyphs);
      auto status = raster.render(list, image);
      if (!status) {
        return status;
      }
      top = bottom;
    }
    return {};
  };
#ifndef __EMSCRIPTEN__
  if (workers > 1) {
    std::array<Result<void>, max_workers> results;
    std::array<std::exception_ptr, max_workers> exceptions{};
    const auto run = [&](unsigned i) {
      try {
        results[i] = strip(i);
      } catch (...) {
        exceptions[i] = std::current_exception();
      }
    };
    // A scoped pool keeps the caller productive and leaves no background
    // threads in clients that unload the library. If thread creation fails,
    // execute the unclaimed strips on the caller.
    std::array<std::thread, max_workers - 1> pool;
    unsigned next = 1;
    try {
      for (; next < workers; ++next) {
        pool[next - 1] = std::thread(run, next);
      }
    } catch (const std::exception&) {
      // Includes a failed allocation for the new thread's start routine.
    }
    run(0);
    for (unsigned i = next; i < workers; ++i) {
      run(i);
    }
    for (unsigned i = 1; i < next; ++i) {
      pool[i - 1].join();
    }
    for (unsigned i = 0; i < workers; ++i) {
      if (exceptions[i]) {
        std::rethrow_exception(exceptions[i]);
      }
      if (!results[i]) {
        return results[i].error();
      }
    }
    return image;
  }
#endif
  auto status = strip(0);
  if (!status) {
    return status.error();
  }
  return image;
}

}  // namespace

Result<Pixmap> rasterize(const DisplayList& list, const RasterOptions& opts) {
  return rasterize(list, opts, {});
}

Result<Pixmap> rasterize(const DisplayList& list, const RasterOptions& opts,
                         const SecurityLimits& limits) {
  auto window = pixel_window(list, opts);
  if (!window) {
    return window.error();
  }
  return render_list(list, opts, limits, window.value());
}

Result<TileResult> rasterize_region(const DisplayList& list, int dpi, Rect region_pt,
                                    const RasterOptions& opts, const SecurityLimits& limits) {
  auto cropped = opts;
  cropped.dpi = dpi;
  cropped.region_pt = region_pt;
  auto window = pixel_window(list, cropped);
  if (!window) {
    return window.error();
  }
  auto image = render_list(list, cropped, limits, window.value());
  if (!image) {
    return image.error();
  }
  return TileResult{std::move(image).value(), window.value().points(cropped.dpi / 72), dpi};
}

Result<Pixmap> render_page_pixmap(const doc::Document& doc, std::size_t page_index,
                                  const RasterOptions& opts, ResourceCache* cache) {
  auto list = build_display_list(doc, page_index, {}, cache);
  if (!list) {
    return list.error();
  }
  return rasterize(list.value(), opts, doc.limits());
}

Result<std::vector<std::byte>> render_page_png(const doc::Document& doc, std::size_t page_index,
                                               const RasterOptions& opts, ResourceCache* cache) {
  auto image = render_page_pixmap(doc, page_index, opts, cache);
  if (!image) {
    return image.error();
  }
  return encode_png(image.value());
}

}  // namespace vellum::render
