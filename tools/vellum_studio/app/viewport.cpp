#include "viewport.hpp"

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <utility>

#include "studio_controller.hpp"
#include "texture.hpp"

namespace vellum::studio {
namespace {

using content::Point;
using content::Rect;

constexpr auto red = IM_COL32(219, 40, 58, 255);
constexpr auto blue = IM_COL32(23, 114, 235, 255);

bool near_handle(ImVec2 p, float radius) {
  const auto mouse = ImGui::GetMousePos();
  return std::abs(mouse.x - p.x) <= radius && std::abs(mouse.y - p.y) <= radius;
}

void draw_handle(ImDrawList& draw, ImVec2 p, float radius) {
  draw.AddCircleFilled(p, radius, near_handle(p, radius) ? IM_COL32(157, 14, 39, 255) : red);
  const float d = radius * 0.4f;
  draw.AddLine({p.x - d, p.y - d}, {p.x + d, p.y + d}, IM_COL32_WHITE, 1.8f);
  draw.AddLine({p.x + d, p.y - d}, {p.x - d, p.y + d}, IM_COL32_WHITE, 1.8f);
}

void draw_crosshair(ImDrawList& draw) {
  ImGui::SetMouseCursor(ImGuiMouseCursor_None);
  const auto p = ImGui::GetMousePos();
  const float d = ImGui::GetFontSize() * 0.6f;
  for (const auto color : {IM_COL32_WHITE, red}) {
    const float thickness = color == red ? 1.5f : 3.5f;
    draw.AddLine({p.x - d, p.y}, {p.x + d, p.y}, color, thickness);
    draw.AddLine({p.x, p.y - d}, {p.x, p.y + d}, color, thickness);
  }
}

void draw_target(ImDrawList& draw, Point point) {
  ImGui::SetMouseCursor(ImGuiMouseCursor_None);
  const float s = ImGui::GetStyle().FontScaleDpi;
  const auto p = ImGui::GetMousePos();
  for (const auto color : {IM_COL32_WHITE, blue}) {
    const float stroke = (color == blue ? 1.6f : 4.0f) * s;
    draw.AddCircle(p, 9 * s, color, 32, stroke);
    for (float d : {-s, s}) {
      draw.AddLine({p.x + d * 4, p.y}, {p.x + d * 17, p.y}, color, stroke);
      draw.AddLine({p.x, p.y + d * 4}, {p.x, p.y + d * 17}, color, stroke);
    }
  }
  draw.AddCircleFilled(p, 2 * s, blue);
  char label[96]{};
  std::snprintf(label, sizeof(label), "X  %.2f    Y  %.2f", point.x, point.y);
  const auto text = ImGui::CalcTextSize(label);
  const auto limit = draw.GetClipRectMax();
  const float w = text.x + 20 * s, h = text.y + 12 * s;
  const float x = p.x + w + 18 * s < limit.x ? p.x + 16 * s : p.x - w - 16 * s;
  const float y = p.y + h + 18 * s < limit.y ? p.y + 16 * s : p.y - h - 16 * s;
  draw.AddRectFilled({x, y}, {x + w, y + h}, IM_COL32(13, 48, 94, 245), 5 * s);
  draw.AddText({x + 10 * s, y + 6 * s}, IM_COL32_WHITE, label);
}

}  // namespace

// Pages, search hits, text glyphs and redactions all share the rotated crop box's top-left
// coordinate system. The only conversion to screen pixels happens here.
struct Viewport::Canvas {
  std::size_t index;
  Rect paper;
  Point center;
  ImVec2 midpoint;
  double scale;
  ImDrawList& draw;

  ImVec2 screen(double x, double y) const {
    return {midpoint.x + static_cast<float>((x - center.x) * scale),
            midpoint.y + static_cast<float>((y - center.y) * scale)};
  }

  Point visual(ImVec2 point) const {
    return {center.x + (point.x - midpoint.x) / scale, center.y + (point.y - midpoint.y) / scale};
  }

  void page(TextureCache::View image, int dpi) const {
    const auto a = screen(0, 0);
    const auto b = screen(paper.x1, paper.y1);
    for (float units : {8.0f, 4.0f, 2.0f}) {
      const float d = units * static_cast<float>(std::min(scale, 1.5));
      draw.AddRectFilled({a.x - d, a.y - d * 0.5f}, {b.x + d, b.y + d * 1.5f},
                         IM_COL32(0, 0, 0, 17), d);
    }
    if (!image) {
      draw.AddRectFilled(a, b, IM_COL32_WHITE);
      const auto center_pt = screen(paper.width() / 2, paper.height() / 2);
      const auto spacing = ImGui::GetFontSize() * 0.45f;
      for (float i : {-1.0f, 0.0f, 1.0f}) {
        draw.AddCircleFilled({center_pt.x + i * spacing, center_pt.y}, spacing * 0.25f,
                             IM_COL32(150, 160, 175, 200));
      }
      return;
    }
    // Vellum rounds raster dimensions up. Trim fractional edges for precise
    // overlays, but stretch a temporary thumbnail across the whole sheet.
    if (!dpi) {
      draw.AddImage(image.id, a, b);
      return;
    }
    const ImVec2 uv{static_cast<float>(paper.width() * dpi / 72 / image.width),
                    static_cast<float>(paper.height() * dpi / 72 / image.height)};
    draw.AddImage(image.id, a, b, {0, 0}, uv);
  }

  void tile(const TextureCache::Tile& image) const {
    // The outermost pixel can extend past the paper. Keep its fractional UV,
    // just as for the base texture, using the rasterizer's exact pixel window.
    const auto box = image.covered_pt;
    const auto x1 = std::min(box.x1, paper.x1);
    const auto y1 = std::min(box.y1, paper.y1);
    const ImVec2 uv{static_cast<float>((x1 - box.x0) / box.width()),
                    static_cast<float>((y1 - box.y0) / box.height())};
    draw.AddImage(image.texture.id(), screen(box.x0, box.y0), screen(x1, y1), {0, 0}, uv);
  }

