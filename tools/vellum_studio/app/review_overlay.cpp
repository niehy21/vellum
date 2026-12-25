#include <imgui.h>

#include <algorithm>
#include <cmath>

#include "editor.hpp"

namespace vellum::studio {
namespace {
using content::Point;
using content::Rect;

void ending(ImDrawList& draw, ImVec2 tip, ImVec2 tail, doc::LineEnding type, float stroke,
            ImU32 color) {
  using End = doc::LineEnding;
  const float dx = tail.x - tip.x, dy = tail.y - tip.y;
  const float length = std::hypot(dx, dy);
  if (type == End::None || length < 1)
    return;
  const float r = std::min(length * .45f, std::max(4 * stroke, ImGui::GetFontSize() * .6f));
  const auto p = [&](float x, float y) {
    return ImVec2{tip.x + r * (x * dx - y * dy) / length, tip.y + r * (x * dy + y * dx) / length};
  };
  if (type == End::Circle)
    draw.AddCircle(tip, r / 2, color, 0, stroke);
  else if (type == End::Diamond)
    draw.AddQuad(p(-.6f, 0), p(0, .45f), p(.6f, 0), p(0, -.45f), color, stroke);
  else if (type == End::ClosedArrow)
    draw.AddTriangleFilled(tip, p(1, .46f), p(1, -.46f), color);
  else {
    draw.AddLine(tip, p(1, .46f), color, stroke);
    draw.AddLine(tip, p(1, -.46f), color, stroke);
  }
}

void hud(ImDrawList& draw, std::string_view text, float dpi) {
  if (text.empty())
    return;
  const auto lo = draw.GetClipRectMin(), hi = draw.GetClipRectMax();
  const float pad = 10 * dpi;
  const float wrap = std::max(1.f, hi.x - lo.x - 4 * pad);
  const auto size = ImGui::CalcTextSize(text.data(), text.data() + text.size(), false, wrap);
  const float x = (lo.x + hi.x - size.x) / 2, y = hi.y - size.y - 3 * pad;
  draw.AddRectFilled({x - pad, y - pad}, {x + size.x + pad, y + size.y + pad},
                     IM_COL32(15, 43, 77, 246), 6 * dpi);
  draw.AddText(ImGui::GetFont(), ImGui::GetFontSize(), {x, y}, IM_COL32_WHITE, text.data(),
               text.data() + text.size(), wrap);
}
}  // namespace

// All persisted points, including a partially constructed leader, are in
// rotated page coordinates. Panning or changing zoom never changes a reading.
void Editor::review_overlay(StudioController& model, Status& status, const UiText& ui, float left,
                            float top, double zoom, bool hovered) {
  const auto paper = model.page_bounds(page_);
  if (paper.empty() || zoom <= 0)
    return;
  const auto mouse = ImGui::GetMousePos();
  if (!ImGui::IsMousePosValid(&mouse) && review.anchor) {
    // Focus loss can deliver a release without page coordinates.
    review.anchor.reset();
    if (tool == Tool::Distance || tool == Tool::Line || tool == Tool::Arrow)
      review.points.clear();
    return;
  }
  const auto screen = [&](doc::AnnotationPoint p) {
    return ImVec2{left + static_cast<float>(p[0] * zoom), top + static_cast<float>(p[1] * zoom)};
  };
  const auto raw = Point{(mouse.x - left) / zoom, (mouse.y - top) / zoom};
  const bool inside = hovered && paper.contains(raw);
  const auto point =
      Point{std::clamp(raw.x, paper.x0, paper.x1), std::clamp(raw.y, paper.y0, paper.y1)};
  const doc::AnnotationPoint cursor{point.x, point.y};
  const bool click = inside && ImGui::IsMouseClicked(ImGuiMouseButton_Left);
  const bool release = ImGui::IsMouseReleased(ImGuiMouseButton_Left);
  const bool keys = !ImGui::GetIO().WantTextInput;
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  if (review.anchor && !release && !ImGui::IsMouseDown(ImGuiMouseButton_Left))
    review.anchor.reset();
  if (keys && !menu_escape && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
    if (review.points.empty() && !review.anchor)
      activate(Tool::Select);
    else
      review = {};
    return;
  }
  if (keys && ImGui::IsKeyPressed(ImGuiKey_Backspace) && !review.points.empty()) {
    review.points.pop_back();
    review.finished = false;
  }

  auto& draw = *ImGui::GetWindowDrawList();
  if (inside) {
    ImGui::SetMouseCursor(ImGuiMouseCursor_None);
    for (const auto color : {IM_COL32_WHITE, IM_COL32_BLACK}) {
      const auto weight = color == IM_COL32_WHITE ? 3 * dpi : dpi;
      const auto r = 7 * dpi;
      draw.AddLine({mouse.x - r, mouse.y}, {mouse.x + r, mouse.y}, color, weight);
      draw.AddLine({mouse.x, mouse.y - r}, {mouse.x, mouse.y + r}, color, weight);
    }
  }
  const auto& paint = style();
  const auto& c = paint.color;
  const auto ink = ImGui::GetColorU32({c[0], c[1], c[2], std::max(.4f, paint.opacity)});
  const auto& tint = shapes.interior;
  const auto fill = ImGui::GetColorU32({tint[0], tint[1], tint[2], paint.opacity * .75f});
  const float stroke = std::max(dpi, static_cast<float>(paint.width * zoom));
  const auto vertex = [&](ImVec2 p) {
    draw.AddCircleFilled(p, 4 * dpi, IM_COL32_WHITE);
    draw.AddCircle(p, 4 * dpi, ink, 0, 1.7f * dpi);
  };
  auto& points = review.points;
  const bool multi = tool == Tool::Polygon || tool == Tool::PolyLine || tool == Tool::Area;
  const bool line = tool == Tool::Distance || tool == Tool::Line || tool == Tool::Arrow;
  if (multi || line) {
    const auto near = [&](doc::AnnotationPoint p) {
      return std::hypot(cursor[0] - p[0], cursor[1] - p[1]) * zoom < 4 * dpi;
    };
    const std::size_t minimum = tool == Tool::PolyLine || line ? 2 : 3;
    if (click) {
      if (review.finished)
        review = {};
      if (multi && points.size() >= minimum && tool != Tool::PolyLine && near(points.front()))
        review.finished = true;
      else if (points.empty() || !near(points.back())) {
        points.push_back(cursor);
        if (line) {
          review.finished = points.size() == 2;
          if (!review.finished)
            review.anchor = point;
        }
      }
    }
    if (line && release && review.anchor && !points.empty() && !near(points.front())) {
      points.push_back(cursor);
      review.finished = true;
    }
    if (release)
      review.anchor.reset();
    if (multi && points.size() >= minimum &&
        ((keys && ImGui::IsKeyPressed(ImGuiKey_Enter, false)) ||
         (inside && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))))
      review.finished = true;
    if (review.finished && !measure_tool(tool)) {
      place_review(model, status, ui);
      if (review_tool(tool))
        review.finished = false;
      return;
    }
    if (points.empty())
      return;
    const bool preview = !review.finished && (inside || review.anchor) && !near(points.back());
    if (preview)
      points.push_back(cursor);
    if (shapes.fill && points.size() >= 3 && (tool == Tool::Polygon || tool == Tool::PolyLine)) {
      for (auto p : points) draw.PathLineTo(screen(p));
      draw.PathFillConcave(fill);
    }
    const auto first = screen(points.front());
    const auto last = screen(points.back());
    for (std::size_t i = 1; i < points.size(); ++i)
      draw.AddLine(screen(points[i - 1]), screen(points[i]), ink, stroke);
    if (points.size() > 2 && (tool == Tool::Polygon || tool == Tool::Area))
      draw.AddLine(last, first, ink, stroke);
    if (points.size() > 1 && tool != Tool::Polygon && !measure_tool(tool)) {
      ending(draw, first, screen(points[1]), shapes.endings[0], stroke, ink);
      ending(draw, last, screen(points[points.size() - 2]), shapes.endings[1], stroke, ink);
    }
    for (auto p : points) vertex(screen(p));
    if (measure_tool(tool))
      hud(draw, measurement_text(points, measure_scale, ui), dpi);
    if (preview)
      points.pop_back();
    return;
  }

