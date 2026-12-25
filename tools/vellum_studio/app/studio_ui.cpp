#include "studio_ui.hpp"

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <misc/cpp/imgui_stdlib.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <initializer_list>
#include <numbers>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "../../../src/common/files.hpp"
#include "file_dialog.hpp"
#include "logo.hpp"
#include "vellum/crypto/primitives.hpp"
#include "window_chrome.hpp"

namespace vellum::studio {
namespace fs = std::filesystem;
namespace {

ImVec4 rgb(unsigned color) {
  return {static_cast<float>(color >> 16) / 255, static_cast<float>((color >> 8) & 255) / 255,
          static_cast<float>(color & 255) / 255, 1};
}

constexpr float kUiFontSizeBase = 18.0f;
constexpr float kTargetCapPx = 11.0f;

// Normalize every UI font source to the same optical cap height (kTargetCapPx)
// because stb_truetype scales by (hhea.ascender - hhea.descender) rather than
// typographic cap/em height, which otherwise makes Segoe UI / YaHei ~21% smaller
// than Yu Gothic at the same nominal pixel size.
float optical_font_scale(const char* path, unsigned face) {
  std::ifstream in(files::native_path(path), std::ios::binary);
  if (!in)
    return 1.0f;
  auto read_at = [&](std::uint64_t offset, std::size_t n) -> std::vector<std::uint8_t> {
    std::vector<std::uint8_t> buf(n);
    in.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!in || !in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(n)))
      return {};
    return buf;
  };
  auto u16 = [](const std::vector<std::uint8_t>& b, std::size_t i) -> std::uint16_t {
    return static_cast<std::uint16_t>((static_cast<unsigned>(b[i]) << 8) | b[i + 1]);
  };
  auto s16 = [&](const std::vector<std::uint8_t>& b, std::size_t i) -> std::int16_t {
    return static_cast<std::int16_t>(u16(b, i));
  };
  auto u32 = [](const std::vector<std::uint8_t>& b, std::size_t i) -> std::uint32_t {
    return (static_cast<std::uint32_t>(b[i]) << 24) |
           (static_cast<std::uint32_t>(b[i + 1]) << 16) |
           (static_cast<std::uint32_t>(b[i + 2]) << 8) | static_cast<std::uint32_t>(b[i + 3]);
  };

  auto hdr = read_at(0, 12);
  if (hdr.size() < 12)
    return 1.0f;
  std::uint64_t base = 0;
  if (u32(hdr, 0) == 0x74746366U) {  // 'ttcf'
    const auto count = u32(hdr, 8);
    if (face >= count)
      return 1.0f;
    auto off = read_at(12 + static_cast<std::uint64_t>(face) * 4, 4);
    if (off.size() < 4)
      return 1.0f;
    base = u32(off, 0);
    hdr = read_at(base, 12);
    if (hdr.size() < 12)
      return 1.0f;
  }
  const unsigned tables = u16(hdr, 4);
  if (tables == 0 || tables > 256)
    return 1.0f;
  auto dir = read_at(base + 12, static_cast<std::size_t>(tables) * 16);
  if (dir.size() < static_cast<std::size_t>(tables) * 16)
    return 1.0f;

  std::uint32_t head_off = 0, head_len = 0;
  std::uint32_t hhea_off = 0, hhea_len = 0;
  std::uint32_t os2_off = 0, os2_len = 0;
  for (unsigned i = 0; i < tables; ++i) {
    const auto rec = static_cast<std::size_t>(i) * 16;
    const auto tag = u32(dir, rec);
    if (tag == 0x68656164U) {  // 'head'
      head_off = u32(dir, rec + 8);
      head_len = u32(dir, rec + 12);
    } else if (tag == 0x68686561U) {  // 'hhea'
      hhea_off = u32(dir, rec + 8);
      hhea_len = u32(dir, rec + 12);
    } else if (tag == 0x4F532F32U) {  // 'OS/2'
      os2_off = u32(dir, rec + 8);
      os2_len = u32(dir, rec + 12);
    }
  }
  if (head_len < 20 || hhea_len < 10)
    return 1.0f;
  auto head = read_at(head_off, 20);
  auto hhea = read_at(hhea_off, 10);
  if (head.size() < 20 || hhea.size() < 10)
    return 1.0f;
  const int upem = u16(head, 18);
  const int span = static_cast<int>(s16(hhea, 4)) - static_cast<int>(s16(hhea, 6));
  if (upem < 16 || span <= 0)
    return 1.0f;
  float cap = 0.72f * static_cast<float>(upem);
  if (os2_len >= 90) {
    auto os2 = read_at(os2_off, 90);
    if (os2.size() >= 90 && u16(os2, 0) >= 2) {
      const int s_cap = s16(os2, 88);
      if (s_cap > 0)
        cap = static_cast<float>(s_cap);
    }
  }
  const float scale = (kTargetCapPx / kUiFontSizeBase) * (static_cast<float>(span) / cap);
  return std::clamp(scale, 0.5f, 2.0f);
}

ImFont* font(std::initializer_list<const char*> paths, ImFont* destination = nullptr,
             unsigned face = 0) {
  ImFontConfig config;
  config.MergeMode = destination != nullptr;
  config.DstFont = destination;
  config.PixelSnapH = true;
  config.FontNo = face;
  for (auto path : paths) {
    std::error_code ec;
    if (fs::is_regular_file(path, ec)) {
      config.ExtraSizeScale = optical_font_scale(path, face);
      if (auto* loaded = ImGui::GetIO().Fonts->AddFontFromFileTTF(path, kUiFontSizeBase, &config))
        return loaded;
    }
  }
  return nullptr;
}

ImFont* latin_font() {
  if (auto* latin = font({"C:/Windows/Fonts/segoeui.ttf", "/System/Library/Fonts/SFNS.ttf",
                          "/System/Library/Fonts/Helvetica.ttc",
                          "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
                          "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
                          "/usr/share/fonts/noto/NotoSans-Regular.ttf"}))
    return latin;
  ImFontConfig config;
  config.SizePixels = kUiFontSizeBase;
  return ImGui::GetIO().Fonts->AddFontDefault(&config);
}

void merge_fallback(ImFont* destination, const ImFontConfig& source) {
  // Both faces belong to the same atlas for its entire lifetime. Share the
  // source bytes instead of keeping a second copy of a large CJK collection.
  ImFontConfig config;
  config.MergeMode = true;
  config.DstFont = destination;
  config.PixelSnapH = true;
  config.FontDataOwnedByAtlas = false;
  config.ExtraSizeScale = source.ExtraSizeScale;
  config.FontNo = source.FontNo;
  ImGui::GetIO().Fonts->AddFontFromMemoryTTF(source.FontData, source.FontDataSize, kUiFontSizeBase,
                                             &config);
}

void logo(float size) {
  auto pos = ImGui::GetCursorScreenPos();
  pos.y += std::max(0.0f, (ImGui::GetFrameHeight() - size) / 2);
  auto* draw = ImGui::GetWindowDrawList();
  const auto point = [&](float x, float y) { return ImVec2{pos.x + size * x, pos.y + size * y}; };
  const auto leaf = [&](LogoLeaf page, ImGuiCol color) {
    draw->AddQuadFilled(point(page.left, page.top_left), point(page.right, page.top_right),
                        point(page.right, page.bottom_right), point(page.left, page.bottom_left),
                        ImGui::GetColorU32(color));
  };
  leaf(logo_left, ImGuiCol_TextLink);
  leaf(logo_right, ImGuiCol_Text);
  ImGui::Dummy({size, size});
}

enum class Icon { File, Zoom, Grid, Clock, Tag, Locked, Unlocked, Bolt, Standard, Alert };

void status_icon(Icon icon, ImVec2 origin, float size, ImU32 color) {
  auto* draw = ImGui::GetWindowDrawList();
  const float unit = size / 16;
  const float stroke = std::max(1.0f, 1.4f * unit);
  const auto p = [&](float x, float y) { return ImVec2{origin.x + x * unit, origin.y + y * unit}; };
  const auto line = [&](float x1, float y1, float x2, float y2) {
    draw->AddLine(p(x1, y1), p(x2, y2), color, stroke);
  };
  switch (icon) {
    case Icon::File:
      draw->PathLineTo(p(3, 1));
      draw->PathLineTo(p(9, 1));
      draw->PathLineTo(p(13, 5));
      draw->PathLineTo(p(13, 15));
      draw->PathLineTo(p(3, 15));
      draw->PathStroke(color, stroke, ImDrawFlags_Closed);
      line(9, 1, 9, 5);
      line(9, 5, 13, 5);
      line(5, 9, 11, 9);
      line(5, 12, 10, 12);
      break;
    case Icon::Zoom:
      draw->AddCircle(p(6.5f, 6.5f), 5 * unit, color, 0, stroke);
      line(10, 10, 15, 15);
      line(4, 6, 8, 6);
      line(6, 4, 6, 8);
      break;
    case Icon::Grid:
      for (int y : {2, 7, 12}) {
        for (int x : {2, 7, 12}) {
          const auto corner = p(static_cast<float>(x), static_cast<float>(y));
          draw->AddRectFilled(corner, {corner.x + 3 * unit, corner.y + 3 * unit}, color);
        }
      }
      break;
    case Icon::Clock:
      draw->AddCircle(p(8, 8), 6.5f * unit, color, 0, stroke);
      line(8, 4, 8, 8);
      line(8, 8, 11, 10);
      break;
    case Icon::Tag:
      draw->PathLineTo(p(2, 2));
      draw->PathLineTo(p(8, 2));
      draw->PathLineTo(p(15, 9));
      draw->PathLineTo(p(9, 15));
      draw->PathLineTo(p(2, 8));
      draw->PathStroke(color, stroke, ImDrawFlags_Closed);
      draw->AddCircleFilled(p(5.5f, 5.5f), 1.2f * unit, color);
      break;
    case Icon::Locked:
    case Icon::Unlocked: {
      constexpr float pi = std::numbers::pi_v<float>;
      draw->AddRect(p(2, 7), p(14, 15), color, 2 * unit, stroke);
      draw->PathLineTo(p(5, 7));
      draw->PathArcTo(p(8, 4), 3 * unit, pi, 2 * pi);
      if (icon == Icon::Locked)
        draw->PathLineTo(p(11, 7));
      draw->PathStroke(color, stroke);
      line(8, 10, 8, 12);
      break;
    }
    case Icon::Bolt:
      draw->PathLineTo(p(10, 0));
      draw->PathLineTo(p(9, 6));
      draw->PathLineTo(p(14, 6));
      draw->PathLineTo(p(6, 16));
      draw->PathLineTo(p(7, 10));
      draw->PathLineTo(p(2, 10));
      draw->PathFillConcave(color);
      break;
    case Icon::Standard:
      draw->AddRect(p(4, 1), p(15, 12), color, 2 * unit, stroke);
      line(1, 4, 1, 15);
      line(1, 15, 12, 15);
      break;
    case Icon::Alert:
      draw->AddTriangle(p(8, 1), p(15, 14), p(1, 14), color, stroke);
      line(8, 6, 8, 10);
      draw->AddCircleFilled(p(8, 12), unit, color);
      break;
  }
}

void panel_button(bool& visible, bool left, const UiText& ui) {
  const float size = ImGui::GetFrameHeight();
  const auto p = ImGui::GetCursorScreenPos();
  if (ImGui::InvisibleButton(left ? "##left" : "##right", {size, size})) {
    visible = !visible;
  }
  auto* draw = ImGui::GetWindowDrawList();
  auto color = ImGui::GetColorU32(visible ? ImGuiCol_TextLink : ImGuiCol_TextDisabled);
  if (ImGui::IsItemHovered()) {
    draw->AddRectFilled(p, {p.x + size, p.y + size}, ImGui::GetColorU32(ImGuiCol_ButtonHovered), 4);
  }
  draw->AddRect({p.x + size * 0.13f, p.y + size * 0.21f}, {p.x + size * 0.87f, p.y + size * 0.79f},
                color, 2, 1.5f);
  const float x = p.x + size * (left ? 0.37f : 0.63f);
  draw->AddLine({x, p.y + size * 0.21f}, {x, p.y + size * 0.79f}, color, 1.5f);
  ImGui::SetItemTooltip("%s", ui.text(left ? "tip.sidebar" : "tip.inspector"));
}

bool button(const char* label, bool selected = false, float width = 0) {
  if (selected) {
    ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_Header));
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextLink));
  }
  const bool pressed = ImGui::Button(label, {width, 0});
  if (selected) {
    ImGui::PopStyleColor(2);
  }
  return pressed;
}

struct ToolChoice {
  Tool tool;
  const char* key;
  Markup markup = Markup::Highlight;
  Stamp stamp = Stamp::Approved;
};

constexpr ToolChoice selection_choices[]{{Tool::Select, "action.select"},
                                         {Tool::EditObject, "editor.object"},
                                         {Tool::Paragraph, "editor.paragraph"}};
constexpr ToolChoice markup_choices[]{{Tool::Highlight, "editor.highlight"},
                                      {Tool::Highlight, "editor.underline", Markup::Underline},
                                      {Tool::Highlight, "editor.strike", Markup::StrikeOut}};

constexpr ToolChoice shape_choices[]{
    {Tool::Line, "editor.line"},        {Tool::Arrow, "shape.arrow"},
    {Tool::Rectangle, "editor.square"}, {Tool::Ellipse, "editor.circle"},
    {Tool::Polygon, "shape.polygon"},   {Tool::PolyLine, "shape.polyline"},
    {Tool::Callout, "shape.callout"}};
constexpr ToolChoice measure_choices[]{{Tool::Distance, "measure.distance"},
                                       {Tool::Area, "measure.area"}};
constexpr auto stamp_choices = [] {
  std::array<ToolChoice, stamp_keys.size()> choices{};
  for (std::size_t i = 0; i < choices.size(); ++i)
    choices[i] = {.tool = Tool::Stamp, .key = stamp_keys[i], .stamp = static_cast<Stamp>(i)};
  return choices;
}();

