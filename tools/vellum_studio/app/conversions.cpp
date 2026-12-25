#include <imgui.h>
#include <misc/cpp/imgui_stdlib.h>

#include <algorithm>
#include <chrono>

#include "../../../src/common/files.hpp"
#include "file_dialog.hpp"
#include "ocr_bridge.hpp"
#include "studio_ui.hpp"

namespace vellum::studio {

void StudioUi::create_pdf(StudioController::Input input,
                          std::span<const std::filesystem::path> paths) {
  auto next = std::make_unique<DocumentTab>();
  next->configure(preferences());
  auto result = next->model.create_pdf(input, paths, fit_images_);
  if (!result) {
    tab().status.error(result.error());
    return;
  }
  next->id = next_id_++;
  tabs_.push_back(std::move(next));
  activate_tab(tabs_.size() - 1);
}

void StudioUi::show_exports() {
  if (prepare_tool())
    popup_ = Popup::Exports;
}

void StudioUi::show_pdfa() {
  if (prepare_tool()) {
    blockers_.clear();
    popup_ = Popup::PdfA;
  }
}

void StudioUi::show_ocr() {
  if (prepare_tool())
    popup_ = Popup::Ocr;
}

void StudioUi::conversion_dialog(Popup popup) {
  const auto label = [&](const char* key) { return ImGui::Button(ui_.text(key)); };
  const auto section = [&](const char* key) { ImGui::SeparatorText(ui_.text(key)); };
  const auto text = [&](const char* key) { ImGui::TextWrapped("%s", ui_.text(key)); };
  if (popup == Popup::Images) {
    text("convert.images_help");
    if (label("convert.add")) {
      auto choice = file_dialog(ui_, false, "image", "menu.from_images", &images_);
      if (choice.path && !choice.path->empty())
        images_.push_back(*choice.path);
    }
    ImGui::SameLine();
    ImGui::Checkbox(ui_.text("convert.fit"), &fit_images_);
    if (ImGui::BeginChild("order", {0, 205 * scale_}, ImGuiChildFlags_Borders)) {
      for (std::size_t i = 0; i < images_.size(); ++i) {
        ImGui::PushID(static_cast<int>(i));
        ImGui::BeginDisabled(i == 0);
        if (label("convert.up"))
          std::swap(images_[i - 1], images_[i]);
        ImGui::EndDisabled();
        ImGui::SameLine();
        bool remove = label("convert.remove");
        ImGui::SameLine();
        ImGui::TextWrapped("%zu  %s", i + 1, files::utf8(images_[i].filename()).c_str());
        ImGui::PopID();
        if (remove) {
          images_.erase(images_.begin() + static_cast<std::ptrdiff_t>(i));
          break;
        }
      }
    }
    ImGui::EndChild();
    ImGui::BeginDisabled(images_.empty());
    if (label("convert.create")) {
      ImGui::CloseCurrentPopup();
      create_pdf(StudioController::Input::Images, images_);
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
  } else if (popup == Popup::Exports) {
    ImGui::TextWrapped("%s", tab().model.display_name().c_str());
    auto row = [&](const char* name, const char* explanation) {
      bool clicked = ImGui::Button(ui_.text(name), {242 * scale_, 34 * scale_});
      ImGui::SameLine();
      ImGui::AlignTextToFramePadding();
      text(explanation);
      if (clicked)
        ImGui::CloseCurrentPopup();
      return clicked;
    };
    section("convert.export");
    if (row("menu.html", "convert.html"))
      choose(Action::Html);
    if (row("menu.docx", "convert.docx"))
      choose(Action::Docx);
    if (row("menu.xlsx", "convert.xlsx"))
      choose(Action::Xlsx);
    section("convert.archive");
    if (row("menu.convert_pdfa", "convert.pdfa"))
      show_pdfa();
    if (row("menu.ocr", "convert.ocr"))
      show_ocr();
    ImGui::Separator();
  } else if (popup == Popup::PdfA) {
    text("convert.pdfa_help");
    if (!blockers_.empty()) {
      section("convert.blockers");
      if (ImGui::BeginChild("issues", {0, 180 * scale_}, ImGuiChildFlags_Borders)) {
        for (const auto& item : blockers_)
          ImGui::TextWrapped("%s", ui_.diagnostic(item.message).c_str());
      }
      ImGui::EndChild();
    } else if (label("convert.pdfa")) {
      ImGui::CloseCurrentPopup();
      choose(Action::PdfA);
    }
    if (blockers_.empty())
      ImGui::SameLine();
  } else if (popup == Popup::Ocr) {
    text("ocr.help");
    section("ocr.executable");
    ImGui::BeginDisabled(ocr_job_.valid());
    if (label("sign.browse")) {
      auto choice = file_dialog(ui_, false, "exe", "ocr.executable");
      if (choice.path && !choice.path->empty())
        prefs_.ocr_executable = files::utf8(*choice.path);
    }
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##engine", ui_.text("ocr.path"), &prefs_.ocr_executable);
    section("ocr.lang");
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##languages", "eng+chi_sim+jpn", &prefs_.ocr_languages);
    ImGui::EndDisabled();
    if (ocr_job_.valid()) {
      if (ocr_job_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
        text("ocr.running");
        return;
      }
      auto result = ocr_job_.get();
      if (tab().id != ocr_tab_ || tab().model.revision() != ocr_revision_)
        modal_error_.set("optimize.stale");
      else if (!result)
        modal_error_.set(result.error().code == ErrorCode::NotFound ? "ocr.missing" : "ocr.failed");
      else if (result.value().empty())
        modal_error_.set("ocr.empty");
      else if (auto added = tab().model.add_ocr(result.value()); !added)
        modal_error_.error(added.error());
      else {
        tab().status.set("ocr.done", std::to_string(result.value().size()));
        ImGui::CloseCurrentPopup();
        return;
      }
    }
    if (!modal_error_.empty())
      ImGui::TextWrapped("%s", modal_error_.render(ui_).c_str());
    if (label("ocr.run")) {
      modal_error_.clear();
      ocr_revision_ = tab().model.revision();
      ocr_tab_ = tab().id;
      ocr_job_ = std::async(std::launch::async, recognize_scans, *tab().model.document(),
                            files::native_path(prefs_.ocr_executable), prefs_.ocr_languages);
      return;
    }
    ImGui::SameLine();
  }
  if (label("action.cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
    modal_error_.clear();
    ImGui::CloseCurrentPopup();
  }
}

void Inspector::tags(StudioController& controller, Status& status, const UiText& ui) {
  const auto button = [&](const char* key) { return ImGui::Button(ui.text(key)); };
  const auto section = [&](const char* key) { ImGui::SeparatorText(ui.text(key)); };
  const auto applied = [&](Result<void> result) {
    if (!result)
      status.error(result.error());
    else {
      status.set("tags.updated");
      tag_dirty_ = false;
    }
  };
  if (!structure_) {
    structure_ = controller.structure_tree();
    if (*structure_) {
      const auto& tree = structure_->value();
      language_ = tree.lang.value_or("");
      depths_.assign(tree.nodes.size(), 0);
      page_indices_.clear();
      auto pages = doc::list_pages(*controller.document());
      if (pages)
        for (const auto& info : pages.value()) page_indices_[info.ref] = info.index;
      for (std::size_t i = 0; i < tree.nodes.size(); ++i) {
        for (auto child : tree.nodes[i].children) depths_[child] = depths_[i] + 1;
        if (!selected_node_ && tree.nodes[i].mapped_role == "Figure")
          selected_node_ = i;
      }
      if (selected_node_ >= tree.nodes.size())
        selected_node_ = 0;
      alt_ = tree.nodes.empty() ? "" : tree.nodes[selected_node_].alt.value_or("");
    }
  }
  if (!*structure_) {
    ImGui::TextWrapped("%s", ui.error(structure_->error()).c_str());
    return;
  }
  auto& tree = structure_->value();
  const auto& nodes = tree.nodes;
  const auto scale = ImGui::GetStyle().FontScaleDpi;
  section("tags.language");
  bool alt_dirty = !nodes.empty() && alt_ != nodes[selected_node_].alt.value_or("");
  ImGui::BeginDisabled(alt_dirty);
  ImGui::SetNextItemWidth(125 * scale);
  ImGui::InputTextWithHint("##Lang", "en-US", &language_);
  ImGui::SameLine();
  bool lang_dirty = language_ != tree.lang.value_or("");
  ImGui::BeginDisabled(!lang_dirty);
  if (button("inspector.apply"))
    applied(controller.set_language(language_));
  ImGui::EndDisabled();
  ImGui::EndDisabled();
  if (lang_dirty && button("tags.reset"))
    language_ = tree.lang.value_or("");
  tag_dirty_ = lang_dirty || alt_dirty;
  section("tags.title");
  ImGui::BeginDisabled(tag_dirty_ || !nodes.empty());
  if (ImGui::Button(ui.text("tags.auto"), {-1, 0}))
    applied(controller.auto_tag());
  ImGui::EndDisabled();
  if (nodes.empty()) {
    ImGui::TextWrapped("%s", ui.text("tags.empty"));
    return;
  }
  if (tree.marked)
    ImGui::TextDisabled("%s  /  %zu", ui.text("tags.tagged"), nodes.size());
  ImGui::BeginDisabled(tag_dirty_);
  if (ImGui::BeginChild("Hierarchy", {0, 165 * scale}, ImGuiChildFlags_Borders)) {
    ImGuiListClipper clip;
    clip.Begin(static_cast<int>(nodes.size()));
    while (clip.Step()) {
      for (int idx = clip.DisplayStart; idx < clip.DisplayEnd; ++idx) {
        auto i = static_cast<std::size_t>(idx);
        const auto& node = nodes[i];
        ImGui::PushID(idx);
        auto label = node.role;
        if (node.role != node.mapped_role)
          label += " / " + node.mapped_role;
        if (node.mapped_role == "Figure" && ui.locale() != i18n::Locale::EnUs)
          label += "  " + std::string(ui.text("tags.figure"));
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() +
                             static_cast<float>(std::min(depths_[i], 8)) * 13 * scale);
        if (ImGui::Selectable(label.c_str(), i == selected_node_)) {
          selected_node_ = i;
          alt_ = node.alt.value_or("");
        }
        ImGui::PopID();
      }
    }
  }
  ImGui::EndChild();
  ImGui::EndDisabled();
  const auto& node = nodes[selected_node_];
  if (node.page) {
    auto page = page_indices_.find(*node.page);
    if (page != page_indices_.end() &&
        ImGui::SmallButton(ui.tr_fmt("tags.page", {std::to_string(page->second + 1)}).c_str()))
      controller.go_to_page(page->second);
  }
  if (node.lang)
    ImGui::TextWrapped("/Lang  %s", node.lang->c_str());
  if (node.actual_text)
    ImGui::TextWrapped("/ActualText  %s", node.actual_text->c_str());
  section("tags.alt");
  ImGui::BeginDisabled(lang_dirty);
  ImGui::InputTextMultiline("##Alt", &alt_, {-1, 4.5f * ImGui::GetTextLineHeight()},
                            ImGuiInputTextFlags_WordWrap);
  alt_dirty = alt_ != node.alt.value_or("");
  tag_dirty_ = lang_dirty || alt_dirty;
  if (alt_.empty())
    ImGui::TextWrapped("%s", ui.text("tags.alt_hint"));
  ImGui::BeginDisabled(!alt_dirty);
  if (button("inspector.apply_alt"))
    applied(controller.set_alt_at(selected_node_, alt_));
  ImGui::SameLine();
  if (button("tags.reset"))
    alt_ = node.alt.value_or("");
  ImGui::EndDisabled();
  ImGui::EndDisabled();
}
}  // namespace vellum::studio