  if (click)
    review.anchor = point;
  const auto anchor = review.anchor.value_or(point);
  auto box = Rect{std::min(anchor.x, point.x), std::min(anchor.y, point.y),
                  std::max(anchor.x, point.x), std::max(anchor.y, point.y)};
  const bool callout = tool == Tool::Callout;
  if (callout && points.empty()) {
    if (!review.anchor)
      return;
    const auto tip = screen({anchor.x, anchor.y});
    draw.AddLine(tip, screen(cursor), ink, stroke);
    ending(draw, tip, screen(cursor), shapes.endings[0], stroke, ink);
    if (release) {
      points.push_back({anchor.x, anchor.y});
      if (std::hypot(box.width(), box.height()) * zoom >= 4 * dpi)
        points.push_back(cursor);
      review.anchor.reset();
    }
    return;
  }
  if (!review.anchor && !inside)
    return;
  if (tool == Tool::Stamp || callout) {
    if (box.width() < 4 || box.height() < 4) {
      const double aspect = callout ? 4 : stamp == Stamp::Custom ? placement_.aspect : 3.5;
      const double w = std::min({callout ? 176. : 140., paper.width(), paper.height() * aspect});
      const double h = w / aspect;
      const double x = std::min(anchor.x, paper.x1 - w), y = std::min(anchor.y, paper.y1 - h);
      box = {x, y, x + w, y + h};
    }
  } else if (!review.anchor)
    return;
  const auto a = screen({box.x0, box.y0}), b = screen({box.x1, box.y1});
  if (callout) {
    const auto edge = screen(callout_edge(box, points.back()));
    const auto tip = screen(points.front());
    if (points.size() > 1)
      draw.AddLine(tip, screen(points.back()), ink, stroke);
    draw.AddLine(screen(points.back()), edge, ink, stroke);
    ending(draw, tip, points.size() > 1 ? screen(points.back()) : edge, shapes.endings[0], stroke,
           ink);
  }
  if (tool == Tool::Ellipse) {
    const ImVec2 center{(a.x + b.x) / 2, (a.y + b.y) / 2}, radii{(b.x - a.x) / 2, (b.y - a.y) / 2};
    if (shapes.fill)
      draw.AddEllipseFilled(center, radii, fill);
    draw.AddEllipse(center, radii, ink, 0, 0, stroke);
  } else {
    if (shapes.fill && tool != Tool::Stamp)
      draw.AddRectFilled(a, b, fill);
    draw.AddRect(a, b, ink, tool == Tool::Stamp ? 4 * dpi : 0, stroke);
  }
  if (tool == Tool::Stamp && stamp != Stamp::Custom) {
    const auto* label = ui.text(stamp_keys[static_cast<std::size_t>(stamp)]);
    const auto size = ImGui::CalcTextSize(label);
    if (size.x < b.x - a.x && size.y < b.y - a.y)
      draw.AddText({(a.x + b.x - size.x) / 2, (a.y + b.y - size.y) / 2}, ink, label);
  }
  if (release && review.anchor) {
    review.anchor.reset();
    if (box.width() * zoom >= 2 && box.height() * zoom >= 2)
      place_review(model, status, ui, box);
  }
}

}  // namespace vellum::studio