void tool_icon(ToolChoice choice, ImVec2 origin, float size, ImU32 color) {
  auto& draw = *ImGui::GetWindowDrawList();
  const auto p = [&](float x, float y) {
    return ImVec2{origin.x + x * size / 20, origin.y + y * size / 20};
  };
  const float t = size * 0.085f;
  const auto line = [&](float x, float y, float a, float b) {
    draw.AddLine(p(x, y), p(a, b), color, t);
  };
  switch (choice.tool) {
    case Tool::Select:
      line(3, 2, 17, 10);
      line(17, 10, 11, 11);
      line(11, 11, 15, 17);
      line(15, 17, 12, 19);
      line(12, 19, 8, 13);
      line(8, 13, 4, 17);
      line(4, 17, 3, 2);
      break;
    case Tool::Paragraph:
      for (float y : {4.f, 8.f, 12.f, 16.f}) line(2, y, y == 16 ? 12 : 18, y);
      break;
    case Tool::Line:
    case Tool::Arrow:
      line(2, 17, 18, 3);
      if (choice.tool == Tool::Arrow) {
        line(10, 3, 18, 3);
        line(18, 3, 18, 11);
      }
      break;
    case Tool::Rectangle:
      draw.AddRect(p(2, 4), p(18, 16), color, t, t);
      break;
    case Tool::Ellipse:
      draw.AddEllipse(p(10, 10), {size * .43f, size * .32f}, color, 0, 0, t);
      break;
    case Tool::Area:
    case Tool::Polygon:
    case Tool::PolyLine:
      line(2, 8, 9, 2);
      line(9, 2, 18, 8);
      line(18, 8, 14, 17);
      line(14, 17, 4, 16);
      if (choice.tool != Tool::PolyLine)
        line(4, 16, 2, 8);
      for (auto v : {p(2, 8), p(9, 2), p(18, 8), p(14, 17), p(4, 16)})
        draw.AddCircleFilled(v, t, color);
      break;
    case Tool::Callout:
      draw.AddRect(p(6, 2), p(19, 12), color, t, t);
      line(9, 7, 16, 7);
      line(9, 12, 2, 18);
      line(2, 14, 2, 18);
      line(2, 18, 6, 18);
      break;
    case Tool::Stamp:
      draw.AddCircle(p(10, 5), 3.6f * size / 20, color, 16, t);
      line(8, 8, 7, 12);
      line(12, 8, 13, 12);
      draw.AddRect(p(3, 12), p(17, 16), color, t, t);
      line(2, 19, 18, 19);
      break;
    case Tool::Distance:
      draw.AddQuad(p(1, 13), p(13, 1), p(19, 7), p(7, 19), color, t);
      for (float x : {4.f, 7.f, 10.f}) line(x, 14 - x, x + 2, 16 - x);
      break;
    case Tool::Pan:
      line(10, 1, 10, 19);
      line(1, 10, 19, 10);
      for (float sign : {-1.f, 1.f}) {
        line(10, 10 + sign * 9, 7, 10 + sign * 6);
        line(10, 10 + sign * 9, 13, 10 + sign * 6);
        line(10 + sign * 9, 10, 10 + sign * 6, 7);
        line(10 + sign * 9, 10, 10 + sign * 6, 13);
      }
      break;
    case Tool::Comment:
      draw.AddRect(p(2, 3), p(18, 15), color, t * 1.8f, t);
      line(5, 15, 5, 19);
      line(5, 19, 10, 15);
      for (float x : {6.f, 10.f, 14.f}) draw.AddCircleFilled(p(x, 9), t * 0.7f, color);
      break;
    case Tool::Highlight:
      if (choice.markup != Markup::Highlight) {
        line(4, 3, 16, 3);
        line(10, 3, 10, 14);
        line(7, 14, 13, 14);
        const float y = choice.markup == Markup::StrikeOut ? 9.f : 18.f;
        draw.AddLine(p(1, y), p(19, y), IM_COL32(247, 195, 43, 255), t * 1.4f);
        break;
      }
      draw.AddQuad(p(5, 11), p(14, 2), p(18, 6), p(9, 15), color, t);
      draw.AddTriangleFilled(p(5, 11), p(9, 15), p(2, 16), color);
      draw.AddLine(p(1, 18), p(19, 18), IM_COL32(247, 195, 43, 255), t * 1.5f);
      break;
    case Tool::Ink:
      draw.AddBezierCubic(p(1, 15), p(15, -6), p(-2, 22), p(10, 16), color, t);
      draw.AddQuad(p(9, 10), p(16, 1), p(19, 4), p(12, 13), color, t);
      draw.AddTriangleFilled(p(9, 10), p(12, 13), p(8, 14), color);
      break;
    case Tool::TextBox:
      draw.AddRect(p(1, 2), p(19, 18), color, t, t * 0.8f);
      line(5, 6, 15, 6);
      line(10, 6, 10, 14);
      line(7, 14, 13, 14);
      break;
    case Tool::EditObject:
      draw.AddRect(p(3, 3), p(17, 17), color, 0, t);
      for (float x : {3.f, 17.f})
        for (float y : {3.f, 17.f}) draw.AddRectFilled(p(x - 2, y - 2), p(x + 2, y + 2), color);
      line(7, 10, 13, 10);
      line(10, 7, 10, 13);
      break;
    case Tool::Link:
      // Opposing open links, joined by the diagonal pin.
      draw.PathLineTo(p(8, 8));
      draw.PathLineTo(p(12, 4));
      draw.PathBezierCubicCurveTo(p(16, 0), p(21, 6), p(17, 10));
      draw.PathLineTo(p(14, 13));
      draw.PathStroke(color, t);
      draw.PathLineTo(p(6, 7));
      draw.PathLineTo(p(3, 10));
      draw.PathBezierCubicCurveTo(p(-1, 14), p(4, 20), p(8, 16));
      draw.PathLineTo(p(12, 12));
      draw.PathStroke(color, t);
      line(7, 13, 13, 7);
      break;
    case Tool::Image:
      draw.AddRect(p(2, 3), p(18, 17), color, t, t);
      draw.AddCircleFilled(p(7, 8), t * 1.2f, color);
      line(3, 16, 9, 11);
      line(9, 11, 12, 14);
      line(12, 14, 17, 9);
      break;
    case Tool::Crop:
      line(1, 5, 15, 5);
      line(15, 5, 15, 19);
      line(5, 1, 5, 15);
      line(5, 15, 19, 15);
      break;
    case Tool::Redact:
      line(2, 4, 15, 4);
      line(2, 16, 12, 16);
      draw.AddRectFilled(p(1, 7), p(19, 13), color, t);
      break;
  }
}

bool dropdown(Tool tool) {
  return tool == Tool::Select || tool == Tool::EditObject || tool == Tool::Paragraph ||
         tool == Tool::Highlight || review_tool(tool);
}

bool tool_button(ToolChoice choice, const char* label, bool active, bool show_label, float scale) {
  const float h = ImGui::GetFrameHeight(), icon = 17 * scale;
  const float body = show_label ? ImGui::CalcTextSize(label).x + icon + 19 * scale : h + 1 * scale;
  const float width = body + (dropdown(choice.tool) ? 13 * scale : 0);
  const auto a = ImGui::GetCursorScreenPos();
  ImGui::PushID(static_cast<int>(choice.tool));
  const bool clicked = ImGui::InvisibleButton("##tool", {width, h});
  auto* draw = ImGui::GetWindowDrawList();
  if (active || ImGui::IsItemHovered()) {
    draw->AddRectFilled(a, {a.x + width, a.y + h},
                        ImGui::GetColorU32(active ? ImGuiCol_Header : ImGuiCol_ButtonHovered),
                        5 * scale);
  }
  const auto ink = ImGui::GetColorU32(active ? ImGuiCol_TextLink : ImGuiCol_Text);
  tool_icon(choice, {a.x + (show_label ? 7 * scale : (body - icon) / 2), a.y + (h - icon) / 2},
            icon, ink);
  if (show_label)
    draw->AddText({a.x + icon + 12 * scale, a.y + ImGui::GetStyle().FramePadding.y}, ink, label);
  if (dropdown(choice.tool)) {
    const auto x = a.x + body + 2 * scale, y = a.y + h * .5f;
    draw->AddTriangleFilled({x - 4 * scale, y - 2 * scale}, {x + 4 * scale, y - 2 * scale},
                            {x, y + 2.5f * scale}, ink);
  } else {
    ImGui::SetItemTooltip("%s", label);
  }
  ImGui::PopID();
  return clicked;
}

// A hover window leaves keyboard focus in the inspector until a choice is
// clicked. Its bounds are explicit so crossing the gap never depends on which
// ImGui window was under the cursor during the previous frame.
const ToolChoice* tool_menu(HoverMenu& menu, std::span<const ToolChoice> choices,
                            ToolChoice current, bool close, float scale, const UiText& ui) {
  const auto a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
  const auto mouse = ImGui::GetMousePos();
  const float pad = std::ceil(5 * scale), row = ImGui::GetFrameHeight() + 4 * scale;
  float width = b.x - a.x;
  for (auto choice : choices)
    width = std::max(width, ImGui::CalcTextSize(ui.text(choice.key)).x + 58 * scale);
  const auto& screen = *ImGui::GetMainViewport();
  const auto x = std::floor(
      std::clamp(b.x - width, screen.Pos.x + pad,
                 std::max(screen.Pos.x + pad, screen.Pos.x + screen.Size.x - width - pad)));
  const auto y = std::floor(b.y + 4 * scale);
  const float height = std::ceil(2 * pad + row * static_cast<float>(choices.size()));
  if (!menu.update({mouse.x, mouse.y}, {a.x, a.y, b.x, b.y}, {x, y, x + width, y + height},
                   ImGui::IsItemHovered(), close))
    return nullptr;

  const ToolChoice* picked = nullptr;
  ImGui::SetNextWindowPos({x, y});
  ImGui::SetNextWindowSize({width, height});
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {pad, pad});
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {0, 0});
  constexpr auto flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                         ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                         ImGuiWindowFlags_NoNav;
  if (ImGui::Begin(choices.front().key, nullptr, flags)) {
    for (const auto& choice : choices) {
      const auto p = ImGui::GetCursorScreenPos();
      const bool selected = current.tool == choice.tool && current.markup == choice.markup &&
                            current.stamp == choice.stamp;
      if (ImGui::InvisibleButton(choice.key, {width - 2 * pad, row})) {
        picked = &choice;
        menu.dismiss();
      }
      auto& draw = *ImGui::GetWindowDrawList();
      const bool hover = ImGui::IsItemHovered();
      if (selected || hover)
        draw.AddRectFilled(p, ImGui::GetItemRectMax(),
                           ImGui::GetColorU32(hover ? ImGuiCol_HeaderHovered : ImGuiCol_Header),
                           4 * scale);
      const auto ink = ImGui::GetColorU32(selected ? ImGuiCol_TextLink : ImGuiCol_Text);
      const float icon = 17 * scale;
      tool_icon(choice, {p.x + 7 * scale, p.y + (row - icon) / 2}, icon, ink);
      draw.AddText({p.x + 31 * scale, p.y + (row - ImGui::GetTextLineHeight()) / 2}, ink,
                   ui.text(choice.key));
    }
  }
  ImGui::End();
  ImGui::PopStyleVar(2);
  return picked;
}

bool history_button(bool undo, bool enabled, float scale, const UiText& ui) {
  const float h = ImGui::GetFrameHeight();
  const float icon = 16 * scale;
  const float width = h + 2 * scale;
  ImGui::BeginDisabled(!enabled);
  const auto a = ImGui::GetCursorScreenPos();
  const bool clicked = ImGui::InvisibleButton(undo ? "##undo" : "##redo", {width, h});
  auto* draw = ImGui::GetWindowDrawList();
  if (enabled && ImGui::IsItemHovered()) {
    draw->AddRectFilled(a, {a.x + width, a.y + h}, ImGui::GetColorU32(ImGuiCol_ButtonHovered),
                        5 * scale);
  }
  const auto ink = ImGui::GetColorU32(enabled ? ImGuiCol_Text : ImGuiCol_TextDisabled);
  const ImVec2 origin{a.x + (width - icon) / 2, a.y + (h - icon) / 2};
  const float t = icon * 0.095f;
  const auto p = [&](float x, float y) {
    const float mx = undo ? x : 20.f - x;
    return ImVec2{origin.x + mx * icon / 20.f, origin.y + y * icon / 20.f};
  };
  constexpr float pi = std::numbers::pi_v<float>;
  draw->AddLine(p(4, 8), p(12, 8), ink, t);
  if (undo) {
    draw->PathArcTo(p(12, 12), 4 * icon / 20.f, -pi * 0.5f, pi * 0.5f, 12);
  } else {
    draw->PathArcTo(p(12, 12), 4 * icon / 20.f, pi * 0.5f, pi * 1.5f, 12);
  }
  draw->PathStroke(ink, 0, t);
  draw->AddLine(p(12, 16), p(7, 16), ink, t);
  draw->AddLine(p(4, 8), p(8.5f, 4), ink, t);
  draw->AddLine(p(4, 8), p(8.5f, 12), ink, t);
  ImGui::EndDisabled();
  const auto tip =
      std::string(ui.text(undo ? "menu.undo" : "menu.redo")) + (undo ? " (Ctrl+Z)" : " (Ctrl+Y)");
  ImGui::SetItemTooltip("%s", tip.c_str());
  return clicked;
}

struct LayoutChoice {
  PageLayoutMode mode;
  const char* key;
};
constexpr LayoutChoice layouts[]{{PageLayoutMode::Single, "menu.single"},
                                 {PageLayoutMode::Continuous, "menu.continuous"},
                                 {PageLayoutMode::TwoPage, "menu.two_page"},
                                 {PageLayoutMode::TwoPageCover, "menu.two_page_cover"}};

constexpr int dpi_choices[]{72, 110, 150, 200, 300, 400, 600};

void dpi_selector(StudioController& model, const UiText& ui) {
  const auto value =
      model.dpi_auto() ? ui.text("menu.dpi_auto") : std::to_string(model.dpi()) + " DPI";
  if (ImGui::BeginCombo("##dpi", value.c_str())) {
    if (ImGui::Selectable(ui.label("menu.dpi_auto").c_str(), model.dpi_auto())) {
      model.set_dpi_auto();
    }
    for (int dpi : dpi_choices) {
      if (ImGui::Selectable((std::to_string(dpi) + " DPI").c_str(),
                            !model.dpi_auto() && model.dpi() == dpi)) {
        model.set_dpi(dpi);
      }
    }
    ImGui::EndCombo();
  }
}

enum class CaptionButton { Minimize, Maximize, Close };

