#include <imgui.h>
#include <misc/cpp/imgui_stdlib.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <utility>

#include "editor.hpp"

namespace vellum::studio {
namespace {

const char* annotation_label(std::string_view type, const UiText& ui) {
  if (type == "Text")
    return ui.text("editor.comment");
  if (type == "Highlight")
    return ui.text("editor.highlight");
  if (type == "Underline")
    return ui.text("editor.underline");
  if (type == "StrikeOut")
    return ui.text("editor.strike");
  if (type == "Ink")
    return ui.text("editor.ink");
  if (type == "FreeText")
    return ui.text("editor.box");
  if (type == "Polygon")
    return ui.text("shape.polygon");
  if (type == "PolyLine")
    return ui.text("shape.polyline");
  if (type == "Stamp")
    return ui.text("stamp.title");
  if (type == "Line")
    return ui.text("editor.line");
  if (type == "Link")
    return ui.text("editor.link");
  if (type == "Circle")
    return ui.text("editor.circle");
  if (type == "Square")
    return ui.text("editor.square");
  if (type == "Redact")
    return ui.text("action.redact");
  if (type == "Widget")
    return ui.text("inspector.forms");
  return ui.text("editor.annotation");
}

const char* annotation_label(const doc::AnnotationInfo& item, const UiText& ui) {
  if (item.measure)
    return ui.text(item.subtype == "Line" ? "measure.distance" : "measure.area");
  if (!item.callout.empty())
    return ui.text("shape.callout");
  if (item.stamp_name == "Custom")
    return ui.text("stamp.image");
  if (item.subtype == "Line" && (item.line_endings[0] == doc::LineEnding::OpenArrow ||
                                 item.line_endings[1] == doc::LineEnding::OpenArrow ||
                                 item.line_endings[0] == doc::LineEnding::ClosedArrow ||
                                 item.line_endings[1] == doc::LineEnding::ClosedArrow))
    return ui.text("shape.arrow");
  return annotation_label(item.subtype, ui);
}

// All twelve Latin faces use WinAnsi. Symbol and Zapf have native encodings.
bool needs_fallback(std::string_view text, std::string_view name) {
  static const auto latin = doc::builtin_font("Helvetica");
  static const auto symbol = doc::builtin_font("Symbol");
  static const auto zapf = doc::builtin_font("ZapfDingbats");
  const auto& font = name == "Symbol" ? symbol : name == "ZapfDingbats" ? zapf : latin;
  while (!text.empty()) {
    const auto end = text.find_first_of("\r\n\t");
    if (font && !font.value().can_encode(text.substr(0, end)))
      return true;
    if (end == text.npos)
      break;
    text.remove_prefix(end + 1);
  }
  return false;
}

std::string font_label(const doc::SystemFontInfo& face, std::string_view filter) {
  const bool by_name = font_matches(face.display_name, filter);
  for (const auto& alias : face.localized_names) {
    // UTF-8 leading bytes for kana and common Han characters (U+3000..U+9FFF).
    const bool cjk =
        std::ranges::any_of(alias, [](unsigned char c) { return c >= 0xe3 && c <= 0xe9; });
    if (by_name ? cjk : font_matches(alias, filter))
      return face.display_name + "   " + alias;
  }
  return face.display_name;
}

void field_label(const UiText& ui, const char* key) {
  const float start = ImGui::GetCursorPosX();
  ImGui::AlignTextToFramePadding();
  ImGui::TextUnformatted(ui.text(key));
  ImGui::SameLine(start + ImGui::GetFontSize() * 6.5f);
  ImGui::SetNextItemWidth(-1);
}

void font_picker(std::optional<doc::FontSpec>& font, std::string& filter, const UiText& ui,
                 std::optional<std::string_view> current = {}) {
  static const auto builtins = doc::builtin_font_names();
  const auto* fonts = system_fonts();
  std::string preview = ui.text("editor.keep_font");
  if (font) {
    preview = font->name;
  } else if (current && !current->empty()) {
    auto name = *current;
    if (name.size() > 7 && name[6] == '+')
      name.remove_prefix(7);
    preview = name;
  }
  field_label(ui, "editor.font");
  const float em = ImGui::GetFontSize();
  const ImVec2 size{20 * em, std::min(31 * em, ImGui::GetIO().DisplaySize.y * .65f)};
  ImGui::SetNextWindowSizeConstraints(size, size);
  if (!ImGui::BeginCombo("##font", preview.c_str(), ImGuiComboFlags_PopupAlignLeft)) {
    ImGui::SetItemTooltip("%s", preview.c_str());
    return;
  }

  const bool opening = ImGui::IsWindowAppearing();
  if (opening) {
    filter.clear();
    ImGui::SetKeyboardFocusHere();
  }
  ImGui::SetNextItemWidth(-1);
  const bool changed = ImGui::InputTextWithHint("##search", ui.text("editor.find_font"), &filter);
  // Keep the search field pinned while scrolling a large system catalog.
  if (ImGui::BeginChild("font_rows")) {
    if (opening || changed)
      ImGui::SetScrollY(0);
    if (current && ImGui::Selectable(ui.label("editor.keep_font").c_str(), !font)) {
      font.reset();
      ImGui::CloseCurrentPopup();
    }
    bool any = false;
    for (auto name : builtins) {
      if (!font_matches(name, filter))
        continue;
      if (!std::exchange(any, true))
        ImGui::SeparatorText(ui.text("editor.builtin_fonts"));
      const bool active = font && font->kind == doc::FontKind::Builtin && font->name == name;
      if (ImGui::Selectable(name.data(), active)) {
        font = doc::FontSpec{.name = std::string(name)};
        ImGui::CloseCurrentPopup();
      }
    }
    ImGui::SeparatorText(ui.text("editor.system_fonts"));
    if (!fonts) {
      ImGui::TextDisabled("%s", ui.text("editor.loading_fonts"));
    } else {
      std::vector<std::size_t> matches;
      if (!filter.empty()) {
        for (std::size_t i = 0; i < fonts->size(); ++i)
          if (font_matches((*fonts)[i], filter))
            matches.push_back(i);
      }
      const auto count = filter.empty() ? fonts->size() : matches.size();
      if (!count)
        ImGui::TextDisabled("%s", ui.text("inspector.no_matches"));
      ImGuiListClipper rows;
      rows.Begin(static_cast<int>(count));
      while (rows.Step()) {
        for (int i = rows.DisplayStart; i < rows.DisplayEnd; ++i) {
          const auto pos = static_cast<std::size_t>(i);
          const auto& face = (*fonts)[filter.empty() ? pos : matches[pos]];
          const bool active = font && font->kind == doc::FontKind::System &&
                              font->file_path == face.file_path &&
                              font->face_index == face.face_index;
          const auto label = font_label(face, filter);
          ImGui::PushID(i);
          if (ImGui::Selectable(label.c_str(), active)) {
            font = doc::FontSpec{doc::FontKind::System, face.display_name, face.file_path,
                                 face.face_index};
            ImGui::CloseCurrentPopup();
          }
          ImGui::SetItemTooltip("%s", label.c_str());
          ImGui::PopID();
        }
      }
    }
  }
  ImGui::EndChild();
  ImGui::EndCombo();
}

void palette(EditorStyle& style, const UiText& ui) {
  constexpr unsigned colors[]{0xf7ca36, 0xf06e38, 0xea374d, 0xa068f5, 0x2879ed, 0x13b596, 0x172436};
  field_label(ui, "editor.color");
  const float gap = 4 * ImGui::GetStyle().FontScaleDpi;
  const float height = ImGui::GetFrameHeight();
  const float side = std::floor(
      std::min(height, (ImGui::GetContentRegionAvail().x - height) / std::size(colors) - gap));
  for (unsigned c : colors) {
    ImGui::PushID(static_cast<int>(c));
    const std::array<float, 3> rgb{static_cast<float>(c >> 16) / 255,
                                   static_cast<float>((c >> 8) & 255) / 255,
                                   static_cast<float>(c & 255) / 255};
    if (ImGui::ColorButton("##preset", {rgb[0], rgb[1], rgb[2], 1},
                           ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoDragDrop,
                           {side, side}))
      style.color = rgb;
    ImGui::PopID();
    ImGui::SameLine(0, gap);
  }
  ImGui::ColorEdit3("##custom", style.color.data(),
                    ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoOptions |
                        ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoDragDrop);
  const auto p = ImGui::GetItemRectMin();
  const auto& rgb = style.color;
  const auto ink =
      .3f * rgb[0] + .6f * rgb[1] + .1f * rgb[2] > .55f ? IM_COL32_BLACK : IM_COL32_WHITE;
  const float x = p.x + height / 2, y = p.y + height / 2, r = height * .2f;
  auto* draw = ImGui::GetWindowDrawList();
  draw->AddLine({x - r, y}, {x + r, y}, ink, height * .07f);
  draw->AddLine({x, y - r}, {x, y + r}, ink, height * .07f);
  ImGui::SetItemTooltip("%s", ui.text("editor.color"));
}

struct StyleControls {
  bool opacity = false;
  const char* stroke = nullptr;
  bool font = false;
};

void dimensions(EditorStyle& style, StyleControls controls, const UiText& ui) {
  const auto field = [&](const char* key, float& value, float low, float high, const char* format) {
    field_label(ui, key);
    ImGui::PushID(key);
    ImGui::SliderFloat("##value", &value, low, high, format, ImGuiSliderFlags_AlwaysClamp);
    ImGui::PopID();
  };
  if (controls.opacity) {
    float percent = style.opacity * 100;
    field("editor.opacity", percent, 0, 100, "%.0f%%");
    if (percent != style.opacity * 100)
      style.opacity = percent / 100;
  }
  if (controls.stroke)
    field(controls.stroke, style.width, 0, 16, "%.1f pt");
  if (controls.font)
    field("editor.size", style.size, 4, 96, "%.1f pt");
}

void scale_editor(doc::MeasureScale& value, const UiText& ui) {
  field_label(ui, "measure.unit");
  if (ImGui::BeginCombo("##units", value.unit.c_str())) {
    for (const auto* unit : {"pt", "mm", "cm", "in", "m"})
      if (ImGui::Selectable(unit, value.unit == unit))
        value.unit = unit;
    ImGui::EndCombo();
  }
  field_label(ui, "measure.scale");
  ImGui::InputDouble("##ratio", &value.ratio, 0, 0, "%.8g");
  if (!std::isfinite(value.ratio) || value.ratio <= 0)
    ImGui::TextColored({.9f, .35f, .3f, 1}, "%s", ui.text("Invalid measurement scale"));
  else
    ImGui::TextDisabled("%s", ui.text("measure.hint"));
}

void shape_editor(ShapeStyle& value, bool line, bool polyline, bool callout, bool closed,
                  const UiText& ui) {
  if (line || polyline || callout) {
    constexpr std::array keys{"shape.none", "shape.open", "shape.closed", "shape.round",
                              "shape.diamond"};
    for (std::size_t i = 0; i < (callout ? 1u : 2u); ++i) {
      field_label(ui, callout ? "shape.tip" : i ? "shape.end" : "shape.start");
      auto& end = value.endings[i];
      if (ImGui::BeginCombo(i ? "##end" : "##start",
                            ui.text(keys[static_cast<std::size_t>(end)]))) {
        for (std::size_t j = callout ? 1u : 0u; j < keys.size(); ++j)
          if (ImGui::Selectable(ui.text(keys[j]), static_cast<std::size_t>(end) == j))
            end = static_cast<doc::LineEnding>(j);
        ImGui::EndCombo();
      }
    }
  }
  if (closed || polyline || callout) {
    field_label(ui, "shape.fill");
    ImGui::Checkbox("##fill", &value.fill);
    if (value.fill) {
      ImGui::SameLine();
      ImGui::ColorEdit3("##interior", value.interior.data(), ImGuiColorEditFlags_NoInputs);
    }
  }
  if (closed || polyline) {
    field_label(ui, "shape.cloud");
    bool cloudy = value.cloudy > 0;
    if (ImGui::Checkbox("##cloud", &cloudy))
      value.cloudy = cloudy ? 1.5f : 0;
    if (cloudy) {
      field_label(ui, "shape.intensity");
      ImGui::SliderFloat("##cloudiness", &value.cloudy, .1f, 2.f, "%.1f",
                         ImGuiSliderFlags_AlwaysClamp);
    }
  }
}

enum class LinkAction { None, Go, Pick };

bool point_input(const char* key, double& value, bool second, const UiText& ui) {
  if (second)
    ImGui::SameLine();
  const auto start = ImGui::GetCursorPosX();
  const float label = ImGui::GetFontSize() * 1.6f;
  const float available = ImGui::GetContentRegionAvail().x;
  const float field = second ? available : (available - ImGui::GetStyle().ItemSpacing.x) * .5f;
  ImGui::AlignTextToFramePadding();
  ImGui::TextUnformatted(ui.text(key));
  ImGui::SameLine(start + label);
  ImGui::SetNextItemWidth(field - label);
  ImGui::PushID(key);
  const bool changed = ImGui::InputDouble("##point", &value, 0, 0, "%.2f");
  ImGui::PopID();
  return changed;
}

LinkAction link_editor(LinkTarget& target, int pages, bool focus, const UiText& ui) {
  field_label(ui, "editor.link_target");
  if (ImGui::BeginCombo("##target",
                        ui.text(target.link_is_page ? "editor.link_page" : "editor.link_url"))) {
    for (const bool page : {false, true}) {
      if (ImGui::Selectable(ui.label(page ? "editor.link_page" : "editor.link_url").c_str(),
                            target.link_is_page == page)) {
        target.link_is_page = page;
        focus = true;
      }
    }
    ImGui::EndCombo();
  }
  field_label(ui, target.link_is_page ? "editor.target_page" : "editor.url");
  if (focus)
    ImGui::SetKeyboardFocusHere();
  if (!target.link_is_page) {
    ImGui::InputTextWithHint("##url", "https://...", &target.uri,
                             ImGuiInputTextFlags_AutoSelectAll);
    return LinkAction::None;
  }
  const float button = 3.5f * ImGui::GetFontSize();
  const auto total = "/ " + std::to_string(pages);
  ImGui::SetNextItemWidth(-button - ImGui::CalcTextSize(total.c_str()).x -
                          2 * ImGui::GetStyle().ItemSpacing.x);
  ImGui::InputInt("##page", &target.dest_page, 0, 0,
                  ImGuiInputTextFlags_AutoSelectAll | ImGuiInputTextFlags_ParseEmptyRefVal);
  ImGui::SameLine();
  ImGui::TextDisabled("%s", total.c_str());
  ImGui::SameLine();
  const bool go = ImGui::Button(ui.label("editor.go").c_str(), {button, 0});
  ImGui::SetItemTooltip("%s", ui.text("editor.go_hint"));
  if (target.dest_page < 1 || target.dest_page > pages)
    ImGui::TextColored({.9f, .35f, .3f, 1}, "%s", ui.diagnostic("Page index out of range").c_str());
  using doc::FitMode;
  auto& view = target.view;
  field_label(ui, "editor.target_view");
  const char* preview = view.mode == FitMode::XYZ   ? ui.text("editor.exact")
                        : view.mode == FitMode::Fit ? ui.text("editor.whole")
                                                    : ui.text("editor.keep_view");
  if (ImGui::BeginCombo("##view", preview)) {
    for (auto mode : {FitMode::Fit, FitMode::XYZ}) {
      const auto key = mode == FitMode::Fit ? "editor.whole" : "editor.exact";
      if (ImGui::Selectable(ui.label(key).c_str(), view.mode == mode) && mode != view.mode) {
        view = {.mode = mode};
        if (mode == FitMode::XYZ)
          view.left = view.top = 0;
      }
    }
    ImGui::EndCombo();
  }
  if (view.mode == FitMode::XYZ) {
    ImGui::PushID("destination");
    double x = view.left.value_or(0), y = view.top.value_or(0);
    if (point_input("editor.x", x, false, ui))
      view.left = x;
    if (point_input("editor.y", y, true, ui))
      view.top = y;
    field_label(ui, "editor.zoom");
    double percent = view.zoom.value_or(0) * 100;
    if (ImGui::InputDouble("##zoom", &percent, 0, 0, "%.2f"))
      view.zoom = percent > 0 ? std::optional(percent / 100) : std::nullopt;
    ImGui::TextDisabled("%s", ui.text("editor.zoom_hint"));
    const bool pick = ImGui::Button(ui.label("editor.pick_target").c_str(), {-1, 0});
    ImGui::PopID();
    if (pick)
      return LinkAction::Pick;
  }
  return go ? LinkAction::Go : LinkAction::None;
}

void geometry(content::Rect& r, bool resize, const UiText& ui) {
  double w = r.width(), h = r.height();
  bool changed = point_input("editor.x", r.x0, false, ui);
  changed |= point_input("editor.y", r.y0, true, ui);
  if (resize) {
    changed |= point_input("editor.w", w, false, ui);
    changed |= point_input("editor.h", h, true, ui);
  }
  if (changed) {
    r.x1 = r.x0 + w;
    r.y1 = r.y0 + h;
  }
}

}  // namespace

void stamp_font_picker(doc::FontSpec& font, std::string& filter, const UiText& ui) {
  std::optional<doc::FontSpec> selected = font;
  font_picker(selected, filter, ui);
  font = std::move(*selected);
}

void Editor::properties(StudioController& model, Status& status, const UiText& ui) {
  if (!selected_) {
    ImGui::TextDisabled("%s", ui.text("editor.pick"));
    return;
  }
  const auto item = *selected_;
  const bool annotation = item.kind == Element::Annotation, text = item.kind == Element::Text;
  const bool paragraph = item.kind == Element::Paragraph;
  const bool stamp_item = subtype_ == "Stamp";
  const bool custom = stamp_item && fields_.stamp_name == "Custom";
  const auto* title = annotation ? annotation_label(annotations_->value()[item.id], ui)
                                 : ui.text(paragraph ? "editor.paragraph"
                                           : text    ? "editor.text"
                                                     : "editor.image");
  ImGui::SeparatorText(title);
  if (!can_edit()) {
    ImGui::TextDisabled("/%s", subtype_.c_str());
    return;
  }
  ImGui::PushID("selected");
  ImGui::PushID(static_cast<int>(item.id));
  const bool focus = std::exchange(focus_text_, false);
  if (focus)
    ImGui::SetScrollY(0);
  if (!annotation && !paragraph && !objects_->value()[item.id].form_path.empty())
    ImGui::TextDisabled("%s", ui.text("editor.in_form"));
  if (item.kind == Element::Image) {
    const auto& obj = objects_->value()[item.id];
    ImGui::TextDisabled("%u x %u px", obj.pixel_width, obj.pixel_height);
  } else if (subtype_ == "Link") {
    const auto action = link_editor(fields_.link, static_cast<int>(model.page_count()), focus, ui);
    if (action == LinkAction::Pick) {
      begin_pick();
      ImGui::PopID();
      ImGui::PopID();
      return;
    }
    if (action == LinkAction::Go)
      go_to_link(model, status);
    ImGui::SeparatorText(ui.text("editor.link_area"));
    palette(fields_.style, ui);
    dimensions(fields_.style, {.stroke = "editor.link_stroke"}, ui);
  } else {
    if (stamp_item) {
      const auto it = std::ranges::find(stamp_names, fields_.stamp_name);
      const auto* preview =
          it == stamp_names.end() ? fields_.stamp_name.c_str()
          : custom ? ui.text("stamp.image")
                   : ui.text(stamp_keys[static_cast<std::size_t>(it - stamp_names.begin())]);
      field_label(ui, "editor.style");
      if (ImGui::BeginCombo("##stamp", preview)) {
        for (std::size_t i = 0; i < static_cast<std::size_t>(Stamp::Custom); ++i) {
          if (ImGui::Selectable(ui.text(stamp_keys[i]), fields_.stamp_name == stamp_names[i])) {
            fields_.stamp_name = stamp_names[i];
            fields_.text = ui.tr(stamp_keys[i]);
            fields_.style.color = stamps_[i].color;
          }
        }
        ImGui::EndCombo();
      }
    }
    if (paragraph) {
      ImGui::TextUnformatted(ui.text("editor.text_label"));
      if (focus)
        ImGui::SetKeyboardFocusHere();
      ImGui::InputTextMultiline("##text", &draft_text(), {-1, ImGui::GetTextLineHeight() * 7.5f},
                                ImGuiInputTextFlags_WordWrap);
    } else {
      if (fields_.scale) {
        scale_editor(*fields_.scale, ui);
        ImGui::TextWrapped("%s", measurement_text(fields_.points, *fields_.scale, ui).c_str());
      } else {
        field_label(ui, text || subtype_ == "FreeText" ? "editor.text_label" : "editor.content");
        if (focus)
          ImGui::SetKeyboardFocusHere();
        if (text)
          ImGui::InputText("##text", &draft_text());
        else
          ImGui::InputTextMultiline("##text", &draft_text(),
                                    {-1, ImGui::GetTextLineHeight() * 3.2f},
                                    ImGuiInputTextFlags_WordWrap);
      }
      if (annotation) {
        field_label(ui, "inspector.meta.author");
        ImGui::InputText("##author", &fields_.author);
      }
    }
    if (paragraph || text || subtype_ == "FreeText")
      font_picker(font_choice(), font_filter_, ui, current_font());
    if (subtype_ == "FreeText" && fields_.points.empty()) {
      const auto& chosen = fields_.font;
      const bool embedded = chosen ? chosen->kind == doc::FontKind::System
                                   : annotations_->value()[item.id].font_is_composite;
      if (!embedded && needs_fallback(fields_.text, chosen ? chosen->name : current_font()))
        ImGui::TextWrapped("%s", ui.text("editor.glyphs"));
    }
    if (!custom)
      palette(fields_.style, ui);
    const bool stroke = annotation && !custom && subtype_ != "Text" && subtype_ != "Highlight";
    dimensions(fields_.style,
               {.opacity = annotation,
                .stroke = stroke ? "editor.stroke" : nullptr,
                .font = paragraph || text || subtype_ == "FreeText"},
               ui);
    shape_editor(fields_.shape, subtype_ == "Line", subtype_ == "PolyLine",
                 subtype_ == "FreeText" && !fields_.points.empty(),
                 subtype_ == "Square" || subtype_ == "Circle" || subtype_ == "Polygon", ui);
    if (!fields_.points.empty() && ImGui::TreeNode(ui.label("shape.points").c_str())) {
      ImGuiListClipper rows;
      rows.Begin(static_cast<int>(fields_.points.size()));
      while (rows.Step()) {
        for (int i = rows.DisplayStart; i < rows.DisplayEnd; ++i) {
          ImGui::PushID(i);
          auto& p = fields_.points[static_cast<std::size_t>(i)];
          point_input("editor.x", p[0], false, ui);
          point_input("editor.y", p[1], true, ui);
          ImGui::PopID();
        }
      }
      ImGui::TreePop();
    }
  }
  geometry(fields_.rect, !text, ui);
  if ((item.kind == Element::Image || stamp_item) &&
      ImGui::Button(ui.label("editor.replace").c_str(), {-1, 0})) {
    if (apply(model, status))
      replace_requested = true;
  }
  ImGui::BeginDisabled(!dirty());
  if (ImGui::Button(ui.label("inspector.apply").c_str()))
    apply(model, status);
  ImGui::SameLine();
  if (ImGui::Button(ui.label("inspector.reset").c_str()))
    fields_ = original_;
  ImGui::EndDisabled();
  ImGui::SameLine();
  if (ImGui::Button(ui.label("action.delete").c_str()))
    remove(model, item, status);
  ImGui::PopID();
  ImGui::PopID();
}

void Editor::elements(StudioController& model, Status& status, const UiText& ui) {
  ImGui::SeparatorText(ui.text("editor.elements"));
  field_label(ui, "editor.filter_label");
  ImGui::InputTextWithHint("##filter", ui.text("editor.filter"), &filter_,
                           ImGuiInputTextFlags_EscapeClearsAll);
  read_annotations(model);
  read_objects(model);
  const float height = ImGui::GetFrameHeight();
  const float gap = ImGui::GetStyle().ItemSpacing.y;
  const auto row = [&](Element item, std::string_view label, const std::array<double, 3>& rgb,
                       bool deletable) {
    ImGui::PushID(static_cast<int>(item.id));
    const auto a = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x - height - ImGui::GetStyle().ItemSpacing.x;
    const bool clicked = ImGui::Selectable("##item", selected_ == item, 0, {w, height});
    const auto end = label.find_first_of("\n\r");
    const auto line = label.substr(0, end);
    ImGui::PushClipRect(a, {a.x + w, a.y + height}, true);
    auto* draw = ImGui::GetWindowDrawList();
    const auto dot = ImGui::GetColorU32(
        {static_cast<float>(rgb[0]), static_cast<float>(rgb[1]), static_cast<float>(rgb[2]), 1});
    draw->AddCircleFilled({a.x + height * 0.4f, a.y + height / 2}, height * 0.19f, dot);
    draw->AddText({a.x + height * 0.9f, a.y + ImGui::GetStyle().FramePadding.y},
                  ImGui::GetColorU32(ImGuiCol_Text), line.data(), line.data() + line.size());
    ImGui::PopClipRect();
    ImGui::SetItemTooltip("%.*s", static_cast<int>(std::min(line.size(), std::size_t{256})),
                          line.data());
    bool erase = false;
    if (deletable) {
      ImGui::SameLine();
      erase = ImGui::Button("##delete", {height, height});
      const auto center = ImGui::GetItemRectMin();
      const auto cross =
          ImGui::GetColorU32(ImGui::IsItemHovered() ? ImGuiCol_Text : ImGuiCol_TextDisabled);
      const float l = height * .34f, h = height * .66f;
      draw->AddLine({center.x + l, center.y + l}, {center.x + h, center.y + h}, cross,
                    height * .065f);
      draw->AddLine({center.x + h, center.y + l}, {center.x + l, center.y + h}, cross,
                    height * .065f);
      ImGui::SetItemTooltip("%s", ui.text("action.delete"));
    }
    ImGui::PopID();
    if (clicked || erase) {
      // A reflow can renumber every subsequent run. apply() refreshes
      // revision_ on success, so compare with the original list snapshot.
      const auto row_revision = revision_;
      if (!apply(model, status) || model.revision() != row_revision)
        return true;
      if (erase)
        remove(model, item, status);
      else {
        activate(item.kind == Element::Paragraph ? Tool::Paragraph : Tool::EditObject);
        select(model, item);
        reveal = bounds();
        ImGui::SetScrollY(0);
      }
      return true;
    }
    return false;
  };
  // Avoid building a label for every run on a dense page. The clipper only
  // visits visible rows. Allocate an index map only while a filter is active.
  auto group = [&](const char* key, const auto& result, auto matches, auto draw) {
    if (!result) {
      if constexpr (requires { result.error(); })
        ImGui::TextWrapped("%s", ui.error(result.error()).c_str());
      return false;
    }
    const auto& list = result.value();
    std::vector<std::size_t> indices;
    if (!filter_.empty()) {
      for (std::size_t i = 0; i < list.size(); ++i)
        if (matches(list[i]))
          indices.push_back(i);
    }
    const auto count = filter_.empty() ? list.size() : indices.size();
    const auto title = std::string(ui.text(key)) + "   " + std::to_string(count) + "###" + key;
    if (!ImGui::CollapsingHeader(title.c_str(), ImGuiTreeNodeFlags_DefaultOpen))
      return false;
    ImGui::PushID(key);
    ImGuiListClipper rows;
    rows.Begin(static_cast<int>(count), height + gap);
    while (rows.Step()) {
      for (auto i = rows.DisplayStart; i < rows.DisplayEnd; ++i) {
        const auto index = static_cast<std::size_t>(i);
        if (draw(list[filter_.empty() ? index : indices[index]])) {
          ImGui::PopID();
          return true;
        }
      }
    }
    ImGui::PopID();
    return false;
  };
  auto contains = [&](std::string_view s) { return s.find(filter_) != s.npos; };
  if (group(
          "editor.annotations", *annotations_,
          [&](const auto& item) {
            return contains(annotation_label(item, ui)) || link_matches(item, filter_, ui) ||
                   (item.contents && contains(*item.contents)) ||
                   (item.author && contains(*item.author));
          },
          [&](const auto& a) {
            std::string label = annotation_label(a, ui);
            if (a.subtype == "Link" && a.dest_page)
              label += "   " + link_page_label(*a.dest_page, ui);
            else if (a.subtype == "Link" && a.uri)
              label += "   " + *a.uri;
            else if (a.contents && !a.contents->empty())
              label += "   " + *a.contents;
            return row({Element::Annotation, a.index}, label,
                       a.color_rgb.value_or(std::array{0.6, 0.65, 0.72}), a.subtype != "Widget");
          }))
    return;
  if (*objects_) {
    read_paragraphs(model);
    if (group(
            "editor.paragraphs", paragraphs_,
            [&](const auto& para) { return contains(para.text) || contains(para.font_name); },
            [&](const auto& para) {
              return row({Element::Paragraph, para.id}, para.text, para.color_rgb, true);
            }))
      return;
  }
  group(
      "editor.objects", *objects_,
      [&](const auto& obj) {
        return contains(obj.text) || contains(obj.resource_name) ||
               contains(ui.text(obj.kind == content::PageObjectKind::Text ? "editor.text"
                                                                          : "editor.image"));
      },
      [&](const auto& obj) {
        if (obj.kind == content::PageObjectKind::Text)
          return row({Element::Text, obj.id}, obj.text, {0.58, 0.69, 0.84}, true);
        const auto label = std::string(ui.text("editor.image")) + "   " + obj.resource_name;
        return row({Element::Image, obj.id}, label, {0.18, 0.78, 0.68}, true);
      });
}

bool Editor::finish_input(StudioController& model, Status& status) {
  if (!dirty() ||
      ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel))
    return true;
  const auto& io = ImGui::GetIO();
  const bool outside = !panel_.contains(io.MousePos.x, io.MousePos.y);
  const bool navigate =
      !io.WantTextInput && !ImGui::IsAnyItemActive() &&
      (ImGui::IsKeyPressed(ImGuiKey_PageUp) || ImGui::IsKeyPressed(ImGuiKey_PageDown) ||
       ImGui::IsKeyPressed(ImGuiKey_LeftArrow) || ImGui::IsKeyPressed(ImGuiKey_RightArrow));
  if (navigate ||
      (outside && (ImGui::IsMouseClicked(ImGuiMouseButton_Left) || io.MouseWheel != 0))) {
    if (!apply(model, status)) {
      show_panel = true;
      return false;
    }
  }
  return true;
}

