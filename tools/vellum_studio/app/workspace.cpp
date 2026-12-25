#include "studio_ui.hpp"

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <utility>

#include "../../../src/common/files.hpp"

namespace vellum::studio {
namespace fs = std::filesystem;

bool StudioUi::DocumentTab::dirty() const {
  return model.is_modified() || !model.pending_redactions().empty() || inspector.has_drafts() ||
         editor.dirty() || editor.picking();
}

void StudioUi::DocumentTab::configure(const Preferences& prefs) {
  model.set_zoom_mode(prefs.zoom_mode);
  model.set_dpi(prefs.dpi);
  model.set_dpi_auto(prefs.dpi_auto);
  viewport.set_layout_mode(prefs.page_layout_mode);
}

std::optional<std::size_t> StudioUi::find_tab(const fs::path& path) const {
  // equivalent also covers hard links and case-insensitive paths. Fall back
  // to normalized paths when a file has been removed since opening it.
  std::error_code ec;
  auto canonical = fs::weakly_canonical(path, ec);
  if (ec)
    canonical = path.lexically_normal();
  for (std::size_t i = 0; i < tabs_.size(); ++i) {
    const auto& other = tabs_[i]->model.file_path();
    if (path == other || fs::equivalent(path, other, ec))
      return i;
    const auto normalized = fs::weakly_canonical(other, ec);
    if (!ec && normalized == canonical)
      return i;
  }
  return {};
}

void StudioUi::activate_tab(std::size_t index) {
  active_tab_ = index;
  reveal_tab_ = true;
  if (window_) {
    const auto title =
        tabs_.empty() ? "Vellum Studio" : tab().model.display_name() + " - Vellum Studio";
    glfwSetWindowTitle(window_, title.c_str());
  }
}

bool StudioUi::open_tab(bool retry) {
  if (auto index = find_tab(path_)) {
    clear_password();
    activate_tab(*index);
  } else {
    auto next = std::make_unique<DocumentTab>();
    next->configure(preferences());
    const auto opened = next->model.open_file(path_, password_.data());
    clear_password();
    if (!opened) {
      if (retry) {
        modal_error_.error(opened.error());
      } else if (next->model.needs_password()) {
        popup_ = Popup::Password;
        modal_error_.set("dialog.enter_password", files::utf8(path_.filename()));
      } else {
        tab().status.error(opened.error());
      }
      return false;
    }
    next->id = next_id_++;
    tabs_.push_back(std::move(next));
    activate_tab(tabs_.size() - 1);
  }
  prefs_.remember_file(path_);
  return true;
}

void StudioUi::open(const fs::path& path, std::string_view query) {
  clear_password();
  modal_error_.clear();
  path_ = path;
  if (open_tab() && !query.empty())
    tab().inspector.set_query(query);
}

void StudioUi::request_close() {
  confirm_close(Action::Exit);
}

void StudioUi::confirm_close(Action action, std::optional<std::size_t> index) {
  action_ = action;
  closing_tab_ = index.value_or(active_tab_);
  const bool dirty =
      action == Action::Exit
          ? std::ranges::any_of(tabs_, [](const auto& entry) { return entry->dirty(); })
          : tabs_[closing_tab_]->dirty();
  if (dirty)
    popup_ = Popup::Discard;
  else
    dispatch();
}

void StudioUi::close_tab() {
  if (tabs_.size() == 1) {
    home_.configure(preferences());
    home_.status.clear();
  }
  tabs_.erase(tabs_.begin() + static_cast<std::ptrdiff_t>(closing_tab_));
  if (closing_tab_ < active_tab_)
    --active_tab_;
  activate_tab(tabs_.empty() ? 0 : std::min(active_tab_, tabs_.size() - 1));
}

void StudioUi::show_print() {
  if (!tab().model.page_count() || tab().editor.picking() ||
      !tab().editor.apply(tab().model, tab().status))
    return;
  if (tab().inspector.has_drafts() || !tab().model.pending_redactions().empty()) {
    tab().status.set("status.pending_edits");
    return;
  }
  print_ = {};
  popup_ = Popup::Print;
}

void StudioUi::begin_crop(content::Rect rect) {
  if (tab().editor.apply(tab().model, tab().status))
    tab().editor.begin_crop(tab().model, rect);
}

void StudioUi::tab_bar(float height) {
  const float unit = scale_;
  const float width = ImGui::GetContentRegionAvail().x;
  const float side = height - 6 * unit;
  const float gap = 4 * unit;
  const float space = std::max(side, width - side - 28 * unit);
  const bool overflow = static_cast<float>(tabs_.size()) * 142 * unit > space;
  const auto slots =
      overflow
          ? static_cast<std::size_t>(std::max(1.f, std::floor((space - 2 * side) / (142 * unit))))
          : tabs_.size();
  if (std::exchange(reveal_tab_, false)) {
    if (active_tab_ < first_tab_)
      first_tab_ = active_tab_;
    if (active_tab_ >= first_tab_ + slots)
      first_tab_ = active_tab_ - slots + 1;
  }
  first_tab_ = std::min(first_tab_, tabs_.size() - slots);
  const float step =
      std::min(220 * unit, (space - (overflow ? 2 * side : 0)) / static_cast<float>(slots));
  auto* draw = ImGui::GetWindowDrawList();
  const auto origin = ImGui::GetCursorScreenPos();
  draw->AddRectFilled(origin, {origin.x + width, origin.y + height},
                      ImGui::GetColorU32(ImGuiCol_FrameBg));
  float x = 10 * unit;
  const auto control = [&](const char* label) {
    ImGui::SetCursorPos({x, gap});
    x += side + gap;
    return ImGui::Button(label, {side, side});
  };
  ImGui::PushID("document_tabs");
  if (overflow) {
    if (control("<") && first_tab_)
      --first_tab_;
    if (control(">") && first_tab_ + slots < tabs_.size())
      ++first_tab_;
  }
  std::optional<std::size_t> close;
  for (std::size_t i = first_tab_; i < first_tab_ + slots; ++i, x += step) {
    const auto& document = *tabs_[i];
    ImGui::PushID(static_cast<int>(document.id));
    ImGui::SetCursorPos({x, gap});
    const auto a = ImGui::GetCursorScreenPos();
    const ImVec2 b{a.x + std::max(side + 1, step - gap), origin.y + height};
    if (ImGui::InvisibleButton("select", {b.x - a.x - side, b.y - a.y}, ImGuiButtonFlags_EnableNav))
      activate_tab(i);
    const bool hovered = ImGui::IsItemHovered();
    if (hovered) {
      ImGui::SetItemTooltip("%s", files::utf8(document.model.file_path()).c_str());
      if (ImGui::IsMouseClicked(ImGuiMouseButton_Middle))
        close = i;
    }
    const bool selected = active_tab_ == i;
    if (selected || hovered) {
      draw->AddRectFilled(a, b, ImGui::GetColorU32(selected ? ImGuiCol_WindowBg : ImGuiCol_Button),
                          5 * unit, ImDrawFlags_RoundCornersTop);
    }
    if (selected) {
      draw->AddRectFilled({a.x + gap, a.y}, {b.x - gap, a.y + 2 * unit},
                          ImGui::GetColorU32(ImGuiCol_TextLink));
    }
    const float cy = (a.y + b.y) / 2;
    const auto label = (document.dirty() ? "* " : "") + document.model.display_name();
    draw->PushClipRect(a, {b.x - side, b.y}, true);
    draw->AddText({a.x + 11 * unit, cy - ImGui::GetFontSize() / 2},
                  ImGui::GetColorU32(selected ? ImGuiCol_Text : ImGuiCol_TextDisabled),
                  label.c_str());
    draw->PopClipRect();
    const float cx = b.x - side / 2;
    ImGui::SetCursorScreenPos({b.x - side, a.y});
    if (ImGui::InvisibleButton("close", {side, b.y - a.y}, ImGuiButtonFlags_EnableNav))
      close = i;
    ImGui::SetItemTooltip("%s (Ctrl+W)", ui_.text("menu.close"));
    if (ImGui::IsItemHovered())
      draw->AddCircleFilled({cx, cy}, 10 * unit, ImGui::GetColorU32(ImGuiCol_ButtonHovered));
    const auto ink = ImGui::GetColorU32(ImGuiCol_TextDisabled);
    for (const auto slope : {-1.f, 1.f})
      draw->AddLine({cx - gap, cy - slope * gap}, {cx + gap, cy + slope * gap}, ink, 1.35f * unit);
    ImGui::PopID();
  }
  if (control("+"))
    choose(Action::Open);
  ImGui::SetItemTooltip("%s (Ctrl+O)", ui_.text("menu.open"));
  ImGui::PopID();
  if (close)
    confirm_close(Action::Close, close);
}

}  // namespace vellum::studio