bool window_button(CaptionButton kind, bool maximized, float width, float height, float scale,
                   const UiText& ui) {
  const char* id = kind == CaptionButton::Minimize   ? "##win_min"
                   : kind == CaptionButton::Maximize ? "##win_max"
                                                     : "##win_close";
  const auto p = ImGui::GetCursorScreenPos();
  const bool clicked = ImGui::InvisibleButton(id, {width, height});
  const bool hovered = ImGui::IsItemHovered();
  const bool held = ImGui::IsItemActive();
  auto* draw = ImGui::GetWindowDrawList();
  if (hovered || held) {
    const auto bg = kind == CaptionButton::Close
                        ? (held ? IM_COL32(170, 34, 24, 255) : IM_COL32(196, 43, 28, 255))
                        : ImGui::GetColorU32(held ? ImGuiCol_ButtonActive : ImGuiCol_ButtonHovered);
    draw->AddRectFilled(p, {p.x + width, p.y + height}, bg);
  }
  const auto fg = kind == CaptionButton::Close && (hovered || held)
                      ? IM_COL32_WHITE
                      : ImGui::GetColorU32(ImGuiCol_Text);
  const float cx = p.x + width * 0.5f;
  const float cy = p.y + height * 0.5f;
  const float s = 4.6f * scale;
  const float stroke = std::max(1.2f, 1.35f * scale);
  if (kind == CaptionButton::Minimize) {
    draw->AddLine({cx - s, cy}, {cx + s, cy}, fg, stroke);
    ImGui::SetItemTooltip("%s", ui.text("window.minimize"));
  } else if (kind == CaptionButton::Maximize) {
    if (maximized) {
      const float d = 1.6f * scale;
      draw->AddRect({cx - s, cy - s + d}, {cx + s - d, cy + s}, fg, 0.0f, 0, stroke);
      draw->AddLine({cx - s + d, cy - s}, {cx + s, cy - s}, fg, stroke);
      draw->AddLine({cx + s, cy - s}, {cx + s, cy + s - d}, fg, stroke);
      ImGui::SetItemTooltip("%s", ui.text("window.restore"));
    } else {
      draw->AddRect({cx - s, cy - s}, {cx + s, cy + s}, fg, 0.0f, 0, stroke);
      ImGui::SetItemTooltip("%s", ui.text("window.maximize"));
    }
  } else {
    draw->AddLine({cx - s, cy - s}, {cx + s, cy + s}, fg, stroke);
    draw->AddLine({cx + s, cy - s}, {cx - s, cy + s}, fg, stroke);
    ImGui::SetItemTooltip("%s", ui.text("window.close"));
  }
  return clicked;
}

}  // namespace

StudioUi::StudioUi(GLFWwindow* window, WindowChrome* chrome, i18n::Locale locale, Preferences prefs)
    : window_(window), chrome_(chrome), ui_(locale), prefs_(std::move(prefs)) {
  // Reserve Ctrl+Tab for PDF tabs instead of ImGui's window switcher.
  ImGui::GetCurrentContext()->ConfigNavWindowingKeyNext = 0;
  ImGui::GetCurrentContext()->ConfigNavWindowingKeyPrev = 0;
  home_.configure(prefs_);
  // With ImGui 1.93 and the OpenGL3 texture backend glyphs are baked on demand.
  // The first matching source wins, including region-specific forms of shared Han
  // characters. Give each language priority, then merge the other as a fallback.
  default_font_ = latin_font();
  japanese_font_ = latin_font();
  const std::initializer_list<const char*> noto = {
      "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
      "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
      "/usr/share/fonts/google-noto-cjk/NotoSansCJK-Regular.ttc",
      "/usr/share/fonts/noto/NotoSansCJK-Regular.ttc"};
  if (!font({"C:/Windows/Fonts/msyh.ttc", "C:/Windows/Fonts/Deng.ttf"}, default_font_) &&
      !font({"/System/Library/Fonts/PingFang.ttc",
             "/usr/share/fonts/opentype/noto/NotoSansCJKsc-Regular.otf",
             "/usr/share/fonts/noto-cjk/NotoSansCJKsc-Regular.otf"},
            default_font_)) {
    font(noto, default_font_, 2);  // Noto CJK collection, SC face
  }
  if (!font({"C:/Windows/Fonts/YuGothM.ttc"}, japanese_font_) &&
      !font({"C:/Windows/Fonts/meiryo.ttc", "C:/Windows/Fonts/msgothic.ttc"}, japanese_font_) &&
      !font({"/System/Library/Fonts/ヒラギノ角ゴシック W3.ttc",
             "/System/Library/Fonts/Hiragino Sans W3.ttc",
             "/usr/share/fonts/opentype/noto/NotoSansCJKjp-Regular.otf",
             "/usr/share/fonts/noto-cjk/NotoSansCJKjp-Regular.otf"},
            japanese_font_)) {
    font(noto, japanese_font_);  // JP face
  }
  const bool chinese = default_font_->Sources.Size > 1;
  if (japanese_font_->Sources.Size > 1)
    merge_fallback(default_font_, *japanese_font_->Sources[1]);
  if (chinese)
    merge_fallback(japanese_font_, *default_font_->Sources[1]);
  set_locale(locale);
  set_scale(1);
}

Preferences StudioUi::preferences() const {
  auto result = prefs_;
  result.locale = ui_.locale();
  result.page_layout_mode = tab().viewport.layout_mode();
  result.zoom_mode = tab().model.zoom_mode();
  result.dpi_auto = tab().model.dpi_auto();
  result.dpi = tab().model.manual_dpi();
  return result;
}

void StudioUi::set_scale(float scale) {
  scale_ = std::max(0.75f, scale);
  auto& style = ImGui::GetStyle();
  style = ImGuiStyle{};
  style.FontSizeBase = kUiFontSizeBase;
  style.FontScaleDpi = scale_;
  style.WindowPadding = {14, 12};
  style.ItemSpacing = {8, 9};
  style.FramePadding = {9, 6};
  style.FrameRounding = 5;
  style.WindowRounding = 9;
  style.PopupRounding = 7;
  style.GrabRounding = 5;
  style.TabRounding = 4;
  style.ScrollbarSize = 11;
  style.ScaleAllSizes(scale_);
  theme();
}

void StudioUi::theme() {
  if (prefs_.theme_dark) {
    ImGui::StyleColorsDark();
  } else {
    ImGui::StyleColorsLight();
  }
  auto* colors = ImGui::GetStyle().Colors;
  const auto surface = rgb(prefs_.theme_dark ? 0x1c212b : 0xfafcfe);
  const auto accent = rgb(prefs_.theme_dark ? 0x77e4c7 : 0x006c5c);
  const auto active = rgb(prefs_.theme_dark ? 0x204b4c : 0xc4efe7);
  const auto hover = rgb(prefs_.theme_dark ? 0x365361 : 0xd0e7ee);
  const auto control = rgb(prefs_.theme_dark ? 0x2a3341 : 0xe8eef5);
  colors[ImGuiCol_Text] = rgb(prefs_.theme_dark ? 0xe5ecf6 : 0x192940);
  colors[ImGuiCol_TextDisabled] = rgb(prefs_.theme_dark ? 0x9caec5 : 0x566982);
  colors[ImGuiCol_WindowBg] = colors[ImGuiCol_PopupBg] = colors[ImGuiCol_MenuBarBg] = surface;
  colors[ImGuiCol_ModalWindowDimBg] = {0.025f, 0.046f, 0.080f, prefs_.theme_dark ? .60f : .34f};
  colors[ImGuiCol_FrameBg] = rgb(prefs_.theme_dark ? 0x121720 : 0xeef2f7);
  colors[ImGuiCol_TitleBgActive] = colors[ImGuiCol_Button] = control;
  colors[ImGuiCol_Tab] = colors[ImGuiCol_TabDimmed] = surface;
  colors[ImGuiCol_Border] = colors[ImGuiCol_Separator] =
      rgb(prefs_.theme_dark ? 0x333d4e : 0xd4dee9);
  colors[ImGuiCol_CheckMark] = colors[ImGuiCol_TabSelectedOverline] =
      colors[ImGuiCol_TabDimmedSelectedOverline] = colors[ImGuiCol_TextLink] = accent;
  colors[ImGuiCol_TabDimmedSelected] = colors[ImGuiCol_TabSelected] = colors[ImGuiCol_Header] =
      colors[ImGuiCol_ButtonActive] = colors[ImGuiCol_HeaderActive] = active;
  colors[ImGuiCol_TabHovered] = colors[ImGuiCol_HeaderHovered] = colors[ImGuiCol_ButtonHovered] =
      colors[ImGuiCol_FrameBgHovered] = colors[ImGuiCol_FrameBgActive] = hover;
  if (chrome_) {
    chrome_->set_dark(prefs_.theme_dark);
  }
}

bool StudioUi::report(const Result<void>& result, std::string_view success,
                      std::string_view argument) {
  if (result)
    tab().status.set(success, argument);
  else
    tab().status.error(result.error());
  return result.has_value();
}

void StudioUi::copy() {
  if (!tab().viewport.selection().empty()) {
    glfwSetClipboardString(window_, tab().viewport.selection().c_str());
    tab().status.set("status.copied");
  }
}

void StudioUi::clear_password() {
  crypto::secure_zero(std::as_writable_bytes(std::span(password_)));
}

bool StudioUi::writes_file(Action action) {
  return action == Action::Html || action == Action::Docx || action == Action::Xlsx ||
         action == Action::PdfA || action == Action::SaveSigned ||
         action == Action::SaveOptimized || action == Action::SaveAs || action == Action::Png ||
         action == Action::Svg || action == Action::Json || action == Action::Extract;
}

void StudioUi::choose(Action action) {
  if (action != Action::Open && !tab().editor.apply(tab().model, tab().status))
    return;
  if (action == Action::Split || (writes_file(action) && action != Action::Extract)) {
    if (!tab().model.pending_redactions().empty() || tab().inspector.has_drafts()) {
      tab().status.set("status.pending_edits");
      return;
    }
  }
  std::string_view suffix;
  switch (action) {
    case Action::FromMarkdown:
      suffix = "md";
      break;
    case Action::FromHtml:
    case Action::Html:
      suffix = "html";
      break;
    case Action::Docx:
      suffix = "docx";
      break;
    case Action::Xlsx:
      suffix = "xlsx";
      break;
    case Action::PdfA:
    case Action::Open:
    case Action::SaveSigned:
    case Action::SaveOptimized:
    case Action::Compare:
    case Action::SaveAs:
    case Action::Merge:
      suffix = "pdf";
      break;
    case Action::InsertImage:
    case Action::CustomStamp:
    case Action::ReplaceImage:
      suffix = "image";
      break;
    case Action::Png:
      suffix = "png";
      break;
    case Action::Svg:
      suffix = "svg";
      break;
    case Action::Json:
      suffix = "json";
      break;
    default:
      break;
  }
  action_ = action;
  modal_error_.clear();
  clear_password();
  auto choice = action == Action::Split
                    ? FileChoice{}
                    : file_dialog(ui_, writes_file(action), suffix,
                                  action == Action::CustomStamp   ? "stamp.custom"
                                  : action == Action::SaveSigned  ? "sign.save"
                                  : action == Action::InsertImage ? "editor.insert_image"
                                                                  : "");
  if (!choice.path) {
    entered_path_.clear();
    popup_ = Popup::Path;
  } else if (!choice.path->empty()) {
    path_ = std::move(*choice.path);
    accept_path(choice.picker_confirms_overwrite);
  } else if (action == Action::SaveSigned) {
    sign_.output = {};
  }
}

void StudioUi::accept_path(bool picker_confirms_overwrite) {
  if (writes_file(action_)) {
    if (auto index = find_tab(path_);
        index &&
        (*index != active_tab_ || action_ == Action::SaveSigned || action_ == Action::PdfA)) {
      tab().status.set("status.open_elsewhere");
      if (action_ == Action::SaveSigned)
        sign_.output = {};
      return;
    }
    std::error_code ec;
    if (!picker_confirms_overwrite && (fs::exists(path_, ec) || ec)) {
      popup_ = Popup::Overwrite;
      return;
    }
  }
  dispatch();
}

void StudioUi::dispatch() {
  const auto page = tab().model.current_page();
  switch (action_) {
    case Action::FromMarkdown:
    case Action::FromHtml:
      create_pdf(action_ == Action::FromHtml ? StudioController::Input::Html
                                             : StudioController::Input::Markdown,
                 {&path_, 1});
      break;
    case Action::Html:
      report(tab().model.export_document(StudioController::Output::Html, path_),
             "status.saved_format", "HTML");
      break;
    case Action::Docx:
      report(tab().model.export_document(StudioController::Output::Docx, path_),
             "status.saved_format", "DOCX");
      break;
    case Action::Xlsx:
      report(tab().model.export_document(StudioController::Output::Xlsx, path_),
             "status.saved_format", "XLSX");
      break;
    case Action::PdfA: {
      auto result = tab().model.export_pdfa2b(path_);
      if (!result)
        tab().status.error(result.error());
      else if (result.value().compliant)
        tab().status.set("status.saved_format", "PDF/A-2b");
      else {
        blockers_ = std::move(result.value().issues);
        popup_ = Popup::PdfA;
      }
      break;
    }
    case Action::Exit:
      if (window_)
        glfwSetWindowShouldClose(window_, GLFW_TRUE);
      break;
    case Action::Close:
      close_tab();
      break;
    case Action::Compare:
      show_comparison(path_);
      break;
    case Action::SaveSigned:
      if (sign_.output.empty() || sign_.tab != tab().id ||
          sign_.revision != tab().model.revision()) {
        tab().status.set("sign.stale");
      } else if (report(tab().model.save_signed_copy(path_, sign_.output)) && open_tab()) {
        tab().model.go_to_page(static_cast<std::size_t>(sign_.page - 1));
        tab().focus_document = prefs_.show_inspector = true;
        tab().status.set("sign.saved");
      }
      sign_.output = {};
      break;
    case Action::SaveOptimized:
      if (optimize_.result && optimize_.tab == tab().id &&
          optimize_.revision == tab().model.revision())
        report(tab().model.save_optimized_copy(path_, *optimize_.result), "status.saved");
      else
        tab().status.set("optimize.stale");
      optimize_.result.reset();
      break;
    case Action::Open:
      open_tab();
      break;
    case Action::SaveAs:
      save_options_ = {};
      popup_ = Popup::Save;
      break;
    case Action::Merge:
      range_ = "1-z";
      popup_ = Popup::Merge;
      break;
    case Action::Split:
      report(tab().model.split_to_directory(path_, static_cast<std::size_t>(group_size_)),
             "status.saved_split");
      break;
    case Action::Png:
      report(tab().model.export_page_png(page, tab().model.dpi(), path_), "status.saved_format",
             "PNG");
      break;
    case Action::Svg:
      report(tab().model.export_page_svg(page, path_), "status.saved_format", "SVG");
      break;
    case Action::Json:
      report(tab().model.export_json(path_), "status.saved_format", "JSON");
      break;
    case Action::AddAttachment:
      report(tab().model.add_attachment_file(path_), "status.added");
      break;
    case Action::CustomStamp:
      tab().editor.begin_stamp(path_, tab().status);
      break;
    case Action::InsertImage:
      tab().editor.begin_image(path_, tab().status);
      break;
    case Action::ReplaceImage:
      tab().editor.replace_image(tab().model, path_, tab().status);
      break;
    case Action::Extract:
      report(tab().model.extract_attachment_file(attachment_key_, path_), "status.extracted");
      break;
    case Action::None:
      break;
  }
}