void Editor::draw(StudioController& model, Status& status, const UiText& ui) {
  synchronize(model);
  if (!model.page_count())
    return;
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {6 * dpi, 6 * dpi});
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {7 * dpi, 4 * dpi});
  const bool measuring = measure_tool(tool);
  const bool vertices = tool == Tool::PolyLine || tool == Tool::Polygon || tool == Tool::Area;
  const bool custom = tool == Tool::Stamp && stamp == Stamp::Custom;
  const bool settings = review_tool(tool) || tool == Tool::TextBox || tool == Tool::Highlight ||
                        tool == Tool::Ink || tool == Tool::Comment || tool == Tool::Link;
  if (settings && ImGui::CollapsingHeader(ui.label("editor.settings").c_str(),
                                          ImGuiTreeNodeFlags_DefaultOpen)) {
    if (review_tool(tool)) {
      const char* key = tool == Tool::Distance ? "measure.distance"
                        : tool == Tool::Area   ? "measure.area"
                        : tool == Tool::Stamp
                            ? (custom ? "stamp.image" : stamp_keys[static_cast<std::size_t>(stamp)])
                        : tool == Tool::Line      ? "editor.line"
                        : tool == Tool::Arrow     ? "shape.arrow"
                        : tool == Tool::Rectangle ? "editor.square"
                        : tool == Tool::Ellipse   ? "editor.circle"
                        : tool == Tool::Polygon   ? "shape.polygon"
                        : tool == Tool::PolyLine  ? "shape.polyline"
                                                  : "shape.callout";
      ImGui::SeparatorText(ui.text(key));
      const auto hint = vertices                 ? "shape.vertices"
                        : tool == Tool::Stamp    ? "editor.image_hint"
                        : tool == Tool::Callout  ? "shape.leader"
                        : tool == Tool::Distance ? "measure.drag"
                                                 : "shape.draw";
      ImGui::TextWrapped("%s", ui.text(hint));
      if (measuring)
        scale_editor(measure_scale, ui);
    }
    if (tool == Tool::TextBox || tool == Tool::Callout)
      font_picker(text_font_, font_filter_, ui);
    if (tool == Tool::Highlight) {
      field_label(ui, "editor.style");
      if (ImGui::BeginCombo("##style", annotation_label(markup_type(), ui))) {
        for (auto [type, key] : {std::pair{Markup::Highlight, "editor.highlight"},
                                 std::pair{Markup::Underline, "editor.underline"},
                                 std::pair{Markup::StrikeOut, "editor.strike"}}) {
          if (ImGui::Selectable(ui.label(key).c_str(), markup == type) && apply(model, status)) {
            markup = type;
            activate(Tool::Highlight);
          }
        }
        ImGui::EndCombo();
      }
    }
    if (!custom)
      palette(style(), ui);
    const bool stroke = (review_tool(tool) && !custom) || tool == Tool::Ink ||
                        tool == Tool::TextBox ||
                        (tool == Tool::Highlight && markup != Markup::Highlight);
    dimensions(style(),
               {.opacity = tool != Tool::Link,
                .stroke = tool == Tool::Link ? "editor.link_stroke"
                          : stroke           ? "editor.stroke"
                                             : nullptr,
                .font = tool == Tool::TextBox || tool == Tool::Callout},
               ui);
    if (shape_tool(tool))
      shape_editor(shapes, tool == Tool::Line || tool == Tool::Arrow, tool == Tool::PolyLine,
                   tool == Tool::Callout,
                   tool == Tool::Polygon || tool == Tool::Rectangle || tool == Tool::Ellipse, ui);
    if (measuring || vertices) {
      if (measuring && review.points.size() >= 2)
        ImGui::TextWrapped("%s", measurement_text(review.points, measure_scale, ui).c_str());
      ImGui::BeginDisabled(review.points.size() <
                           (tool == Tool::Distance || tool == Tool::PolyLine ? 2u : 3u));
      const bool place =
          ImGui::Button(ui.label(measuring ? "measure.place" : "shape.finish").c_str(), {-1, 0});
      ImGui::EndDisabled();
      if (place)
        place_review(model, status, ui);
      if (!review.points.empty() && ImGui::Button(ui.label("shape.clear").c_str(), {-1, 0}))
        review = {};
    }
  }
  // Ctrl+S and canvas clicks read the draft before ImGui deactivates the
  // focused input. Keep numeric targets and geometry current while typing.
  ImGui::PushItemFlag(ImGuiItemFlags_LiveEditOnInputScalar, true);
  if (!review_tool(tool) || selected_)
    properties(model, status, ui);
  ImGui::PopItemFlag();
  if (!picking() && model.revision() == revision_ && model.current_page() == page_)
    elements(model, status, ui);
  const auto pos = ImGui::GetWindowPos(), size = ImGui::GetWindowSize();
  panel_ = {pos.x, pos.y, pos.x + size.x, pos.y + size.y};
  ImGui::PopStyleVar(2);
}

}  // namespace vellum::studio