  void highlight(Rect box, ImU32 fill, ImU32 border = 0) const {
    const auto a = screen(box.x0, box.y0);
    const auto b = screen(box.x1, box.y1);
    if (ImGui::IsRectVisible(a, b)) {
      draw.AddRectFilled(a, b, fill);
      if (border) {
        draw.AddRect(a, b, border, 1.0f, 1.5f);
      }
    }
  }

  ImVec2 corner(Rect box, int handle_index) const {
    return screen(handle_index & 1 ? box.x1 : box.x0, handle_index & 2 ? box.y1 : box.y0);
  }

  Rect selection_box(Rect r, Tool tool) const {
    if (tool == Tool::Paragraph) {
      const double pad = 3 * ImGui::GetStyle().FontScaleDpi / scale;
      return {r.x0 - pad, r.y0 - pad, r.x1 + pad, r.y1 + pad};
    }
    return r;
  }

  int handle(Rect box) const {
    for (int i = 0; i < 4; ++i)
      if (near_handle(corner(box, i), ImGui::GetFontSize() * 0.4f))
        return i;
    return -1;
  }

  void outline(Rect box, bool handles, bool link = false) const {
    if (box.empty())
      return;
    const float dpi = ImGui::GetStyle().FontScaleDpi;
    const float r = 3.5f * dpi;
    const auto start = corner(box, 0), end = corner(box, 3);
    if (link) {
      dashed(start, end, IM_COL32(255, 255, 255, 210), 3 * dpi);
      dashed(start, end, blue, 1.6f * dpi);
    } else {
      draw.AddRect(start, end, IM_COL32(255, 255, 255, 210), 1, 3 * dpi);
      draw.AddRect(start, end, blue, 1, 1.6f * dpi);
    }
    if (!handles)
      return;
    for (int i = 0; i < 4; ++i) {
      const auto p = corner(box, i);
      const ImVec2 a{p.x - r, p.y - r}, b{p.x + r, p.y + r};
      draw.AddRectFilled(a, b, IM_COL32_WHITE, dpi);
      draw.AddRect(a, b, blue, dpi, 1.6f * dpi);
    }
  }

  void dashed(ImVec2 a, ImVec2 b, ImU32 color, float thickness) const {
    if (!ImGui::IsRectVisible(a, b))
      return;
    const float dash = ImGui::GetFontSize() * 0.4f;
    const auto lo = draw.GetClipRectMin();
    const auto hi = draw.GetClipRectMax();
    for (float x = std::max(lo.x, a.x); x < std::min(hi.x, b.x); x += dash * 1.6f) {
      const float end = std::min(x + dash, b.x);
      draw.AddLine({x, a.y}, {end, a.y}, color, thickness);
      draw.AddLine({x, b.y}, {end, b.y}, color, thickness);
    }
    for (float y = std::max(lo.y, a.y); y < std::min(hi.y, b.y); y += dash * 1.6f) {
      const float end = std::min(y + dash, b.y);
      draw.AddLine({a.x, y}, {a.x, end}, color, thickness);
      draw.AddLine({b.x, y}, {b.x, end}, color, thickness);
    }
  }