void StudioUi::save() {
  if (!tab().model.is_open()) {
    return;
  }
  if (!tab().editor.apply(tab().model, tab().status))
    return;
  if (tab().model.file_path().empty()) {
    choose(Action::SaveAs);
  } else if (tab().inspector.has_drafts()) {
    tab().status.set("status.save_first");
  } else {
    report(tab().model.save_to_file(tab().model.file_path()), "status.saved");
  }
}

void StudioUi::shortcuts() {
  if (ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel)) {
    return;
  }
  auto pressed = [](ImGuiKey key) { return ImGui::IsKeyPressed(key, false); };
  const auto& io = ImGui::GetIO();
  const bool ctrl = io.KeyCtrl || io.KeySuper;
  if (ctrl && tab().model.page_count() && !io.WantTextInput && !ImGui::IsAnyItemActive()) {
    if (pressed(ImGuiKey_Equal) || pressed(ImGuiKey_KeypadAdd))
      tab().viewport.zoom_by(tab().model, 1.15);
    if (pressed(ImGuiKey_Minus) || pressed(ImGuiKey_KeypadSubtract))
      tab().viewport.zoom_by(tab().model, 1 / 1.15);
  }
  if (ctrl && !tabs_.empty()) {
    if (pressed(ImGuiKey_Tab)) {
      activate_tab((active_tab_ + (io.KeyShift ? tabs_.size() - 1 : 1)) % tabs_.size());
      return;
    }
    if (pressed(ImGuiKey_W)) {
      confirm_close(Action::Close);
      return;
    }
    if (pressed(ImGuiKey_P)) {
      show_print();
      return;
    }
  }
  if (tab().editor.picking() && ctrl)
    return;
  if (ctrl && pressed(ImGuiKey_Comma)) {
    show_settings();
    return;
  }
  if (ctrl && pressed(ImGuiKey_O)) {
    choose(Action::Open);
  }
  if (!tab().model.is_open()) {
    return;
  }
  if (ctrl && pressed(ImGuiKey_S)) {
    if (io.KeyShift) {
      choose(Action::SaveAs);
    } else {
      save();
    }
  }
  if (ctrl && pressed(ImGuiKey_F)) {
    prefs_.show_inspector = tab().focus_search = true;
  }
  if (io.WantTextInput || ImGui::IsAnyItemActive()) {
    return;
  }
  if (ctrl) {
    if (pressed(ImGuiKey_C))
      copy();
    if (pressed(ImGuiKey_Z)) {
      if (io.KeyShift) {
        if (tab().model.redo())
          tab().status.set("status.redone");
      } else if (tab().model.undo()) {
        tab().status.set("status.undone");
      }
    }
    if (pressed(ImGuiKey_Y) && tab().model.redo())
      tab().status.set("status.redone");
  } else {
    if (pressed(ImGuiKey_Delete) && tab().editor.can_edit())
      tab().editor.remove(tab().model, *tab().editor.selected(), tab().status);
    for (const auto key :
         {ImGuiKey_PageUp, ImGuiKey_LeftArrow, ImGuiKey_PageDown, ImGuiKey_RightArrow}) {
      if (ImGui::IsKeyPressed(key)) {
        const bool back = key == ImGuiKey_PageUp || key == ImGuiKey_LeftArrow;
        const bool moved = back ? tab().model.prev_page() : tab().model.next_page();
        if (moved && !pressed(key)) {
          tab().viewport.page_repeat();
        }
        break;
      }
    }
  }
}

void StudioUi::set_locale(i18n::Locale locale) {
  ui_.set_locale(locale);
  ImGui::GetIO().FontDefault = locale == i18n::Locale::JaJp ? japanese_font_ : default_font_;
}

constexpr i18n::Locale languages[]{i18n::Locale::EnUs, i18n::Locale::ZhCn, i18n::Locale::JaJp};

static std::string language_name(i18n::Locale locale) {
  return std::string(i18n::locale_display_name(locale)) + " (" +
         std::string(i18n::locale_code(locale)) + ")";
}

void StudioUi::menu() {
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {8 * scale_, 8 * scale_});
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
  const bool open_bar = ImGui::BeginMainMenuBar();
  ImGui::PopStyleVar(2);
  if (!open_bar) {
    return;
  }
  const float bar_height = ImGui::GetWindowHeight();
  const bool opened = tab().model.is_open();
  const bool pages = tab().model.page_count() > 0;
  const bool staged = !tab().model.pending_redactions().empty();
  logo(17 * scale_);
  ImGui::TextUnformatted("Vellum Studio");
  const float brand_right = ImGui::GetCursorPosX();
  ImGui::Separator();
  if (ImGui::BeginMenu(ui_.label("menu.file").c_str(), !tab().editor.picking())) {
    if (ImGui::MenuItem(ui_.label("menu.open").c_str(), "Ctrl+O"))
      choose(Action::Open);
    if (ImGui::MenuItem(ui_.label("menu.from_images").c_str())) {
      images_.clear();
      popup_ = Popup::Images;
    }
    if (ImGui::MenuItem(ui_.label("menu.from_markdown").c_str()))
      choose(Action::FromMarkdown);
    if (ImGui::MenuItem(ui_.label("menu.from_html").c_str()))
      choose(Action::FromHtml);
    if (ImGui::BeginMenu(ui_.label("menu.recent").c_str(), !prefs_.recent_files.empty())) {
      recent_files(true);
      ImGui::EndMenu();
    }
    if (ImGui::MenuItem(ui_.label("menu.merge").c_str(), nullptr, false, opened))
      choose(Action::Merge);
    if (ImGui::MenuItem(ui_.label("menu.split").c_str(), nullptr, false, pages))
      choose(Action::Split);
    ImGui::Separator();
    if (ImGui::MenuItem(ui_.label("action.save").c_str(), "Ctrl+S", false, opened))
      save();
    if (ImGui::MenuItem(ui_.label("action.save_as").c_str(), "Ctrl+Shift+S", false, opened))
      choose(Action::SaveAs);
    if (ImGui::MenuItem(ui_.label("menu.optimize").c_str(), nullptr, false, opened && !staged))
      show_optimize();
    if (ImGui::BeginMenu(ui_.label("menu.export").c_str(), opened)) {
      if (ImGui::MenuItem(ui_.label("menu.html").c_str()))
        choose(Action::Html);
      if (ImGui::MenuItem(ui_.label("menu.docx").c_str()))
        choose(Action::Docx);
      if (ImGui::MenuItem(ui_.label("menu.xlsx").c_str()))
        choose(Action::Xlsx);
      if (ImGui::MenuItem(ui_.label("convert.title").c_str()))
        show_exports();
      ImGui::Separator();
      if (ImGui::MenuItem(ui_.label("menu.png").c_str(), nullptr, false, pages))
        choose(Action::Png);
      if (ImGui::MenuItem(ui_.label("menu.svg").c_str(), nullptr, false, pages))
        choose(Action::Svg);
      if (ImGui::MenuItem(ui_.label("menu.json").c_str()))
        choose(Action::Json);
      ImGui::EndMenu();
    }
    ImGui::Separator();
    if (ImGui::MenuItem(ui_.label("menu.print").c_str(), "Ctrl+P", false, pages))
      show_print();
    if (ImGui::MenuItem(ui_.label("menu.close").c_str(), "Ctrl+W", false, opened))
      confirm_close(Action::Close);
    if (ImGui::MenuItem(ui_.label("menu.exit").c_str()))
      request_close();
    ImGui::EndMenu();
  }
  if (ImGui::BeginMenu(ui_.label("menu.edit").c_str(), opened && !tab().editor.picking())) {
    if (ImGui::MenuItem(ui_.label("menu.find").c_str(), "Ctrl+F"))
      prefs_.show_inspector = tab().focus_search = true;
    if (ImGui::MenuItem(ui_.label("action.copy").c_str(), "Ctrl+C", false,
                        !tab().viewport.selection().empty()))
      copy();
    ImGui::Separator();
    if (ImGui::MenuItem(ui_.label("menu.undo").c_str(), "Ctrl+Z", false, tab().model.can_undo()) &&
        tab().model.undo())
      tab().status.set("status.undone");
    if (ImGui::MenuItem(ui_.label("menu.redo").c_str(), "Ctrl+Y", false, tab().model.can_redo()) &&
        tab().model.redo())
      tab().status.set("status.redone");
    if (ImGui::MenuItem(ui_.label("menu.clear").c_str(), nullptr, false, staged)) {
      tab().model.clear_pending_redactions();
      tab().status.set("status.unstaged");
    }
    if (ImGui::MenuItem(ui_.label("menu.apply").c_str(), nullptr, false, staged))
      popup_ = Popup::Apply;
    ImGui::Separator();
    if (ImGui::MenuItem(ui_.label("editor.insert_image").c_str(), nullptr, false, pages))
      choose(Action::InsertImage);
    if (ImGui::MenuItem(ui_.label("editor.crop").c_str(), nullptr, false, pages))
      begin_crop();
    if (ImGui::MenuItem(ui_.label("menu.left").c_str(), nullptr, false, pages))
      report(tab().model.rotate_current_page(-90));
    if (ImGui::MenuItem(ui_.label("menu.right").c_str(), nullptr, false, pages))
      report(tab().model.rotate_current_page(90));
    if (ImGui::MenuItem(ui_.label("menu.coalesce").c_str(), nullptr, false, pages))
      report(tab().model.coalesce_current_page(), "status.coalesced");
    ImGui::EndMenu();
  }
  if (ImGui::BeginMenu(ui_.label("menu.view").c_str())) {
    if (ImGui::MenuItem(ui_.label("menu.zoom_in").c_str(), "Ctrl++"))
      tab().viewport.zoom_by(tab().model, 1.15);
    if (ImGui::MenuItem(ui_.label("menu.zoom_out").c_str(), "Ctrl+-"))
      tab().viewport.zoom_by(tab().model, 1 / 1.15);
    if (ImGui::MenuItem(ui_.label("action.width").c_str()))
      tab().model.set_zoom_mode(ZoomMode::FitWidth);
    if (ImGui::MenuItem(ui_.label("action.page").c_str()))
      tab().model.set_zoom_mode(ZoomMode::FitPage);
    if (ImGui::BeginMenu(ui_.label("menu.layout").c_str())) {
      for (const auto& [mode, key] : layouts)
        if (ImGui::MenuItem(ui_.label(key).c_str(), nullptr, tab().viewport.layout_mode() == mode))
          tab().viewport.set_layout_mode(mode);
      ImGui::EndMenu();
    }
    if (ImGui::BeginMenu(ui_.label("menu.resolution").c_str())) {
      if (ImGui::MenuItem(ui_.label("menu.dpi_auto").c_str(), nullptr, tab().model.dpi_auto())) {
        tab().model.set_dpi_auto();
      }
      for (int dpi : dpi_choices) {
        if (ImGui::MenuItem((std::to_string(dpi) + " DPI").c_str(), nullptr,
                            !tab().model.dpi_auto() && tab().model.dpi() == dpi)) {
          tab().model.set_dpi(dpi);
        }
      }
      ImGui::EndMenu();
    }
    ImGui::Separator();
    ImGui::MenuItem(ui_.label("menu.sidebar").c_str(), nullptr, &prefs_.show_sidebar);
    ImGui::MenuItem(ui_.label("menu.inspector").c_str(), nullptr, &prefs_.show_inspector);
    ImGui::Separator();
    if (ImGui::BeginMenu(ui_.label("menu.theme").c_str())) {
      for (bool dark : {false, true}) {
        if (ImGui::MenuItem(ui_.label(dark ? "menu.dark" : "menu.light").c_str(), nullptr,
                            dark == prefs_.theme_dark)) {
          prefs_.theme_dark = dark;
          theme();
        }
      }
      ImGui::EndMenu();
    }
    if (ImGui::BeginMenu(ui_.label("menu.language").c_str())) {
      for (auto locale : languages) {
        if (ImGui::MenuItem(language_name(locale).c_str(), nullptr, ui_.locale() == locale))
          set_locale(locale);
      }
      ImGui::EndMenu();
    }
    if (ImGui::MenuItem(ui_.label("menu.settings").c_str(), "Ctrl+,"))
      show_settings();
    ImGui::EndMenu();
  }
  tools_menu(pages && !tab().editor.picking() && !staged);
  if (ImGui::BeginMenu(ui_.label("menu.help").c_str())) {
    if (ImGui::MenuItem(ui_.label("menu.about").c_str()))
      popup_ = Popup::About;
    ImGui::EndMenu();
  }
  const float width = ImGui::GetWindowWidth();
  const float after_menus = ImGui::GetCursorPosX() + 10 * scale_;
  const float btn_w = 42 * scale_;
  const float win_controls_x = width - btn_w * 3;
  if (opened) {
    auto title = (tab().dirty() ? "* " : "") + tab().model.display_name();
    const auto size = ImGui::CalcTextSize(title.c_str()).x;
    const auto start = (width - size) / 2;
    if (start > after_menus && start + size < win_controls_x) {
      ImGui::SetCursorPosX(start);
      ImGui::TextDisabled("%s", title.c_str());
    }
  }
  if (window_ && win_controls_x > after_menus - 10 * scale_) {
    const bool maximized = glfwGetWindowAttrib(window_, GLFW_MAXIMIZED) == GLFW_TRUE;
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {0, 0});
    ImGui::SetCursorPos({win_controls_x, 0});
    if (window_button(CaptionButton::Minimize, maximized, btn_w, bar_height, scale_, ui_)) {
      glfwIconifyWindow(window_);
    }
    ImGui::SetCursorPos({win_controls_x + btn_w, 0});
    if (window_button(CaptionButton::Maximize, maximized, btn_w, bar_height, scale_, ui_)) {
      if (maximized) {
        glfwRestoreWindow(window_);
      } else {
        glfwMaximizeWindow(window_);
      }
    }
    ImGui::SetCursorPos({win_controls_x + btn_w * 2, 0});
    if (window_button(CaptionButton::Close, maximized, btn_w, bar_height, scale_, ui_)) {
      request_close();
    }
    ImGui::PopStyleVar();
  }
  if (chrome_) {
    const bool popup_open =
        ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
    chrome_->update({bar_height, brand_right, after_menus, win_controls_x, scale_, popup_open});
    chrome_->poll_fallback_drag();
  }
  ImGui::EndMainMenuBar();
}

