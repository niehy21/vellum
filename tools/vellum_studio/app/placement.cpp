#include <imgui.h>

#include <algorithm>
#include <cmath>

#include "editor.hpp"

namespace vellum::studio {
namespace {
using content::Point;
using content::Rect;

bool popup_open() {
  return ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
}

Point corner(Rect box, int index) {
  return {index & 1 ? box.x1 : box.x0, index & 2 ? box.y1 : box.y0};
}
}  // namespace

void Editor::placement_bar(StudioController& model, Status& status, const UiText& ui) {
  synchronize(model);
  const bool crop = tool == Tool::Crop;
  const bool keys = !popup_open() && !ImGui::GetIO().WantTextInput;
  const auto& style = ImGui::GetStyle();
  const auto dpi = style.FontScaleDpi;
  const float gap = style.ItemSpacing.x;
  const float end = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
  const auto label = ui.text(crop ? "editor.crop" : "editor.insert_image");
  const auto hint = ui.text(crop ? "editor.crop_hint" : "editor.image_hint");
  const auto button_size = [&](const char* key) {
    return ImGui::CalcTextSize(ui.text(key)).x + 2 * style.FramePadding.x;
  };
  float controls = button_size("action.cancel");
  if (crop)
    controls += button_size("inspector.apply") + button_size("editor.reset_crop") + 2 * gap;
  ImGui::AlignTextToFramePadding();
  ImGui::TextColored(style.Colors[ImGuiCol_TextLink], "%s", label);
  ImGui::SetItemTooltip("%s", hint);
  const float room = ImGui::GetContentRegionAvail().x - controls - ImGui::CalcTextSize(label).x;
  if (room > ImGui::CalcTextSize(hint).x + 40 * dpi) {
    ImGui::SameLine(0, 20 * dpi);
    ImGui::TextUnformatted(hint);
    if (crop && room > ImGui::CalcTextSize(hint).x + 245 * dpi) {
      ImGui::SameLine(0, 24 * dpi);
      ImGui::TextDisabled("%s  %.1f     %s  %.1f", ui.text("editor.w"), placement_.rect.width(),
                          ui.text("editor.h"), placement_.rect.height());
    }
  }
  ImGui::SameLine(
      std::max(end - controls, ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x + gap));
  if (crop) {
    const bool ready = !placement_dragging() && !placement_.rect.empty() &&
                       placement_.rect != model.page_bounds(page_);
    ImGui::BeginDisabled(!ready);
    ImGui::PushStyleColor(ImGuiCol_Button, style.Colors[ImGuiCol_Header]);
    ImGui::PushStyleColor(ImGuiCol_Text, style.Colors[ImGuiCol_TextLink]);
    const bool apply = ImGui::Button(ui.label("inspector.apply").c_str());
    ImGui::PopStyleColor(2);
    ImGui::EndDisabled();
    ImGui::SameLine();
    const bool reset = ImGui::Button(ui.label("editor.reset_crop").c_str());
    ImGui::SameLine();
    if (reset || (ready && (apply || (keys && !ImGui::IsAnyItemActive() &&
                                      ImGui::IsKeyPressed(ImGuiKey_Enter, false)))))
      apply_crop(model, status, reset);
  }
  if (ImGui::Button(ui.label("action.cancel").c_str()) ||
      (keys && ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
    activate(Tool::Select);
}

// The viewport supplies the snapped page origin and the actual point-to-screen
// scale. Keep the drag anchor in visual page coordinates across zooms.
void Editor::placement_overlay(StudioController& model, Status& status, float left, float top,
                               double scale, bool hovered) {
  synchronize(model);
  const auto paper = model.page_bounds(page_);
  if (!placing() || paper.empty() || scale <= 0)
    return;
  const auto screen = [&](Point p) {
    return ImVec2{left + static_cast<float>(p.x * scale), top + static_cast<float>(p.y * scale)};
  };
  const auto mouse = ImGui::GetMousePos();
  const Point cursor{(mouse.x - left) / scale, (mouse.y - top) / scale};
  const bool crop = tool == Tool::Crop;
  const auto dpi = ImGui::GetStyle().FontScaleDpi;
  auto& box = placement_.rect;
  auto& anchor = placement_.anchor;
  const bool released = ImGui::IsMouseReleased(ImGuiMouseButton_Left);
  if (!ImGui::IsMousePosValid() || popup_open()) {
    anchor.reset();
    hovered = false;
  }
  // A release while the tab was hidden must not insert an image on return.
  if (!released && !ImGui::IsMouseDown(ImGuiMouseButton_Left))
    anchor.reset();
  int handle = -1;
  if (hovered && crop && !anchor) {
    for (int i = 0; i < 4; ++i) {
      const auto p = screen(corner(box, i));
      if (std::abs(p.x - mouse.x) <= 9 * dpi && std::abs(p.y - mouse.y) <= 9 * dpi) {
        handle = i;
        break;
      }
    }
  }
  const bool inside = hovered && (handle >= 0 || paper.contains(cursor));
  if (inside && ImGui::IsMouseClicked(ImGuiMouseButton_Left))
    anchor = handle < 0 ? cursor : corner(box, 3 - handle);
  if (anchor) {
    const double x = std::clamp(cursor.x, 0., paper.x1);
    const double y = std::clamp(cursor.y, 0., paper.y1);
    const Rect next{std::min(anchor->x, x), std::min(anchor->y, y), std::max(anchor->x, x),
                    std::max(anchor->y, y)};
    if (next.width() * scale >= 2 * dpi && next.height() * scale >= 2 * dpi)
      box = next;
    else if (!crop)
      box = image_at(paper, *anchor);
    if (released) {
      anchor.reset();
      if (!crop) {
        place_image(model, box, status);
        return;
      }
    }
  } else if (!crop) {
    if (!inside)
      return;
    box = image_at(paper, cursor);
  }
  auto* draw = ImGui::GetWindowDrawList();
  const auto a = screen(corner(box, 0)), b = screen(corner(box, 3));
  constexpr auto blue = IM_COL32(17, 104, 226, 255);
  if (crop) {
    const auto end = screen(corner(paper, 3));
    constexpr auto dim = IM_COL32(9, 18, 34, 151);
    draw->AddRectFilled({left, top}, {end.x, a.y}, dim);
    draw->AddRectFilled({left, b.y}, end, dim);
    draw->AddRectFilled({left, a.y}, {a.x, b.y}, dim);
    draw->AddRectFilled({b.x, a.y}, {end.x, b.y}, dim);
    if (anchor) {
      for (float fraction : {1.f / 3, 2.f / 3}) {
        const float x = std::lerp(a.x, b.x, fraction), y = std::lerp(a.y, b.y, fraction);
        constexpr auto guide = IM_COL32(44, 74, 116, 100);
        draw->AddLine({x, a.y}, {x, b.y}, guide, dpi);
        draw->AddLine({a.x, y}, {b.x, y}, guide, dpi);
      }
    }
  } else {
    draw->AddRectFilled(a, b, IM_COL32(17, 104, 226, 39));
  }
  draw->AddRect(a, b, IM_COL32_WHITE, 0, 3 * dpi);
  draw->AddRect(a, b, blue, 0, 1.6f * dpi);
  if (crop) {
    for (int i = 0; i < 4; ++i) {
      const auto p = screen(corner(box, i));
      const float r = (i == handle ? 6 : 4.5f) * dpi;
      const ImVec2 lo{p.x - r, p.y - r}, hi{p.x + r, p.y + r};
      draw->AddRectFilled(lo, hi, IM_COL32_WHITE, dpi);
      draw->AddRect(lo, hi, blue, dpi, 2 * dpi);
    }
  }
  if (handle >= 0 && !anchor) {
    ImGui::SetMouseCursor(handle == 0 || handle == 3 ? ImGuiMouseCursor_ResizeNWSE
                                                     : ImGuiMouseCursor_ResizeNESW);
  } else if (inside || anchor) {
    ImGui::SetMouseCursor(ImGuiMouseCursor_None);
    for (auto color : {IM_COL32_WHITE, blue}) {
      const float width = (color == blue ? 1.5f : 4.f) * dpi;
      const float d = 9 * dpi;
      draw->AddLine({mouse.x - d, mouse.y}, {mouse.x + d, mouse.y}, color, width);
      draw->AddLine({mouse.x, mouse.y - d}, {mouse.x, mouse.y + d}, color, width);
    }
  }
}

}  // namespace vellum::studio