  void redaction(Rect box, bool pending) const {
    const auto a = screen(box.x0, box.y0);
    const auto b = screen(box.x1, box.y1);
    if (!ImGui::IsRectVisible(a, b))
      return;
    draw.AddRectFilled(a, b, IM_COL32(239, 42, 59, pending ? 90 : 54));
    dashed(a, b, red, 2);
    if (pending) {
      draw_handle(draw, {b.x, a.y}, ImGui::GetFontSize() * 0.58f);
    }
  }
};

void Viewport::zoom_by(StudioController& controller, double factor) {
  controller.set_zoom(zoom_ * factor);
  zoom_ = controller.zoom();
}

void Viewport::clear_selection() {
  selection_.clear();
  highlights_.clear();
  stroke_.clear();
  quads_.clear();
  marquee_ = {};
}

void Viewport::begin_drag(StudioController& controller, const Canvas& canvas, Editor& editor,
                          Status& status, Point point) {
  const auto tool = editor.tool;
  const bool clicked = ImGui::IsItemClicked();
  const bool middle = ImGui::IsItemClicked(ImGuiMouseButton_Middle);
  if (editor.picking() && !middle && canvas.paper.contains(point)) {
    draw_target(canvas.draw, point);
    if (clicked)
      editor.finish_pick(controller, status, point);
    return;
  }
  const auto& boxes = controller.pending_redactions();
  for (std::size_t i = boxes.size(); i > 0 && !middle; --i) {
    const auto& box = boxes[i - 1];
    if (box.page_index == page_ &&
        near_handle(canvas.screen(box.area.x1, box.area.y0), ImGui::GetFontSize() * 0.58f)) {
      ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
      if (clicked && controller.remove_pending_redaction(i - 1)) {
        status.set("status.unstaged");
      }
      return;
    }
  }
  const bool pick = tool == Tool::Select || tool == Tool::EditObject || tool == Tool::Paragraph ||
                    tool == Tool::Link;
  const int corner =
      pick && editor.can_edit() ? canvas.handle(canvas.selection_box(editor.bounds(), tool)) : -1;
  if (middle || tool == Tool::Pan || (!canvas.paper.contains(point) && corner < 0)) {
    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    if (middle || clicked)
      drag_ = middle ? Drag::MiddlePan : Drag::Pan;
  } else {
    if (corner >= 0)
      ImGui::SetMouseCursor(corner == 0 || corner == 3 ? ImGuiMouseCursor_ResizeNWSE
                                                       : ImGuiMouseCursor_ResizeNESW);
    else if (tool == Tool::Redact && !clicked)
      draw_crosshair(canvas.draw);
    else if (tool == Tool::Select || tool == Tool::TextBox)
      ImGui::SetMouseCursor(ImGuiMouseCursor_TextInput);
    else if (pick && editor.selected() && editor.bounds().contains(point))
      ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
    if (clicked && editor.apply(controller, status)) {
      clear_selection();
      start_ = point;
      if (corner >= 0) {
        original_ = editor.bounds();
        handle_ = corner;
        drag_ = Drag::Resize;
      } else if (pick) {
        const auto hit = editor.hit(controller, point, &status,
                                    4 * ImGui::GetStyle().FontScaleDpi / canvas.scale);
        if (page_ != controller.current_page() || editor.navigation || editor.external_url)
          return;
        if (hit) {
          if (tool == Tool::Link)
            editor.activate(Tool::EditObject);
          editor.select(controller, *hit);
          if (editor.can_edit()) {
            original_ = editor.bounds();
            drag_ = Drag::Move;
          }
        } else {
          editor.deselect();
          if (tool == Tool::Select)
            drag_ = Drag::Select;
          else if (tool == Tool::Link)
            drag_ = Drag::Link;
        }
      } else if (tool == Tool::Comment) {
        const double side = std::min({26., canvas.paper.width(), canvas.paper.height()});
        const double left = std::min(point.x, canvas.paper.x1 - side);
        const double top = std::min(point.y, canvas.paper.y1 - side);
        editor.add(controller, {.subtype = "Text", .rect = {left, top, left + side, top + side}},
                   status);
      } else if (tool == Tool::Ink) {
        stroke_.push_back({point.x, point.y});
        drag_ = Drag::Ink;
      } else if (tool == Tool::Highlight)
        drag_ = Drag::Markup;
      else if (tool == Tool::TextBox)
        drag_ = Drag::Box;
      else
        drag_ = Drag::Redact;
    }
  }
}

void Viewport::transform_drag(StudioController& controller, const Canvas& canvas, Editor& editor,
                              Status& status, Point point, bool release) {
  const auto [x, y] = point;
  auto preview = original_;
  const bool move = drag_ == Drag::Move;
  ImGui::SetMouseCursor(move ? ImGuiMouseCursor_ResizeAll
                             : (handle_ == 0 || handle_ == 3 ? ImGuiMouseCursor_ResizeNWSE
                                                             : ImGuiMouseCursor_ResizeNESW));
  if (ImGui::IsMouseDragging(ImGuiMouseButton_Left, 2.f) ||
      (release && std::hypot(point.x - start_.x, point.y - start_.y) * canvas.scale >= 2)) {
    const double dx = x - start_.x, dy = y - start_.y;
    if (move) {
      preview = {original_.x0 + dx, original_.y0 + dy, original_.x1 + dx, original_.y1 + dy};
    } else {
      const bool right = (handle_ & 1) != 0, bottom = (handle_ & 2) != 0;
      auto w = std::max(2., original_.width() + (right ? dx : -dx));
      auto h = std::max(2., original_.height() + (bottom ? dy : -dy));
      if (editor.selected() && editor.selected()->kind == Element::Text && !original_.empty()) {
        // A font size is a uniform scale. Project the drag onto the diagonal.
        const auto ow = original_.width(), oh = original_.height();
        const double factor = std::max(2. / oh, (w * ow + h * oh) / (ow * ow + oh * oh));
        w = ow * factor;
        h = oh * factor;
      }
      if (right)
        preview.x1 = preview.x0 + w;
      else
        preview.x0 = preview.x1 - w;
      if (bottom)
        preview.y1 = preview.y0 + h;
      else
        preview.y0 = preview.y1 - h;
    }
    canvas.highlight(preview, IM_COL32(23, 114, 235, 25));
  }
  canvas.outline(canvas.selection_box(preview, editor.tool), true, editor.selected_link());
  if (release && preview != original_)
    editor.transform(controller, preview, status);
}

void Viewport::record_ink(StudioController& controller, const Canvas& canvas, Editor& editor,
                          Status& status, Point point, bool release) {
  const auto [x, y] = point;
  const auto& style = editor.style();
  const auto ink =
      ImGui::GetColorU32({style.color[0], style.color[1], style.color[2], style.opacity});
  const float width = std::max(1.f, static_cast<float>(style.width * canvas.scale));
  const auto last = stroke_.back();
  const auto step = std::hypot(last[0] - x, last[1] - y) * canvas.scale;
  if ((step >= 1 || (release && step > 0)) &&
      stroke_.size() < controller.document()->limits().max_container_elements / 2) {
    // Suppress subpixel jitter on freehand segments without moving the
    // first or last sample or rounding off deliberate sharp corners.
    if (stroke_.size() >= 2) {
      const auto& before = stroke_[stroke_.size() - 2];
      const double mx = (before[0] + x) / 2, my = (before[1] + y) / 2;
      if (std::hypot(mx - last[0], my - last[1]) * canvas.scale < 3)
        stroke_.back() = {(last[0] + mx) / 2, (last[1] + my) / 2};
    }
    stroke_.push_back({x, y});
  }
  for (const auto& p : stroke_) canvas.draw.PathLineTo(canvas.screen(p[0], p[1]));
  canvas.draw.PathStroke(ink, width);
  if (release && stroke_.size() > 1) {
    const auto pad = style.width / 2. + 0.5;
    Rect bounds;
    for (const auto& p : stroke_)
      bounds = bounds.union_with({p[0] - pad, p[1] - pad, p[0] + pad, p[1] + pad});
    doc::NewAnnotation item{.subtype = "Ink", .rect = {bounds.x0, bounds.y0, bounds.x1, bounds.y1}};
    item.ink_strokes.push_back(std::move(stroke_));
    editor.add(controller, std::move(item), status);
  }
}

void Viewport::mark_text(StudioController& controller, const Canvas& canvas, Editor& editor,
                         Status& status, Rect box, bool release) {
  const auto& style = editor.style();
  const auto ink =
      ImGui::GetColorU32({style.color[0], style.color[1], style.color[2], style.opacity});
  const float width = std::max(1.f, static_cast<float>(style.width * canvas.scale));
  if (box != marquee_) {
    quads_.clear();
    auto layout = controller.page_layout(page_);
    const Rect sweep{box.x0, box.y0 - 0.5, box.x1, box.y1 + 0.5};
    if (layout) {
      for (const auto& block : layout.value()->blocks) {
        for (const auto& line : block.lines) {
          Rect row;
          for (const auto& word : line.words) {
            if (word.bbox.intersects(sweep))
              row = row.union_with(word.bbox);
          }
          if (!row.empty())
            quads_.push_back(row);
        }
      }
    }
    if (quads_.empty() && !box.empty())
      quads_.push_back(box);
  }
  Rect bounds;
  for (const auto& q : quads_) {
    bounds = bounds.union_with(q);
    if (editor.markup == Markup::Highlight)
      canvas.highlight(q, ink);
    else {
      const double line = editor.markup == Markup::Underline ? q.y1 : (q.y0 + q.y1) / 2;
      canvas.draw.AddLine(canvas.screen(q.x0, line), canvas.screen(q.x1, line), ink, width);
    }
  }
  if (release && !bounds.empty() && std::hypot(box.width(), box.height()) * canvas.scale >= 2) {
    doc::NewAnnotation item{.subtype = editor.markup_type(),
                            .rect = {bounds.x0, bounds.y0, bounds.x1, bounds.y1}};
    for (const auto& q : quads_) item.quad_rects.push_back({q.x0, q.y0, q.x1, q.y1});
    editor.add(controller, std::move(item), status);
  }
}

void Viewport::interact(StudioController& controller, const Canvas& canvas, Editor& editor,
                        Status& status) {
  const auto tool = editor.tool;
  const auto mouse = ImGui::GetMousePos();
  const auto point = canvas.visual(mouse);
  const bool escape = ImGui::IsKeyPressed(ImGuiKey_Escape) && !editor.menu_escape;
  const bool handles = editor.can_edit() && (tool == Tool::Select || tool == Tool::EditObject ||
                                             tool == Tool::Paragraph || tool == Tool::Link);
  if (!ImGui::IsMousePosValid(&mouse) || escape) {
    drag_ = Drag::None;
    if (escape && !ImGui::GetIO().WantTextInput && !editor.dirty())
      editor.deselect();
    clear_selection();
    if (editor.selected())
      canvas.outline(canvas.selection_box(editor.bounds(), tool), handles, editor.selected_link());
    return;
  }
  if (drag_ == Drag::None && ImGui::IsItemHovered())
    begin_drag(controller, canvas, editor, status, point);
  if (editor.selected() && page_ == controller.current_page() && drag_ != Drag::Move &&
      drag_ != Drag::Resize)
    canvas.outline(canvas.selection_box(editor.bounds(), tool), handles, editor.selected_link());
  if (drag_ == Drag::None) {
    return;
  }
  if (drag_ == Drag::Pan || drag_ == Drag::MiddlePan) {
    ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
    if (!ImGui::IsMouseDown(drag_ == Drag::Pan ? ImGuiMouseButton_Left : ImGuiMouseButton_Middle)) {
      drag_ = Drag::None;
    }
    return;
  }

  const double x = std::clamp(point.x, 0.0, canvas.paper.x1);
  const double y = std::clamp(point.y, 0.0, canvas.paper.y1);
  const Rect box{std::min(x, start_.x), std::min(y, start_.y), std::max(x, start_.x),
                 std::max(y, start_.y)};
  const bool release = !ImGui::IsMouseDown(ImGuiMouseButton_Left);
  if (drag_ == Drag::Move || drag_ == Drag::Resize) {
    transform_drag(controller, canvas, editor, status, {x, y}, release);
  } else if (drag_ == Drag::Select) {
    ImGui::SetMouseCursor(ImGuiMouseCursor_TextInput);
    if (box != marquee_)
      selection_ = controller.select_text_in_rect(page_, box, &highlights_);
    canvas.highlight(box, IM_COL32(30, 130, 255, 35), blue);
  } else if (drag_ == Drag::Ink) {
    record_ink(controller, canvas, editor, status, {x, y}, release);
  } else if (drag_ == Drag::Markup) {
    mark_text(controller, canvas, editor, status, box, release);
  } else if (drag_ == Drag::Link) {
    canvas.highlight(box, IM_COL32(23, 114, 235, 25));
    canvas.outline(box, false, true);
    if (release && box.width() * canvas.scale >= 2 && box.height() * canvas.scale >= 2)
      editor.add(controller, {.subtype = "Link", .rect = {box.x0, box.y0, box.x1, box.y1}}, status);
  } else if (drag_ == Drag::Box) {
    auto r = box;
    if (box.width() < 10 || box.height() < 5) {
      const double w = std::min(168., canvas.paper.width()),
                   h = std::min(2.5 * editor.style().size, canvas.paper.height());
      const double left = std::min(start_.x, canvas.paper.width() - w),
                   top = std::min(start_.y, canvas.paper.height() - h);
      r = {left, top, left + w, top + h};
    }
    canvas.highlight(r, IM_COL32(255, 255, 255, 140), blue);
    if (release)
      editor.add(controller,
                 {.subtype = "FreeText", .rect = {r.x0, r.y0, r.x1, r.y1}, .contents = ""}, status);
  } else {
    canvas.redaction(box, false);
    draw_crosshair(canvas.draw);
  }
  marquee_ = box;
  if (release) {
    if (drag_ == Drag::Redact && box.width() * canvas.scale >= 2 &&
        box.height() * canvas.scale >= 2) {
      auto result = controller.add_pending_redaction({.page_index = page_, .area = box});
      if (result)
        status.set("status.staged");
      else
        status.error(result.error());
    } else if (drag_ == Drag::Select && !selection_.empty()) {
      status.set("status.selected");
    }
    drag_ = Drag::None;
  }
}

// An empty visible rectangle is the one-page prefetch. It may warm the
// cache, but never submits draw commands or takes over the status bar.
void Viewport::draw_page(StudioRenderWorker::Frame& frame, TextureCache& textures,
                         const Canvas& canvas, Rect visible, ViewportDpi dpi, Status& status,
                         const UiText& ui) {
  const auto index = canvas.index;
  auto& sheet = sheets_[index];
  if (sheet.base_dpi != dpi.base) {
    sheet.error.clear();
    sheet.base_dpi = dpi.base;
  }
  auto texture = textures.find(revision_, index, dpi.base, false);
  const bool delay = turn_delay_.pending(ImGui::GetTime(), frame.synchronous());
  if (!texture && sheet.error.empty() && !delay && ImGui::GetIO().BackendRendererUserData) {
    const auto rendered = frame.page(index, dpi.base);
    if (!rendered) {
      sheet.error.error(rendered.error());
    } else if (rendered.value().image) {
      texture = textures.upload(revision_, index, dpi.base, false, *rendered.value().image);
      if (!texture && !visible.empty())
        sheet.error.set("status.upload");
    }
  }
  if (visible.empty())
    return;
  if (texture) {
    canvas.page(texture, dpi.base);
    if (index == page_)
      effective_dpi_ = dpi.base;
    if (dpi.tile)
      draw_tile(frame, textures, canvas, visible, dpi.tile, status, sheet);
  } else if (!sheet.error.empty()) {
    const auto start = canvas.screen(visible.x0, visible.y0);
    const auto end = canvas.screen(visible.x1, visible.y1);
    canvas.draw.PushClipRect(start, end, true);
    const float margin = ImGui::GetFontSize();
    canvas.draw.AddText(ImGui::GetFont(), margin, {start.x + margin, start.y + margin},
                        ImGui::GetColorU32(ImGuiCol_Text), sheet.error.render(ui).c_str(), nullptr,
                        std::max(1.f, end.x - start.x - margin * 2));
    canvas.draw.PopClipRect();
    if (index == page_)
      status = sheet.error;
  } else {
    canvas.page(textures.find(revision_, index, 0, true), 0);
  }
}

void Viewport::draw_tile(StudioRenderWorker::Frame& frame, TextureCache& textures,
                         const Canvas& canvas, Rect visible, int dpi, Status& status,
                         Sheet& sheet) {
  const double now = ImGui::GetTime();
  const bool immediate = frame.synchronous();
  if (immediate || dpi != sheet.tile_dpi || visible != sheet.last_visible) {
    sheet.tile_failed = false;
    sheet.last_motion = immediate ? -1 : now;
    sheet.last_visible = visible;
    sheet.tile_dpi = dpi;
  }
  const auto* tile = textures.find_tile(revision_, canvas.index, dpi, visible);
  if (!tile) {
    // Leave the base texture onscreen during continuous zooming and panning.
    if (sheet.tile_failed || now - sheet.last_motion < 0.09) {
      return;
    }
    const double dx = visible.width() * 0.125, dy = visible.height() * 0.125;
    const Rect padded{std::max(0.0, visible.x0 - dx), std::max(0.0, visible.y0 - dy),
                      std::min(canvas.paper.x1, visible.x1 + dx),
                      std::min(canvas.paper.y1, visible.y1 + dy)};
    auto rendered = frame.tile(canvas.index, dpi, padded);
    if (!rendered) {
      sheet.tile_failed = true;
      status.error(rendered.error());
      return;
    }
    const auto& result = rendered.value();
    if (!result.image) {
      return;
    }
    tile =
        textures.upload_tile(revision_, canvas.index, result.dpi, result.covered_pt, *result.image);
    if (!tile) {
      sheet.tile_failed = true;
      status.set("status.upload");
      return;
    }
  }
  canvas.tile(*tile);
  if (canvas.index == page_)
    effective_dpi_ = tile->dpi;
}

bool Viewport::turning(const StudioController& controller) const {
  // The sidebar is drawn before the viewport. Give navigation priority on
  // the very first changed frame as well as during the subsequent delay.
  return revision_ == controller.revision() &&
         (page_ != controller.current_page() || turn_delay_.pending(ImGui::GetTime(), false));
}

// Width and height are the usable canvas at 100%, in visual page points.
// Preserve the top-left point on unspecified axes, even across page sizes.
void Viewport::apply_destination(StudioController& model, const doc::Destination& dest,
                                 double width, double height) {
  using doc::FitMode;
  switch (dest.mode) {
    case FitMode::Fit:
    case FitMode::FitB:
      model.set_zoom_mode(ZoomMode::FitPage);
      break;
    case FitMode::FitH:
    case FitMode::FitBH:
      model.set_zoom_mode(ZoomMode::FitWidth);
      break;
    case FitMode::FitV:
    case FitMode::FitBV:
      model.set_zoom(height / model.page_bounds(dest.page).height());
      break;
    case FitMode::FitR:
      if (dest.left && dest.right && dest.top && dest.bottom && *dest.right > *dest.left &&
          *dest.bottom > *dest.top) {
        model.set_zoom(
            std::min(width / (*dest.right - *dest.left), height / (*dest.bottom - *dest.top)));
      }
      break;
    case FitMode::XYZ:
      if (dest.zoom.value_or(0) <= 0 && model.zoom_mode() != ZoomMode::Custom)
        model.set_zoom(zoom_);
      break;
  }
}

void Viewport::overlays(StudioController& controller, const Canvas& canvas, Editor& editor) {
  const auto index = canvas.index;
  const auto& matches = controller.matches();
  const auto hits = std::ranges::equal_range(matches, index, {}, &SearchMatch::page_index);
  const auto active = controller.match_index();
  for (const auto& hit : hits) {
    const bool current = active < matches.size() && &hit == &matches[active];
    for (const auto& box : hit.highlight_rects) {
      if (current)
        canvas.highlight(box, IM_COL32(255, 132, 14, 141), IM_COL32(241, 104, 0, 255));
      else
        canvas.highlight(box, IM_COL32(255, 201, 28, 104));
    }
  }
  for (const auto& box : controller.pending_redactions())
    if (box.page_index == index)
      canvas.redaction(box.area, true);

  if (editor.tool == Tool::Paragraph && index == page_ && !editor.selected()) {
    for (const auto& para : editor.read_paragraphs(controller)) {
      if (!para.visual_bbox.contains(canvas.visual(ImGui::GetMousePos())))
        continue;
      const auto& r = para.visual_bbox;
      canvas.dashed(canvas.screen(r.x0, r.y0), canvas.screen(r.x1, r.y1),
                    IM_COL32(23, 114, 235, 150), ImGui::GetStyle().FontScaleDpi);
    }
  }
  if (!editor.picking() && (editor.tool == Tool::Link || editor.tool == Tool::EditObject)) {
    // The inspector owns the active page's annotations. Keep only the visible
    // links on adjacent pages, without switching the inspector's selection.
    auto& links = sheets_[index].links;
    if (!links) {
      links.emplace();
      const auto collect = [&](std::span<const doc::AnnotationInfo> rows) {
        for (const auto& item : rows) {
          if (item.subtype == "Link" && !(item.flags & 34U)) {
            const auto& r = item.rect;
            links->emplace_back(item.index, Rect{r.x0, r.y0, r.x1, r.y1});
          }
        }
      };
      if (index == page_)
        collect(editor.read_annotations(controller));
      else if (auto rows = controller.annotations(index))
        collect(rows.value());
    }
    for (const auto& [id, r] : *links) {
      if (index == page_ && editor.selected() == Element{Element::Annotation, id})
        continue;
      canvas.dashed(canvas.screen(r.x0, r.y0), canvas.screen(r.x1, r.y1),
                    IM_COL32(23, 114, 235, 175), ImGui::GetStyle().FontScaleDpi);
    }
  }
}

void Viewport::draw(StudioController& controller, TextureCache& textures, Editor& editor,
                    Status& status, const UiText& ui, StudioRenderWorker::Frame& frame) {
  const auto size = ImGui::GetContentRegionAvail();
  if (size.x <= 0 || size.y <= 0 || !controller.page_count())
    return;
  const auto origin = ImGui::GetCursorScreenPos();
  const ImVec2 midpoint{origin.x + size.x / 2, origin.y + size.y / 2};
  ImGui::InvisibleButton("##canvas", size,
                         ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonMiddle);
  const auto& io = ImGui::GetIO();
  const auto now = ImGui::GetTime();
  const bool popup =
      ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
  // A tab may have been hidden when the button was released. A stale drag
  // must never commit an annotation at the next pointer position.
  const auto button = drag_ == Drag::MiddlePan ? ImGuiMouseButton_Middle : ImGuiMouseButton_Left;
  if (popup ||
      (drag_ != Drag::None && !ImGui::IsMouseDown(button) && !ImGui::IsMouseReleased(button)))
    drag_ = Drag::None;
  if (!popup && editor.picking() && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
    drag_ = Drag::None;
    clear_selection();
    editor.finish_pick(controller, status);
    editor.menu_escape = true;
  }
  const bool hover =
      !popup && ImGui::IsItemHovered() && drag_ == Drag::None && !editor.placement_dragging();
  const bool control = io.KeyCtrl || io.KeySuper;
  const float wheel = hover ? io.MouseWheel : 0;
  const bool single = mode_ == PageLayoutMode::Single;
  bool turned = false;
  if (single && !editor.dirty() && !control && !io.KeyShift && wheel != 0 &&
      page_ == controller.current_page() && revision_ == controller.revision() &&
      now - last_page_turn_ > 0.15) {
    turned = wheel > 0 ? at_top_ && controller.prev_page() : at_bottom_ && controller.next_page();
    if (turned)
      last_page_turn_ = now;
  }

  editor.synchronize(controller);
  const bool edited = revision_ != controller.revision();
  const bool switched = previous_mode_ != mode_;
  const bool navigation =
      std::exchange(jump_, false) || !revision_ || switched || page_ != controller.current_page();
  const Point previous = center_;
  const bool rebuild = edited || switched || (single && navigation);
  if (navigation || edited) {
    if (edited || switched)
      turn_delay_ = {};
    else
      turn_delay_.turn(now, repeated_ ? io.KeyRepeatRate : 0);
    motion_.reset();
    revision_ = controller.revision();
    previous_mode_ = mode_;
    page_ = controller.current_page();
    drag_ = Drag::None;
    clear_selection();
  }
  repeated_ = false;
  if (rebuild) {
    const Point local = navigation ? Point{} : layout_.to_page(page_, center_);
    std::vector<Rect> sheets;
    sheets.reserve(controller.page_count());
    for (std::size_t i = 0; i < controller.page_count(); ++i)
      sheets.push_back(controller.page_bounds(i));
    layout_.reset(sheets, mode_, page_);
    center_ = layout_.to_document(page_, local);
    sheets_.clear();
  }

  const double ui_scale = ImGui::GetStyle().FontScaleDpi;
  const double fb_scale = std::max(io.DisplayFramebufferScale.x, io.DisplayFramebufferScale.y);
  const double w = std::max(1.0, size.x - 48 * ui_scale);
  const double h = std::max(1.0, size.y - 48 * ui_scale);
  const auto document = layout_.bounds();
  // Use one magnification across mixed sizes. Tracking the current page
  // while scrolling must never cause a fit-mode scale or position jump.
  const double fit_width = w / document.width() / ui_scale;
  const double fit_zoom = std::min(fit_width, h / layout_.row_height() / ui_scale);
  auto dest = std::exchange(editor.navigation, {});
  if (dest && dest->page != page_)
    dest.reset();
  if (dest)
    apply_destination(controller, *dest, w / ui_scale, h / ui_scale);
  zoom_ = controller.zoom();
  if (controller.zoom_mode() == ZoomMode::FitPage)
    zoom_ = fit_zoom;
  else if (controller.zoom_mode() == ZoomMode::FitWidth)
    zoom_ = fit_width;
  if (control && wheel != 0) {
    // Preserve the document point under the pointer, including on the
    // non-current side of a spread or an adjacent page.
    const auto before = zoom_;
    zoom_by(controller, std::pow(1.15, std::clamp(wheel, -8.0f, 8.0f)));
    const auto delta = (1 / before - 1 / zoom_) / ui_scale;
    center_.x += (io.MousePos.x - midpoint.x) * delta;
    center_.y += (io.MousePos.y - midpoint.y) * delta;
  }
  const double scale = zoom_ * ui_scale;
  const double hw = std::min(document.width(), w / scale) / 2;
  const double hh = std::min(document.height(), h / scale) / 2;
  const auto clamp = [&](Point p) -> Point {
    return {std::clamp(p.x, hw, document.width() - hw),
            std::clamp(p.y, hh, document.height() - hh)};
  };

  // Explicit jumps own the camera until they settle or a gesture interrupts.
  // A change of current page from scrolling or clicking never enters this path.
  const auto page_box = layout_.page(page_);
  std::optional<Point> target;
  if (navigation) {
    backwards_ = previous.y > page_box.y0 + hh;
    target = Point{(page_box.x0 + page_box.x1) / 2,
                   turned && wheel > 0 ? page_box.y1 - hh : page_box.y0 + hh};
  }
  const auto reveal = [&](Rect r) {
    target = layout_.to_document(page_, {(r.x0 + r.x1) / 2, (r.y0 + r.y1) / 2});
  };
  if (match_revision_ != controller.match_revision()) {
    match_revision_ = controller.match_revision();
    const auto& matches = controller.matches();
    if (controller.match_index() < matches.size()) {
      const auto& hit = matches[controller.match_index()];
      if (hit.page_index == page_ && !hit.highlight_rects.empty())
        reveal(hit.highlight_rects.front());
    }
  }
  if (editor.reveal) {
    reveal(*editor.reveal);
    editor.reveal.reset();
  }
  if (dest) {
    using doc::FitMode;
    if (dest->mode == FitMode::Fit || dest->mode == FitMode::FitB)
      target = Point{(page_box.x0 + page_box.x1) / 2, page_box.y0 + hh};
    else if (dest->mode == FitMode::FitR && dest->left && dest->top && dest->right && dest->bottom)
      reveal({*dest->left, *dest->top, *dest->right, *dest->bottom});
    else
      target = layout_.to_document(page_, {dest->left.value_or(view_origin_.x) + hw,
                                           dest->top.value_or(view_origin_.y) + hh});
    clear_selection();
    drag_ = Drag::None;
  }
  if (target) {
    const auto goal = clamp(*target);
    motion_.reset();
    if (frame.synchronous() || rebuild || goal == center_)
      center_ = goal;
    else {
      // A long jump visits only the final screen of pages, avoiding hundreds
      // of immediately obsolete requests while moving through a large PDF.
      const auto distance = std::hypot((center_.x - goal.x) / hw, (center_.y - goal.y) / hh);
      const auto fraction = std::min(1., 2 / distance);
      const Point from{goal.x + (center_.x - goal.x) * fraction,
                       goal.y + (center_.y - goal.y) * fraction};
      motion_ = Motion{from, goal, now};
    }
  }
  const bool pan = drag_ == Drag::Pan || drag_ == Drag::MiddlePan;
  const bool scrolling = hover && (wheel != 0 || io.MouseWheelH != 0);
  if (scrolling || pan || ImGui::IsItemClicked() || ImGui::IsItemClicked(ImGuiMouseButton_Middle))
    motion_.reset();
  if (motion_) {
    const auto t = std::clamp((now - motion_->started) / 0.18, 0., 1.);
    const auto ease = 1 - (1 - t) * (1 - t) * (1 - t);
    center_ = {std::lerp(motion_->from.x, motion_->to.x, ease),
               std::lerp(motion_->from.y, motion_->to.y, ease)};
    if (t == 1)
      motion_.reset();
  }
  if (pan) {
    center_.x -= io.MouseDelta.x / scale;
    center_.y -= io.MouseDelta.y / scale;
  } else if (scrolling && !control && !turned) {
    const double step = 3 * ImGui::GetFontSize() / scale;
    center_.x -= (io.MouseWheelH + (io.KeyShift ? wheel : 0)) * step;
    center_.y -= (io.KeyShift ? 0 : wheel) * step;
  }
  center_ = clamp(center_);
  at_top_ = center_.y <= hh + 0.01;
  at_bottom_ = center_.y >= document.height() - hh - 0.01;
  const Point mouse{center_.x + (io.MousePos.x - midpoint.x) / scale,
                    center_.y + (io.MousePos.y - midpoint.y) / scale};
  const auto under_mouse = hover ? layout_.hit(mouse) : std::nullopt;
  std::size_t focused = page_;
  if (scrolling || pan) {
    if (previous.y != center_.y)
      backwards_ = center_.y < previous.y;
    focused = layout_.current(center_, page_);
  }
  if (under_mouse && ImGui::IsItemClicked())
    focused = *under_mouse;
  if (focused != page_ && editor.apply(controller, status) && controller.go_to_page(focused)) {
    page_ = focused;
    editor.synchronize(controller);
    clear_selection();
  }
  const auto local = layout_.to_page(page_, center_);
  view_origin_ = {std::max(0., local.x - hw), std::max(0., local.y - hh)};

  auto& draw = *ImGui::GetWindowDrawList();
  const auto canvas_for = [&](std::size_t p) {
    auto paper = controller.page_bounds(p);
    const auto box = layout_.page(p);
    if (!box.empty())
      paper = {0, 0, box.width(), box.height()};
    Canvas canvas{p, paper, layout_.to_page(p, center_), midpoint, scale, draw};
    // Snap each sheet independently for fractional crop coordinates and DPI.
    const auto snap = [](float position, float ratio) {
      return ratio > 0 ? std::round(position * ratio) / ratio - position : 0.0f;
    };
    const auto corner = canvas.screen(0, 0);
    canvas.midpoint.x += snap(corner.x, io.DisplayFramebufferScale.x);
    canvas.midpoint.y += snap(corner.y, io.DisplayFramebufferScale.y);
    return canvas;
  };
  const Rect view{center_.x - size.x / (2 * scale), center_.y - size.y / (2 * scale),
                  center_.x + size.x / (2 * scale), center_.y + size.y / (2 * scale)};
  auto window = layout_.window(view, backwards_);
  std::erase_if(sheets_, [&](const auto& entry) {
    return entry.first != window.prefetch &&
           !std::ranges::binary_search(window.visible, entry.first);
  });
  const auto current = std::ranges::find(window.visible, page_);
  if (current != window.visible.end())
    std::iter_swap(current, window.visible.begin());
  effective_dpi_ = 0;
  const auto resolution = [&](std::size_t p) {
    auto dpi = controller.viewport_dpi(p, zoom_, fit_zoom, ui_scale, fb_scale);
    // A valid full-page render may exceed its share of the GPU cache when
    // several pages are visible. Keep enough detail for the display via tiles.
    const auto budget = single ? 1 : window.visible.size() + 1;
    const int base = TextureCache::overview_dpi(controller.page_bounds(p), dpi.base, budget);
    if (base < dpi.base && !dpi.tile) {
      const auto physical =
          static_cast<int>(std::clamp(std::ceil(72 * scale * fb_scale), 1., 960.));
      if (physical > base)
        dpi.tile = std::min(dpi.base, std::max(72, physical));
    }
    dpi.base = base;
    return dpi;
  };
  for (const auto p : window.visible) {
    const auto canvas = canvas_for(p);
    const auto lo = canvas.visual(origin);
    const auto hi = canvas.visual({origin.x + size.x, origin.y + size.y});
    const Rect visible{std::max(0.0, lo.x), std::max(0.0, lo.y), std::min(canvas.paper.x1, hi.x),
                       std::min(canvas.paper.y1, hi.y)};
    draw_page(frame, textures, canvas, visible, resolution(p), status, ui);
    overlays(controller, canvas, editor);
  }
  if (window.prefetch && !frame.synchronous()) {
    const auto p = *window.prefetch;
    const auto dpi = resolution(p);
    // Limit speculative work to 1/8th of the full-page budget. On very
    // large pages warm a thumbnail instead, behind all visible tiles.
    if (TextureCache::overview_dpi(controller.page_bounds(p), dpi.base, 8) == dpi.base) {
      draw_page(frame, textures, canvas_for(p), {}, dpi, status, ui);
    } else if (io.BackendRendererUserData && !textures.find(revision_, p, 0, true)) {
      if (const auto result = frame.thumbnail(p); result && result.value().image)
        (void)textures.upload(revision_, p, 0, true, *result.value().image);
    }
  }

  // Only the focused sheet can mutate the model. Its drag retains ownership
  // until release even when the pointer crosses a page edge or the gutter.
  const auto canvas = canvas_for(page_);
  if (editor.placing() || review_tool(editor.tool)) {
    if (pan || (hover && ImGui::IsItemClicked(ImGuiMouseButton_Middle))) {
      ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
      drag_ = ImGui::IsMouseDown(ImGuiMouseButton_Middle) ? Drag::MiddlePan : Drag::None;
    }
    const auto top_left = canvas.screen(0, 0);
    const bool active = !popup && !pan && ImGui::IsItemHovered();
    if (editor.placing())
      editor.placement_overlay(controller, status, top_left.x, top_left.y, scale, active);
    else if (!popup)
      editor.review_overlay(controller, status, ui, top_left.x, top_left.y, scale, active);
  } else if (!popup) {
    interact(controller, canvas, editor, status);
  } else if (editor.selected()) {
    canvas.outline(editor.bounds(), false, editor.selected_link());
  }
  if (under_mouse && *under_mouse != page_ && drag_ == Drag::None) {
    if (editor.picking())
      draw_target(draw, canvas_for(*under_mouse).visual(io.MousePos));
    else if (editor.tool == Tool::Redact || editor.placing() || review_tool(editor.tool))
      draw_crosshair(draw);
    else if (editor.tool == Tool::Select || editor.tool == Tool::TextBox)
      ImGui::SetMouseCursor(ImGuiMouseCursor_TextInput);
  }
  for (const auto& box : highlights_) canvas.highlight(box, IM_COL32(36, 134, 255, 94));
}

}  // namespace vellum::studio