void StudioUi::pick_banner() {
  const auto pos = ImGui::GetCursorScreenPos();
  const float width = ImGui::GetContentRegionAvail().x;
  const float h = ImGui::GetFrameHeight();
  const float size = 20 * scale_;
  const auto accent = ImGui::GetColorU32(ImGuiCol_TextLink);
  auto* draw = ImGui::GetWindowDrawList();
  draw->AddRectFilled(pos, {pos.x + width, pos.y + h}, ImGui::GetColorU32(ImGuiCol_Header),
                      6 * scale_);
  tool_icon({Tool::Link, "editor.link"}, {pos.x + 10 * scale_, pos.y + (h - size) / 2}, size,
            accent);
  ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 40 * scale_);
  ImGui::AlignTextToFramePadding();
  ImGui::TextUnformatted(ui_.text("editor.pick_hint"));
  if (width > ImGui::CalcTextSize(ui_.text("editor.pick_hint")).x + 190 * scale_)
    ImGui::SameLine(ImGui::GetWindowWidth() - 138 * scale_);
  if (button(ui_.label("action.cancel").c_str(), false, 124 * scale_))
    tab().editor.finish_pick(tab().model, tab().status);
}

void StudioUi::toolbar(bool single_row) {
  if (tab().editor.picking()) {
    pick_banner();
    return;
  }
  if (tab().editor.placing()) {
    tab().editor.placement_bar(tab().model, tab().status, ui_);
    return;
  }
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {5 * scale_, 6 * scale_});
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {8 * scale_, 6 * scale_});
  auto group = [&] {
    ImGui::SameLine(0, 12 * scale_);
    auto p = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddLine(p, {p.x, p.y + ImGui::GetFrameHeight()},
                                        ImGui::GetColorU32(ImGuiCol_Border));
    ImGui::Dummy({1, ImGui::GetFrameHeight()});
    ImGui::SameLine(0, 12 * scale_);
  };
  if (button(ui_.label("action.open").c_str(), true))
    choose(Action::Open);
  ImGui::SameLine();
  if (button(ui_.label("action.save").c_str()))
    save();
  if (!single_row || ImGui::GetWindowWidth() > 1510 * scale_) {
    ImGui::SameLine();
    if (button(ui_.label("action.save_as").c_str()))
      choose(Action::SaveAs);
  }
  ImGui::SameLine();
  if (history_button(true, tab().model.can_undo(), scale_, ui_) && tab().model.undo())
    tab().status.set("status.undone");
  ImGui::SameLine();
  if (history_button(false, tab().model.can_redo(), scale_, ui_) && tab().model.redo())
    tab().status.set("status.redone");
  ImGui::BeginDisabled(tab().model.page_count() == 0);
  group();
  if (button("-"))
    tab().viewport.zoom_by(tab().model, 1 / 1.15);
  ImGui::SetItemTooltip("%s", ui_.text("menu.zoom_out"));
  ImGui::SameLine();
  if (button("+"))
    tab().viewport.zoom_by(tab().model, 1.15);
  ImGui::SetItemTooltip("%s", ui_.text("menu.zoom_in"));
  ImGui::SameLine();
  if (button(ui_.label("action.width").c_str(), tab().model.zoom_mode() == ZoomMode::FitWidth))
    tab().model.set_zoom_mode(ZoomMode::FitWidth);
  ImGui::SameLine();
  if (button(ui_.label("action.page").c_str(), tab().model.zoom_mode() == ZoomMode::FitPage))
    tab().model.set_zoom_mode(ZoomMode::FitPage);
  // Resolution is also available from View and Settings. Reserve the
  // compact strip for the drawing groups and their complete labels.
  if (!single_row || ImGui::GetWindowWidth() > 1390 * scale_) {
    ImGui::SameLine();
    ImGui::SetNextItemWidth(116 * scale_);
    dpi_selector(tab().model, ui_);
    ImGui::SetItemTooltip("%s", ui_.text("menu.resolution"));
  }
  if (!single_row || ImGui::GetWindowWidth() > 1510 * scale_) {
    group();
    if (button(ui_.label("action.rotate_left").c_str()))
      report(tab().model.rotate_current_page(-90));
    ImGui::SameLine();
    if (button(ui_.label("action.rotate_right").c_str()))
      report(tab().model.rotate_current_page(90));
  }
  if (single_row)
    group();
  const auto* action =
      !tab().model.pending_redactions().empty() || tab().editor.tool == Tool::Redact
          ? "action.apply"
      : !tab().viewport.selection().empty() ? "action.copy"
                                            : nullptr;
  float available = ImGui::GetContentRegionAvail().x - 90 * scale_;
  if (action)
    available -= ImGui::CalcTextSize(ui_.text(action)).x + 28 * scale_;
  auto& editor = tab().editor;
  const auto selection = selection_choices[static_cast<std::size_t>(editor.select_mode)];
  const auto markup = markup_choices[static_cast<std::size_t>(editor.markup)];
  const auto shape =
      shape_choices[static_cast<std::size_t>(editor.shape) - static_cast<std::size_t>(Tool::Line)];
  const auto stamp = stamp_choices[static_cast<std::size_t>(editor.stamp)];
  const auto measurement = measure_choices[editor.measure == Tool::Area ? 1 : 0];

  struct Button {
    ToolChoice current;
    const char* title = nullptr;
    HoverMenu* menu = nullptr;
    std::span<const ToolChoice> choices{};
    float label = 0;
  };
  Button tools[]{{selection, "editor.select", &editor.select_menu, selection_choices},
                 {markup, "editor.highlight", &editor.markup_menu, markup_choices},
                 {shape, "shape.title", &editor.shapes_menu, shape_choices},
                 {stamp, "stamp.title", &editor.stamp_menu, stamp_choices},
                 {measurement, "measure.title", &editor.measure_menu, measure_choices},
                 {{Tool::Pan, "action.pan"}},
                 {{Tool::Comment, "editor.comment"}},
                 {{Tool::Ink, "editor.ink"}},
                 {{Tool::TextBox, "editor.box"}},
                 {{Tool::Image, "editor.insert_image"}},
                 {{Tool::Crop, "editor.crop"}},
                 {{Tool::Link, "editor.link"}},
                 {{Tool::Redact, "action.redact"}}};
  float needed = 0;
  for (auto& item : tools) {
    if (!item.title)
      item.title = item.current.key;
    item.label = ImGui::CalcTextSize(ui_.text(item.title)).x;
    needed += item.label + (item.menu ? 54 : 41) * scale_;
  }
  // Keep the five menu headings in compact layouts. Secondary tools retain
  // their glyphs and localized tooltips when the measured labels do not fit.
  for (const auto tool :
       {Tool::Pan, Tool::Redact, Tool::Ink, Tool::Comment, Tool::TextBox, Tool::Crop, Tool::Image,
        Tool::Link, Tool::Highlight, selection.tool, stamp.tool, shape.tool, measurement.tool}) {
    if (needed <= available)
      break;
    const auto item =
        std::ranges::find_if(tools, [tool](const Button& v) { return v.current.tool == tool; });
    needed -= item->label + 35 * scale_ - ImGui::GetFrameHeight();
    item->label = 0;
  }
  const bool escape = ImGui::IsKeyPressed(ImGuiKey_Escape);
  editor.menu_escape = escape && std::ranges::any_of(tools, [](const Button& b) {
                         return b.menu && b.menu->open();
                       });
  const bool close =
      escape || popup_ != Popup::None || !tab().model.page_count() ||
      ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
  for (const auto& item : tools) {
    const auto& choice = item.current;
    if (&item != tools)
      ImGui::SameLine();
    const bool clicked = tool_button(choice, ui_.text(item.title), editor.tool == choice.tool,
                                     item.label > 0, scale_);
    const ToolChoice* picked = clicked ? &choice : nullptr;
    if (item.menu) {
      if (auto* option = tool_menu(*item.menu, item.choices, choice, close || clicked, scale_, ui_))
        picked = option;
    }
    if (picked && editor.apply(tab().model, tab().status)) {
      if (picked->tool == Tool::Image)
        choose(Action::InsertImage);
      else if (picked->tool == Tool::Crop)
        begin_crop();
      else if (picked->tool == Tool::Stamp && picked->stamp == Stamp::Custom)
        choose(Action::CustomStamp);
      else {
        editor.activate(picked->tool);
        if (picked->tool == Tool::Highlight)
          editor.markup = picked->markup;
        if (picked->tool == Tool::Stamp)
          editor.stamp = picked->stamp;
      }
    }
  }
  if (action) {
    ImGui::SameLine();
    if (std::string_view(action) == "action.apply") {
      ImGui::BeginDisabled(tab().model.pending_redactions().empty());
      if (button(ui_.label(action).c_str()))
        popup_ = Popup::Apply;
      ImGui::EndDisabled();
    } else if (button(ui_.label(action).c_str()))
      copy();
  }
  ImGui::EndDisabled();
  if (ImGui::GetWindowWidth() > 730 * scale_) {
    ImGui::SameLine(std::max(ImGui::GetWindowWidth() - 80 * scale_,
                             ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x + 12 * scale_));
    panel_button(prefs_.show_sidebar, true, ui_);
    ImGui::SameLine();
    panel_button(prefs_.show_inspector, false, ui_);
  }
  ImGui::PopStyleVar(2);
}

void StudioUi::blank_page_menu() {
  const auto& model = tab().model;
  const auto page = model.current_page();
  ImGui::BeginDisabled(tab().editor.picking() || tab().editor.placing());
  if (button(ui_.label("sidebar.blank").c_str(), false, -1))
    ImGui::OpenPopup("blank");
  if (ImGui::BeginPopup("blank")) {
    if (model.page_count()) {
      if (ImGui::RadioButton(ui_.label("sidebar.before").c_str(), !blank_after_))
        blank_after_ = false;
      if (ImGui::RadioButton(ui_.label("sidebar.after").c_str(), blank_after_))
        blank_after_ = true;
      ImGui::Separator();
    }
    const auto size = model.page_bounds(page);
    const auto insert = [&](doc::PageBox box) {
      const auto at = page + (blank_after_ && model.page_count() ? 1 : 0);
      if (report(tab().model.insert_blank_page(at, box), "status.inserted"))
        tab().viewport.jump_to_current();
    };
    if (ImGui::MenuItem(ui_.label("sidebar.match").c_str(), nullptr, false,
                        model.page_count() != 0))
      insert({0, 0, size.width(), size.height()});
    if (ImGui::MenuItem("A4"))
      insert({0, 0, 210 * 72 / 25.4, 297 * 72 / 25.4});
    if (ImGui::MenuItem(ui_.label("sidebar.letter").c_str()))
      insert({0, 0, 612, 792});
    ImGui::EndPopup();
  }
  ImGui::EndDisabled();
}

void StudioUi::thumbnails(StudioRenderWorker::Frame& frame) {
  const auto page = tab().model.current_page();
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {5 * scale_, 5 * scale_});
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {4 * scale_, 5 * scale_});
  blank_page_menu();
  ImGui::BeginDisabled(!tab().model.page_count() || tab().editor.picking() ||
                       tab().editor.placing());
  if (button(ui_.label("sidebar.rotate").c_str()))
    report(tab().model.rotate_current_page(90));
  ImGui::SameLine();
  ImGui::BeginDisabled(page == 0);
  if (button(ui_.label("sidebar.up").c_str()))
    report(tab().model.move_page(page, page - 1));
  ImGui::EndDisabled();
  ImGui::SameLine();
  ImGui::BeginDisabled(page + 1 >= tab().model.page_count());
  if (button(ui_.label("sidebar.down").c_str()))
    report(tab().model.move_page(page, page + 1));
  ImGui::EndDisabled();
  ImGui::SameLine();
  if (button(ui_.label("action.delete").c_str()))
    popup_ = Popup::DeletePage;
  ImGui::EndDisabled();
  ImGui::PopStyleVar(2);
  if (ImGui::BeginChild("thumbnails")) {
    const float height = 207 * scale_;
    const float step = height + ImGui::GetStyle().ItemSpacing.y;
    const auto count = static_cast<int>(tab().model.page_count());
    if (tab().last_thumbnail != page) {
      const float top = static_cast<float>(page) * step;
      if (top < ImGui::GetScrollY() ||
          top + height > ImGui::GetScrollY() + ImGui::GetWindowHeight()) {
        ImGui::SetScrollY(std::max(0.0f, top + (height - ImGui::GetWindowHeight()) / 2));
      }
      tab().last_thumbnail = page;
    }
    bool turning = !frame.synchronous() && tab().viewport.turning(tab().model);
    ImGuiListClipper list;
    list.Begin(count, step);
    while (list.Step()) {
      for (int item = list.DisplayStart; item < list.DisplayEnd; ++item) {
        const auto index = static_cast<std::size_t>(item);
        ImGui::PushID(item);
        const auto pos = ImGui::GetCursorScreenPos();
        const float width = std::max(1.0f, ImGui::GetContentRegionAvail().x);
        if (ImGui::InvisibleButton("##page", {width, height})) {
          if (tab().model.go_to_page(index))
            tab().viewport.jump_to_current();
          turning = true;
        }
        auto* draw = ImGui::GetWindowDrawList();
        if (page == index || ImGui::IsItemHovered()) {
          draw->AddRectFilled(pos, {pos.x + width, pos.y + height},
                              ImGui::GetColorU32(page == index ? ImGuiCol_Header : ImGuiCol_Button),
                              7 * scale_);
        }
        if (!tab().failed_thumbnails.contains(index)) {
          auto texture = textures_.find(tab().model.revision(), index, 0, true);
          if (!texture && !turning && ImGui::IsItemVisible() &&
              ImGui::GetIO().BackendRendererUserData) {
            const auto image = frame.thumbnail(index);
            if (!image) {
              tab().failed_thumbnails.insert(index);
            } else if (image.value().image) {
              texture =
                  textures_.upload(tab().model.revision(), index, 0, true, *image.value().image);
              if (!texture) {
                tab().failed_thumbnails.insert(index);
              }
            }
          }
          if (texture) {
            const auto w = static_cast<float>(texture.width);
            const auto h = static_cast<float>(texture.height);
            const float factor = std::min((width - 24 * scale_) / w, (height - 42 * scale_) / h);
            const float x = pos.x + (width - w * factor) / 2;
            const float y = pos.y + (height - 22 * scale_ - h * factor) / 2;
            draw->AddImage(texture.id, {x, y}, {x + w * factor, y + h * factor});
          }
        }
        const auto label = tab().failed_thumbnails.contains(index)
                               ? ui_.tr_fmt("sidebar.no_preview", {std::to_string(item + 1)})
                               : std::to_string(item + 1);
        const auto text_width = ImGui::CalcTextSize(label.c_str()).x;
        draw->AddText({pos.x + (width - text_width) / 2, pos.y + height - 25 * scale_},
                      ImGui::GetColorU32(page == index ? ImGuiCol_TextLink : ImGuiCol_TextDisabled),
                      label.c_str());
        if (!tab().editor.picking() && !tab().editor.placing()) {
          struct PageDrag {
            std::uint64_t tab_id, revision;
            std::size_t from;
          };
          constexpr const char* payload = "VELLUM_PAGE";
          if (ImGui::BeginDragDropSource()) {
            const PageDrag source{tab().id, tab().model.revision(), index};
            ImGui::SetDragDropPayload(payload, &source, sizeof(source));
            ImGui::TextUnformatted(
                ui_.tr_fmt("editor.page_number", {std::to_string(index + 1)}).c_str());
            ImGui::EndDragDropSource();
          }
          if (ImGui::BeginDragDropTarget()) {
            if (const auto* data =
                    ImGui::AcceptDragDropPayload(payload, ImGuiDragDropFlags_AcceptPeekOnly)) {
              const auto& source = *static_cast<const PageDrag*>(data->Data);
              if (source.tab_id == tab().id && source.revision == tab().model.revision()) {
                const bool after = ImGui::GetMousePos().y > pos.y + height / 2;
                const auto slot = index + (after ? 1U : 0U);
                const auto to = slot - (source.from < slot ? 1U : 0U);
                const float y = std::round(pos.y + (after ? height - scale_ : scale_));
                const auto ink = ImGui::GetColorU32(ImGuiCol_TextLink);
                draw->AddLine({pos.x, y}, {pos.x + width, y}, ink, 2 * scale_);
                draw->AddCircleFilled({pos.x + 3 * scale_, y}, 3 * scale_, ink);
                if (data->IsDelivery() && source.from != to &&
                    report(tab().model.move_page(source.from, to)))
                  tab().viewport.jump_to_current();
              }
            }
            ImGui::EndDragDropTarget();
          }
        }
        ImGui::PopID();
      }
    }
    if (const auto* drag = ImGui::GetDragDropPayload();
        drag && drag->IsDataType("VELLUM_PAGE") &&
        ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem)) {
      const float y = ImGui::GetMousePos().y - ImGui::GetWindowPos().y;
      const float edge = 32 * scale_;
      const float speed = 540 * scale_ * ImGui::GetIO().DeltaTime;
      if (y < edge)
        ImGui::SetScrollY(ImGui::GetScrollY() - speed);
      else if (y > ImGui::GetWindowHeight() - edge)
        ImGui::SetScrollY(ImGui::GetScrollY() + speed);
    }
  }
  ImGui::EndChild();
}

void StudioUi::outline_tree(const std::vector<doc::OutlineItem>& items) {
  for (const auto& item : items) {
    ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_SpanAvailWidth | ImGuiTreeNodeFlags_OpenOnArrow;
    if (item.children.empty())
      flags |= ImGuiTreeNodeFlags_Leaf;
    if (item.target_page == tab().model.current_page())
      flags |= ImGuiTreeNodeFlags_Selected;
    const bool expanded = ImGui::TreeNodeEx(&item, flags, "%s", item.title.c_str());
    if (ImGui::IsItemClicked() && item.destination)
      tab().editor.navigate(tab().model, *item.destination);
    ImGui::SetItemTooltip("%s", item.title.c_str());
    if (expanded) {
      outline_tree(item.children);
      ImGui::TreePop();
    }
  }
}

void StudioUi::attachments() {
  if (button(ui_.label("sidebar.add").c_str()))
    choose(Action::AddAttachment);
  if (!tab().attachments) {
    tab().attachments = tab().model.attachments();
  }
  if (!*tab().attachments) {
    ImGui::TextWrapped("%s", ui_.error(tab().attachments->error()).c_str());
    return;
  }
  if (tab().attachments->value().empty()) {
    ImGui::TextDisabled("%s", ui_.text("sidebar.no_files"));
  }
  for (const auto& file : tab().attachments->value()) {
    ImGui::PushID(&file);
    ImGui::Separator();
    ImGui::TextWrapped("%s", file.filename.c_str());
    ImGui::TextDisabled("%s", ui_.tr_fmt("sidebar.bytes", {std::to_string(file.size)}).c_str());
    if (file.mime_type)
      ImGui::TextWrapped("%s", file.mime_type->c_str());
    if (button(ui_.label("sidebar.extract").c_str())) {
      attachment_key_ = file.key;
      choose(Action::Extract);
    }
    ImGui::SameLine();
    if (button(ui_.label("sidebar.remove").c_str()))
      report(tab().model.remove_attachment(file.key), "status.removed");
    ImGui::PopID();
  }
}

void StudioUi::sidebar(StudioRenderWorker::Frame& frame) {
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {6 * scale_, 6 * scale_});
  const float footer = ImGui::GetFrameHeight() + 2 * ImGui::GetStyle().ItemSpacing.y + 1;
  if (ImGui::BeginChild("Navigation", {0, std::max(1.f, ImGui::GetContentRegionAvail().y - footer)},
                        0, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse) &&
      ImGui::BeginTabBar("Navigation", ImGuiTabBarFlags_DrawSelectedOverline |
                                           ImGuiTabBarFlags_FittingPolicyShrink)) {
    if (ImGui::BeginTabItem(ui_.label("sidebar.pages").c_str())) {
      ImGui::Spacing();
      thumbnails(frame);
      ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem(ui_.label("sidebar.outlines").c_str())) {
      if (ImGui::BeginChild("bookmarks")) {
        if (!tab().outlines)
          tab().outlines = tab().model.outlines();
        if (!*tab().outlines) {
          ImGui::TextWrapped("%s", ui_.error(tab().outlines->error()).c_str());
        } else if (tab().outlines->value().empty()) {
          ImGui::TextDisabled("%s", ui_.text("sidebar.no_bookmarks"));
        } else {
          outline_tree(tab().outlines->value());
        }
      }
      ImGui::EndChild();
      ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem(ui_.label("sidebar.attachments").c_str())) {
      if (ImGui::BeginChild("attachments")) {
        ImGui::SeparatorText(ui_.text("sidebar.attachments"));
        ImGui::BeginDisabled(tab().editor.picking());
        attachments();
        ImGui::EndDisabled();
      }
      ImGui::EndChild();
      ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem(ui_.label("sidebar.layers").c_str())) {
      if (ImGui::BeginChild("layers", {}, 0, ImGuiWindowFlags_HorizontalScrollbar)) {
        ImGui::BeginDisabled(tab().editor.picking());
        layers();
        ImGui::EndDisabled();
      }
      ImGui::EndChild();
      ImGui::EndTabItem();
    }
    ImGui::EndTabBar();
  }
  ImGui::EndChild();
  ImGui::Separator();
  settings_button(false);
  ImGui::PopStyleVar();
}

void StudioUi::settings_button(bool compact) {
  const auto* label = ui_.text("settings.title");
  const float h = ImGui::GetFrameHeight();
  const float width = compact                 ? h
                      : tab().model.is_open() ? ImGui::GetContentRegionAvail().x
                                              : h + ImGui::CalcTextSize(label).x + 18 * scale_;
  const auto pos = ImGui::GetCursorScreenPos();
  if (ImGui::InvisibleButton("##settings", {width, h}, ImGuiButtonFlags_EnableNav))
    show_settings();
  auto& draw = *ImGui::GetWindowDrawList();
  const bool hovered = ImGui::IsItemHovered();
  if (hovered)
    draw.AddRectFilled(pos, ImGui::GetItemRectMax(), ImGui::GetColorU32(ImGuiCol_ButtonHovered),
                       ImGui::GetStyle().FrameRounding);
  const auto color = ImGui::GetColorU32(hovered ? ImGuiCol_TextLink : ImGuiCol_Text);
  const ImVec2 center{pos.x + h * .5f, pos.y + h * .5f};
  // A single closed contour keeps the eight teeth sharp at fractional DPI.
  constexpr float pitch = std::numbers::pi_v<float> / 4;
  for (int i = 0; i < 8; ++i) {
    const float angle = static_cast<float>(i) * pitch;
    for (const float offset : {-.30f, -.19f, .19f, .30f}) {
      const float r = (std::abs(offset) < .2f ? 9.1f : 6.9f) * scale_;
      draw.PathLineTo({center.x + r * std::cos(angle + offset * pitch),
                       center.y + r * std::sin(angle + offset * pitch)});
    }
  }
  draw.PathStroke(color, 1.5f * scale_, ImDrawFlags_Closed);
  draw.AddCircle(center, 2.9f * scale_, color, 16, 1.5f * scale_);
  if (!compact)
    draw.AddText({pos.x + h + 6 * scale_, pos.y + ImGui::GetStyle().FramePadding.y}, color, label);
  ImGui::SetItemTooltip("%s (Ctrl+,)", label);
}

void StudioUi::settings() {
  const auto heading = [&](const char* key) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextLink));
    ImGui::SeparatorText(ui_.text(key));
    ImGui::PopStyleColor();
  };
  const auto row = [&](const char* key) {
    const float start = ImGui::GetCursorPosX();
    const float label_width = std::min(174 * scale_, ImGui::GetContentRegionAvail().x * .4f);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(ui_.text(key));
    ImGui::SameLine(start + label_width);
  };
  const auto segments = [&](const char* first, const char* second, bool a, bool b) {
    const float gap = 3 * scale_;
    const float width = std::floor((ImGui::GetContentRegionAvail().x - gap) * .5f);
    const bool left = button(ui_.label(first).c_str(), a, width);
    ImGui::SameLine(0, gap);
    const bool right = button(ui_.label(second).c_str(), b, width);
    return left ? 0 : right ? 1 : -1;
  };

  heading("settings.appearance");
  row("menu.theme");
  if (const int choice = segments("menu.light", "menu.dark", !prefs_.theme_dark, prefs_.theme_dark);
      choice >= 0) {
    prefs_.theme_dark = choice == 1;
    theme();
  }
  row("menu.language");
  ImGui::SetNextItemWidth(-1);
  if (ImGui::BeginCombo("##locale", language_name(ui_.locale()).c_str())) {
    for (auto locale : languages) {
      if (ImGui::Selectable(language_name(locale).c_str(), ui_.locale() == locale))
        set_locale(locale);
    }
    ImGui::EndCombo();
  }

  ImGui::Spacing();
  heading("settings.viewing");
  row("menu.layout");
  ImGui::SetNextItemWidth(-1);
  const auto mode = tab().viewport.layout_mode();
  if (ImGui::BeginCombo("##layout", ui_.text(layouts[static_cast<std::size_t>(mode)].key))) {
    for (const auto& choice : layouts)
      if (ImGui::Selectable(ui_.label(choice.key).c_str(), mode == choice.mode))
        tab().viewport.set_layout_mode(choice.mode);
    ImGui::EndCombo();
  }
  row("settings.zoom");
  const auto zoom = tab().model.zoom_mode();
  const auto fit = segments("action.page", "action.width", zoom == ZoomMode::FitPage,
                            zoom == ZoomMode::FitWidth);
  if (fit >= 0)
    tab().model.set_zoom_mode(fit == 0 ? ZoomMode::FitPage : ZoomMode::FitWidth);
  row("menu.resolution");
  ImGui::SetNextItemWidth(-1);
  dpi_selector(tab().model, ui_);

  ImGui::Spacing();
  heading("settings.interface");
  row("menu.sidebar");
  ImGui::Checkbox("##sidebar", &prefs_.show_sidebar);
  row("menu.inspector");
  ImGui::Checkbox("##inspector", &prefs_.show_inspector);

  ImGui::Spacing();
  ImGui::Separator();
  const float width = 104 * scale_;
  const float x = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - width;
  ImGui::AlignTextToFramePadding();
  ImGui::TextDisabled("Vellum Studio  %s", ui_.tr_fmt("about.version", {VELLUM_VERSION}).c_str());
  ImGui::SameLine(x);
  if (button(ui_.label("menu.close").c_str(), true, width) ||
      ImGui::IsKeyPressed(ImGuiKey_Escape, false))
    ImGui::CloseCurrentPopup();
}

void StudioUi::modals() {
  constexpr const char* titles[] = {"",
                                    "dialog.discard",
                                    "dialog.password",
                                    "dialog.path",
                                    "dialog.save",
                                    "dialog.merge",
                                    "dialog.delete",
                                    "dialog.apply",
                                    "dialog.overwrite",
                                    "menu.about",
                                    "settings.title",
                                    "print.title",
                                    "dialog.external_link",
                                    "tools.watermark",
                                    "tools.header",
                                    "tools.bates",
                                    "sign.title",
                                    "tools.optimize",
                                    "tools.compare",
                                    "menu.from_images",
                                    "convert.title",
                                    "menu.ocr",
                                    "menu.convert_pdfa"};
  static_assert(std::size(titles) == static_cast<int>(Popup::PdfA) + 1);
  auto popup_id = [&](Popup id) { return std::string("###") + titles[static_cast<int>(id)]; };
  // Queue requests so native callbacks and menu items never operate on ImGui's
  // popup stack from another window or outside a frame.
  if (popup_ != Popup::None) {
    ImGui::OpenPopup(popup_id(popup_).c_str());
    popup_ = Popup::None;
  }
  auto begin = [&](Popup id) {
    const auto suffix = popup_id(id);
    if (!ImGui::IsPopupOpen(suffix.c_str()))
      return false;
    const auto key = id == Popup::Path && action_ == Action::Split ? "dialog.split"
                                                                   : titles[static_cast<int>(id)];
    const auto label = ui_.text(key) + suffix;
    const float width = (id == Popup::Settings ? 508 : 470) * scale_;
    const auto size = ImGui::GetIO().DisplaySize;
    if (id == Popup::Compare)
      ImGui::SetNextWindowSize({size.x * .94f, size.y * .91f});
    else if (id == Popup::Sign)
      ImGui::SetNextWindowSize(
          {std::min(1024 * scale_, size.x - 16), std::min(716 * scale_, size.y - 16)});
    else {
      const auto desired = id >= Popup::Watermark ? 570 * scale_ : width;
      ImGui::SetNextWindowSize({std::min(desired, size.x - 16), 0});
      ImGui::SetNextWindowSizeConstraints({0, 0}, {size.x - 16, size.y - 16});
    }
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing,
                            {0.5f, 0.5f});
    return ImGui::BeginPopupModal(label.c_str(), nullptr, ImGuiWindowFlags_NoResize);
  };
  const auto finish = [&] {
    ImGui::SameLine();
    if (button(ui_.label("action.cancel").c_str()) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
      clear_password();
      save_options_.clear_passwords();
      if (action_ == Action::SaveSigned)
        sign_.output = {};
      modal_error_.clear();
      ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
  };
  for (auto id : {Popup::Images, Popup::Exports, Popup::Ocr, Popup::PdfA}) {
    if (begin(id)) {
      conversion_dialog(id);
      ImGui::EndPopup();
    }
  }
  if (begin(Popup::Sign)) {
    sign_dialog();
    ImGui::EndPopup();
  }
  for (auto id :
       {Popup::Watermark, Popup::HeaderFooter, Popup::Bates, Popup::Compare, Popup::Optimize}) {
    if (begin(id)) {
      if (id == Popup::Compare)
        compare_dialog();
      else if (id == Popup::Optimize)
        optimize_dialog();
      else
        stamp_dialog(id);
      ImGui::EndPopup();
    }
  }
  if (begin(Popup::Settings)) {
    settings();
    ImGui::EndPopup();
  }
  if (begin(Popup::Print)) {
    print_.draw(tab().model, ui_, tab().status);
    ImGui::EndPopup();
  }
  if (begin(Popup::ExternalLink)) {
    ImGui::TextWrapped("%s", ui_.text("dialog.external_hint"));
    const float limit = 160 * scale_;
    const float width = ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ScrollbarSize;
    const auto text = ImGui::CalcTextSize(external_url_.c_str(), nullptr, false, width);
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextLink));
    if (ImGui::BeginChild("url", {0, std::min(limit, text.y + 4 * scale_)})) {
      ImGui::PushTextWrapPos(width);
      ImGui::TextUnformatted(external_url_.c_str());
      ImGui::PopTextWrapPos();
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
    if (!modal_error_.empty())
      ImGui::TextWrapped("%s", modal_error_.render(ui_).c_str());
    if (button(ui_.label("dialog.open_url").c_str(), true)) {
      if (open_url(external_url_))
        ImGui::CloseCurrentPopup();
      else
        modal_error_.set("dialog.open_failed");
    }
    ImGui::SameLine();
    if (button(ui_.label("dialog.copy_url").c_str())) {
      ImGui::SetClipboardText(external_url_.c_str());
      tab().status.set("status.copied");
      ImGui::CloseCurrentPopup();
    }
    finish();
  }
  if (begin(Popup::About)) {
    ImGui::TextUnformatted(ui_.tr_fmt("about.version", {VELLUM_VERSION}).c_str());
    ImGui::TextWrapped("%s", ui_.text("about.hint"));
    if (button(ui_.label("menu.close").c_str()) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))
      ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
  }
  if (begin(Popup::Discard)) {
    ImGui::TextWrapped("%s", ui_.text("dialog.discard_note"));
    for (const auto& document : tabs_) {
      if ((action_ == Action::Exit || document == tabs_[closing_tab_]) && document->dirty())
        ImGui::TextWrapped("%s", files::utf8(document->model.file_path()).c_str());
    }
    if (button(ui_.label("dialog.discard_button").c_str())) {
      ImGui::CloseCurrentPopup();
      dispatch();
    }
    finish();
  }
  if (begin(Popup::Password)) {
    ImGui::TextWrapped("%s", modal_error_.render(ui_).c_str());
    if (ImGui::IsWindowAppearing())
      ImGui::SetKeyboardFocusHere();
    ImGui::SetNextItemWidth(-1);
    const bool enter =
        ImGui::InputText("##password", password_.data(), password_.size(),
                         ImGuiInputTextFlags_Password | ImGuiInputTextFlags_EnterReturnsTrue);
    if (button(ui_.label("dialog.unlock").c_str(), true) || enter) {
      if (open_tab(true))
        ImGui::CloseCurrentPopup();
    }
    finish();
  }
  if (begin(Popup::Path)) {
    const bool split = action_ == Action::Split;
    ImGui::TextUnformatted(ui_.text(split ? "dialog.directory" : "dialog.file"));
    if (ImGui::IsWindowAppearing())
      ImGui::SetKeyboardFocusHere();
    ImGui::SetNextItemWidth(-1);
    const bool enter =
        ImGui::InputText("##path", &entered_path_, ImGuiInputTextFlags_EnterReturnsTrue);
    if (split) {
      ImGui::SetNextItemWidth(144 * scale_);
      ImGui::InputInt(ui_.label("dialog.per_file").c_str(), &group_size_);
      group_size_ = std::max(1, group_size_);
      ImGui::TextWrapped("%s", ui_.text("dialog.split_note"));
    }
    if ((button(ui_.label("dialog.continue").c_str(), true) || enter) && !entered_path_.empty()) {
      path_ = files::native_path(entered_path_);
      ImGui::CloseCurrentPopup();
      accept_path(false);
    }
    finish();
  }
  if (begin(Popup::Overwrite)) {
    ImGui::TextWrapped("%s", ui_.tr_fmt("dialog.replace_file", {files::utf8(path_)}).c_str());
    if (button(ui_.label("dialog.replace").c_str())) {
      ImGui::CloseCurrentPopup();
      dispatch();
    }
    finish();
  }
  if (begin(Popup::Save)) {
    ImGui::TextWrapped("%s", files::utf8(path_).c_str());
    const bool valid = save_options_.draw(tab().model.requires_full_gc_rewrite(), ui_);
    if (!modal_error_.empty())
      ImGui::TextWrapped("%s", modal_error_.render(ui_).c_str());
    ImGui::BeginDisabled(!valid);
    if (button(ui_.label("dialog.save").c_str(), true)) {
      auto saved =
          tab().model.save_to_file(path_, save_options_.options(), save_options_.incremental());
      if (report(saved, "status.saved_format", "PDF")) {
        prefs_.remember_file(path_);
        save_options_.clear_passwords();
        ImGui::CloseCurrentPopup();
      } else {
        modal_error_ = tab().status;
      }
    }
    ImGui::EndDisabled();
    finish();
  }
  if (begin(Popup::Merge)) {
    ImGui::TextWrapped("%s",
                       ui_.tr_fmt("dialog.append_from", {files::utf8(path_.filename())}).c_str());
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##range", ui_.text("dialog.range"), &range_);
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##password", ui_.text("dialog.password_hint"), password_.data(),
                             password_.size(), ImGuiInputTextFlags_Password);
    if (!modal_error_.empty())
      ImGui::TextWrapped("%s", modal_error_.render(ui_).c_str());
    if (button(ui_.label("dialog.append").c_str(), true)) {
      auto result = tab().model.merge_file(path_, range_, password_.data());
      clear_password();
      if (report(result, "status.appended")) {
        ImGui::CloseCurrentPopup();
      } else {
        modal_error_ = tab().status;
      }
    }
    finish();
  }
  if (begin(Popup::DeletePage)) {
    ImGui::TextWrapped(
        "%s",
        ui_.tr_fmt("dialog.delete_note", {std::to_string(tab().model.current_page() + 1)}).c_str());
    if (button(ui_.label("action.delete").c_str())) {
      report(tab().model.delete_page(tab().model.current_page()), "status.deleted");
      ImGui::CloseCurrentPopup();
    }
    finish();
  }
  if (begin(Popup::Apply)) {
    ImGui::TextWrapped("%s", ui_.tr_fmt("dialog.apply_note",
                                        {std::to_string(tab().model.pending_redactions().size())})
                                 .c_str());
    ImGui::BeginDisabled(tab().inspector.has_drafts());
    if (button(ui_.label("action.apply").c_str())) {
      auto applied = tab().model.apply_pending_redactions();
      if (applied) {
        tab().inspector = {};
        tab().editor.deselect();
        tab().status.set("status.applied");
      } else {
        tab().status.error(applied.error());
      }
      ImGui::CloseCurrentPopup();
    }
    ImGui::EndDisabled();
    if (tab().inspector.has_drafts())
      ImGui::SetItemTooltip("%s", ui_.text("dialog.apply_first"));
    finish();
  }
}

void StudioUi::recent_files(bool menu) {
  const auto& recent = prefs_.recent_files;
  std::optional<fs::path> chosen;
  const auto row = (menu ? 29 : 56) * scale_;
  const float icon = 20 * scale_;
  for (std::size_t i = 0; i < recent.size(); ++i) {
    const auto path = files::native_path(recent[i]);
    const auto name = files::utf8(path.filename());
    const auto pos = ImGui::GetCursorScreenPos();
    const float w = menu ? 300 * scale_ : ImGui::GetContentRegionAvail().x;
    ImGui::PushID(static_cast<int>(i));
    const bool clicked = ImGui::Selectable("##recent", false, 0, {w, row});
    ImGui::PopID();
    ImGui::SetItemTooltip("%s", recent[i].c_str());
    auto* draw = ImGui::GetWindowDrawList();
    const float x = pos.x + (menu ? 6 : 48) * scale_;
    if (!menu) {
      status_icon(Icon::File, {pos.x + 12 * scale_, pos.y + (row - icon) / 2}, icon,
                  ImGui::GetColorU32(ImGuiCol_TextLink));
      draw->AddLine({pos.x, pos.y + row}, {pos.x + w, pos.y + row},
                    ImGui::GetColorU32(ImGuiCol_Border));
    }
    ImGui::PushClipRect(pos, {pos.x + w - 6 * scale_, pos.y + row}, true);
    draw->AddText({x, pos.y + (menu ? (row - ImGui::GetFontSize()) / 2 : 8 * scale_)},
                  ImGui::GetColorU32(ImGuiCol_Text), name.c_str());
    if (!menu)
      draw->AddText({x, pos.y + 30 * scale_}, ImGui::GetColorU32(ImGuiCol_TextDisabled),
                    files::utf8(path.parent_path()).c_str());
    ImGui::PopClipRect();
    if (clicked)
      chosen = path;
  }
  if (menu) {
    ImGui::Separator();
    if (ImGui::MenuItem(ui_.label("menu.clear_recent").c_str()))
      prefs_.recent_files.clear();
  }
  if (chosen)
    open(*chosen);
}

void StudioUi::welcome() {
  const auto size = ImGui::GetWindowSize();
  const bool recent = !tab().model.is_open() && !prefs_.recent_files.empty();
  const float list_height =
      recent ? std::min(344 * scale_, 56 * scale_ * static_cast<float>(prefs_.recent_files.size()))
             : 0;
  auto center = [&](float width) { ImGui::SetCursorPosX(std::max(0.0f, (size.x - width) * 0.5f)); };
  ImGui::SetCursorPosY(std::max(10 * scale_, size.y / 2 - 128 * scale_ - list_height * .5f));
  center(54 * scale_);
  logo(54 * scale_);
  ImGui::Spacing();
  ImGui::PushFont(nullptr, 31);
  center(ImGui::CalcTextSize("Vellum Studio").x);
  ImGui::TextUnformatted("Vellum Studio");
  ImGui::PopFont();
  const auto* hint = ui_.text(tab().model.is_open() ? "welcome.empty" : "welcome.hint");
  center(ImGui::CalcTextSize(hint).x);
  ImGui::TextDisabled("%s", hint);
  ImGui::Spacing();
  center(176 * scale_);
  ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_Header));
  if (ImGui::Button(ui_.label(tab().model.is_open() ? "menu.merge" : "welcome.open").c_str(),
                    {176 * scale_, 43 * scale_})) {
    choose(tab().model.is_open() ? Action::Merge : Action::Open);
  }
  ImGui::PopStyleColor();
  if (recent) {
    const float w = std::min(526 * scale_, size.x - 32 * scale_);
    ImGui::Dummy({0, 12 * scale_});
    center(w);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(ui_.text("menu.recent"));
    const auto clear = ui_.label("menu.clear_recent");
    const float button_width =
        ImGui::CalcTextSize(clear.c_str(), nullptr, true).x + ImGui::GetStyle().FramePadding.x * 2;
    ImGui::SameLine((size.x + w) * .5f - button_width);
    if (button(clear.c_str()))
      prefs_.recent_files.clear();
    center(w);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::GetStyleColorVec4(ImGuiCol_WindowBg));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 8 * scale_);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {0, 0});
    if (ImGui::BeginChild("Recent", {w, std::min(list_height, ImGui::GetContentRegionAvail().y)}))
      recent_files(false);
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
  }
}

void StudioUi::page_controls(float field_width, const std::string& total) {
  const float side = ImGui::GetFrameHeight();
  ImGui::BeginDisabled(tab().model.current_page() == 0);
  if (ImGui::Button("<", {side, side}))
    tab().model.prev_page();
  ImGui::SetItemTooltip("%s", ui_.text("tip.prev"));
  ImGui::EndDisabled();
  ImGui::SameLine();

  // ImGui retains its own active text buffer. Changing the widget ID when
  // the page changes also discards any unfinished input for the old page.
  const auto current = tab().model.current_page();
  ImGui::PushID(static_cast<int>(current));
  auto& number = tab().page_input.value_for(current);
  ImGui::SetNextItemWidth(field_width);
  constexpr auto flags = ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll |
                         ImGuiInputTextFlags_CharsDecimal;
  if (ImGui::InputText("##page", &number, flags) && tab().model.jump_to_page(number))
    tab().viewport.jump_to_current();
  if (!ImGui::IsItemActive())
    tab().page_input.reset();
  ImGui::SetItemTooltip("%s", ui_.text("tip.jump"));
  ImGui::PopID();

  ImGui::SameLine();
  ImGui::AlignTextToFramePadding();
  ImGui::TextUnformatted(total.c_str());
  ImGui::SetItemTooltip("%s", ui_.tr_fmt("status.page", {std::to_string(current + 1),
                                                         std::to_string(tab().model.page_count())})
                                  .c_str());
  ImGui::SameLine();
  ImGui::BeginDisabled(tab().model.current_page() + 1 >= tab().model.page_count());
  if (ImGui::Button(">", {side, side}))
    tab().model.next_page();
  ImGui::SetItemTooltip("%s", ui_.text("tip.next"));
  ImGui::EndDisabled();
}

void StudioUi::layout_switcher(float side) {
  auto& viewport = tab().viewport;
  auto& draw = *ImGui::GetWindowDrawList();
  for (const auto& [mode, key] : layouts) {
    ImGui::SameLine(0, 3 * scale_);
    const auto pos = ImGui::GetCursorScreenPos();
    if (ImGui::InvisibleButton(key, {side, side}, ImGuiButtonFlags_EnableNav))
      viewport.set_layout_mode(mode);
    ImGui::SetItemTooltip("%s", ui_.text(key));
    const bool active = viewport.layout_mode() == mode;
    if (active || ImGui::IsItemHovered())
      draw.AddRectFilled(pos, ImGui::GetItemRectMax(),
                         ImGui::GetColorU32(active ? ImGuiCol_Header : ImGuiCol_ButtonHovered),
                         4 * scale_);
    const auto ink = ImGui::GetColorU32(active ? ImGuiCol_TextLink : ImGuiCol_TextDisabled);
    const auto sheet = [&](float x, float y, float w, float h) {
      const auto u = side / 24;
      draw.AddRect({pos.x + x * u, pos.y + y * u}, {pos.x + (x + w) * u, pos.y + (y + h) * u}, ink,
                   1 * scale_, 1.35f * scale_);
    };
    switch (mode) {
      case PageLayoutMode::Single:
        sheet(6, 4, 12, 16);
        break;
      case PageLayoutMode::Continuous:
        sheet(6, 3, 12, 10);
        sheet(6, 16, 12, 5);
        break;
      case PageLayoutMode::TwoPage:
        sheet(3, 6, 7.5f, 12);
        sheet(13.5f, 6, 7.5f, 12);
        break;
      case PageLayoutMode::TwoPageCover:
        sheet(9, 3, 6, 6);
        sheet(4, 12, 6, 9);
        sheet(14, 12, 6, 9);
        break;
    }
  }
}

void StudioUi::status_bar(bool sidebar_visible) {
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {7 * scale_, 4 * scale_});
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {6 * scale_, 0});
  const float height = ImGui::GetFrameHeight();
  const float width = ImGui::GetContentRegionAvail().x;
  ImGui::SetCursorPosY(std::round((ImGui::GetWindowHeight() - height) / 2));
  const auto start = ImGui::GetCursorScreenPos();
  if (!sidebar_visible)
    settings_button(tab().model.is_open());
  if (!tab().model.is_open()) {
    ImGui::SameLine(0, 16 * scale_);
    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled(
        "%s", tab().status.empty() ? ui_.text("status.ready") : tab().status.render(ui_).c_str());
    ImGui::PopStyleVar(2);
    return;
  }
  const auto total = "/ " + std::to_string(tab().model.page_count());
  const float label_width = ImGui::CalcTextSize(total.c_str()).x;
  const float field_width = std::max(46 * scale_, label_width + 16 * scale_);
  const bool switcher = width > 460 * scale_;
  const float layouts_width = switcher ? 4 * (height + 3 * scale_) : 0;
  const float nav_width = tab().model.page_count()
                              ? height * 2 + field_width + label_width +
                                    3 * ImGui::GetStyle().ItemSpacing.x + layouts_width
                              : 0;
  const auto header = tab().model.document()->summary().header;
  const bool encrypted = tab().model.document()->is_encrypted();
  const auto pending = tab().model.pending_redactions().size();
  const int dpi = tab().viewport.effective_dpi();
  const auto zoom = std::to_string(std::lround(tab().viewport.zoom() * 100));
  char elapsed[32]{};
  std::snprintf(elapsed, sizeof(elapsed), "%.1f", tab().model.last_render_ms());
  struct Badge {
    Icon icon;
    std::string label;
    bool visible = true;
    float width = 0;
  };
  Badge badges[]{
      {Icon::Zoom, ui_.tr_fmt("status.zoom", {zoom}), tab().model.page_count() != 0},
      {Icon::Grid, ui_.tr_fmt("status.dpi", {std::to_string(dpi)}), dpi > 0},
      {Icon::Clock, ui_.tr_fmt("status.time", {elapsed}), dpi > 0},
      {Icon::Tag,
       ui_.tr_fmt("status.pdf", {std::to_string(header.major), std::to_string(header.minor)})},
      {encrypted ? Icon::Locked : Icon::Unlocked,
       ui_.text(encrypted ? "status.encrypted" : "status.unencrypted")},
      {tab().linearized ? Icon::Bolt : Icon::Standard,
       ui_.text(tab().linearized ? "status.linearized" : "status.standard")},
      {Icon::Alert, ui_.tr_fmt("status.pending", {std::to_string(pending)}), pending > 0}};

  const float icon_size = ImGui::GetFontSize();
  const float inset = icon_size + 6 * scale_;
  const float gap = 18 * scale_;
  float right_width = 0;
  for (auto& badge : badges) {
    if (badge.visible) {
      badge.width = inset + ImGui::CalcTextSize(badge.label.c_str()).x;
      right_width += badge.width + gap;
    }
  }
  // Keep page controls and redaction alerts accessible in narrow windows.
  for (int index : {5, 4, 3, 2, 1, 0}) {
    if (right_width + nav_width + 110 * scale_ <= width)
      break;
    auto& badge = badges[index];
    if (badge.visible) {
      right_width -= badge.width + gap;
      badge.visible = false;
    }
  }
  const float nav_x =
      std::max(0.0f, std::min((width - nav_width) / 2, width - right_width - nav_width));
  const auto item = [&](float x, float span, Icon icon, const std::string& label) {
    if (span <= 0)
      return;
    const auto alert = ImGui::GetColorU32(rgb(prefs_.theme_dark ? 0xff9e96 : 0xac2732));
    const auto ink = icon == Icon::Alert ? alert : ImGui::GetColorU32(ImGuiCol_TextLink);
    const auto text = icon == Icon::Alert ? alert : ImGui::GetColorU32(ImGuiCol_Text);
    const ImVec2 pos{start.x + x, start.y};
    const float y = std::round(pos.y + (height - icon_size) / 2);
    ImGui::SetCursorScreenPos(pos);
    ImGui::Dummy({span, height});
    ImGui::PushClipRect(pos, {pos.x + span, pos.y + height}, true);
    status_icon(icon, {pos.x, y}, icon_size, ink);
    ImGui::GetWindowDrawList()->AddText({pos.x + inset, y}, text, label.c_str());
    ImGui::PopClipRect();
    ImGui::SetItemTooltip("%s", label.c_str());
  };
  const auto message = tab().status.empty() ? tab().model.display_name() : tab().status.render(ui_);
  const float offset = sidebar_visible ? 0 : height + 8 * scale_;
  item(offset, (nav_width > 0 ? nav_x : width - right_width) - gap - offset, Icon::File, message);
  if (nav_width > 0) {
    ImGui::SetCursorScreenPos({start.x + nav_x, start.y});
    page_controls(field_width, total);
    if (switcher)
      layout_switcher(height);
  }
  float x = width - right_width;
  for (const auto& badge : badges) {
    if (badge.visible) {
      item(x + gap, badge.width, badge.icon, badge.label);
      x += gap + badge.width;
    }
  }
  ImGui::PopStyleVar(2);
}

void StudioUi::draw() {
  if (!renderer_) {
    renderer_.emplace(glfwPostEmptyEvent);
  }
  tab().editor.synchronize(tab().model);
  const bool ready = tab().editor.finish_input(tab().model, tab().status);
  if (ready && popup_ == Popup::None)
    shortcuts();
  // Ignore the initiating click if committing a draft failed. Keep the
  // selection and text intact so the user can correct the field or reset it.
  ImGui::BeginDisabled(!ready);
  menu();
  const auto& screen = *ImGui::GetMainViewport();
  ImGui::SetNextWindowPos(screen.WorkPos);
  ImGui::SetNextWindowSize(screen.WorkSize);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0, 0});
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
  constexpr auto fixed = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                         ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollWithMouse;
  // The non-modal tool menus stay above the workspace even after a canvas click.
  ImGui::Begin("Studio", nullptr, fixed | ImGuiWindowFlags_NoBringToFrontOnFocus);
  ImGui::PopStyleVar(3);
  const float width = screen.WorkSize.x;
  const bool single_row = width >= 1110 * scale_;
  const float strip = 36 * scale_;
  if (!tabs_.empty())
    tab_bar(strip);
  const float bar = tab().model.is_open() ? strip + (single_row ? 55 : 91) * scale_ : 0;
  const float bottom = 39 * scale_;
  const float height = std::max(1.0f, screen.WorkSize.y - bar - bottom);
  const auto padding = ImGuiChildFlags_AlwaysUseWindowPadding;
  if (bar > 0) {
    ImGui::SetCursorPos({0, strip});
    if (ImGui::BeginChild("Actions", {0, bar - strip}, padding,
                          ImGuiWindowFlags_HorizontalScrollbar)) {
      toolbar(single_row);
    }
    ImGui::EndChild();
  }
  // Toolbar and tab actions can change the active document. Bind this frame
  // after those actions and submit before processing any modal close.
  ImGui::PushID(static_cast<int>(tab().id));
  StudioRenderWorker::Frame frame(tab().model, &*renderer_, tab().id);
  textures_.begin_frame(tab().model.revision(), tab().id);
  if (tab().editor.show_panel)
    prefs_.show_inspector = true;
  // Reserve the natural width of all four navigation tabs, including
  // localized labels, frame padding and the inter-tab spacing.
  float navigation_width =
      2 * ImGui::GetStyle().WindowPadding.x + 3 * ImGui::GetStyle().ItemInnerSpacing.x;
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {6 * scale_, 6 * scale_});
  for (auto key : {"sidebar.pages", "sidebar.outlines", "sidebar.attachments", "sidebar.layers"})
    navigation_width += ImGui::TabItemCalcSize(ui_.text(key), false).x;
  ImGui::PopStyleVar();
  const float left_width = prefs_.show_sidebar && tab().model.is_open() &&
                                   (width > (prefs_.show_inspector ? 910 : 530) * scale_)
                               ? std::max(230 * scale_, std::ceil(navigation_width))
                               : 0;
  float inspector_width = 2 * ImGui::GetStyle().WindowPadding.x +
                          5 * ImGui::GetStyle().ItemInnerSpacing.x +
                          ImGui::GetStyle().ScrollbarSize;
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {5 * scale_, 6 * scale_});
  for (auto key : {"inspector.search", "menu.edit", "inspector.forms", "inspector.tags",
                   "inspector.document", "inspector.objects"})
    inspector_width += ImGui::TabItemCalcSize(ui_.text(key), false).x;
  ImGui::PopStyleVar();
  const float right_width = prefs_.show_inspector && tab().model.is_open() &&
                                    width > 610 * scale_ && !tab().editor.picking() &&
                                    !tab().editor.placing()
                                ? std::max(360 * scale_, std::ceil(inspector_width))
                                : 0;
  if (tab().model.revision() != tab().revision) {
    tab().revision = tab().model.revision();
    tab().page_input.reset();
    tab().outlines.reset();
    tab().attachments.reset();
    tab().layers.reset();
    tab().last_thumbnail.reset();
    tab().failed_thumbnails.clear();
    auto linear = tab().model.run_linearization_check();
    tab().linearized = linear && linear.value().info.is_linearized;
    const auto title =
        tab().model.is_open() ? tab().model.display_name() + " - Vellum Studio" : "Vellum Studio";
    if (window_)
      glfwSetWindowTitle(window_, title.c_str());
  }
  auto border = [&](float y) {
    auto p = ImGui::GetWindowPos();
    ImGui::GetWindowDrawList()->AddLine({p.x, p.y + y}, {p.x + width, p.y + y},
                                        ImGui::GetColorU32(ImGuiCol_Border));
  };
  border(bar - 1);
  if (left_width > 0) {
    ImGui::SetCursorPos({0, bar});
    if (ImGui::BeginChild("Left", {left_width, height}, padding, fixed))
      sidebar(frame);
    ImGui::EndChild();
  }
  ImGui::SetCursorPos({left_width, bar});
  ImGui::PushStyleColor(ImGuiCol_ChildBg, rgb(prefs_.theme_dark ? 0x10141c : 0xdce2ea));
  if (ImGui::BeginChild("Viewport", {width - left_width - right_width, height}, 0, fixed)) {
    if (tab().model.page_count()) {
      tab().viewport.draw(tab().model, textures_, tab().editor, tab().status, ui_, frame);
      if (tab().editor.external_url) {
        external_url_ = std::move(*tab().editor.external_url);
        tab().editor.external_url.reset();
        modal_error_.clear();
        popup_ = Popup::ExternalLink;
      }
    } else {
      welcome();
    }
  }
  ImGui::EndChild();
  ImGui::PopStyleColor();
  if (right_width > 0) {
    ImGui::SetCursorPos({width - right_width, bar});
    if (ImGui::BeginChild("Right", {right_width, height}, padding, fixed)) {
      const auto panel = std::exchange(tab().focus_search, false)        ? Inspector::Tab::Search
                         : std::exchange(tab().focus_document, false)    ? Inspector::Tab::Document
                         : std::exchange(tab().editor.show_panel, false) ? Inspector::Tab::Edit
                                                                         : Inspector::Tab::Current;
      tab().inspector.draw(tab().model, panel, tab().editor, tab().status, ui_);
      if (std::exchange(tab().inspector.sign_requested, false))
        show_sign();
      if (std::exchange(tab().editor.replace_requested, false))
        choose(Action::ReplaceImage);
    }
    ImGui::EndChild();
  }
  border(bar + height);
  ImGui::SetCursorPos({0, bar + height});
  if (ImGui::BeginChild("Status", {width, bottom}, padding, fixed))
    status_bar(left_width > 0);
  ImGui::EndChild();
  frame.submit();
  ImGui::PopID();
  modals();
  ImGui::End();
  ImGui::EndDisabled();
}

}  // namespace vellum::studio
