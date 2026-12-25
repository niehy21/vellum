#include "inspector.hpp"

#include <imgui.h>
#include <misc/cpp/imgui_stdlib.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <initializer_list>
#include <span>
#include <string_view>
#include <utility>

#include "editor.hpp"
#include "studio_controller.hpp"
#include "vellum/crypto/primitives.hpp"

namespace vellum::studio {

std::string Inspector::pdf_date_now() {
  using namespace std::chrono;
  const auto now = std::time(nullptr);
  std::tm local{};
#ifdef _WIN32
  if (localtime_s(&local, &now) != 0)
#else
  if (!localtime_r(&now, &local))
#endif
    return {};

  // Compare the local calendar fields with the same instant in UTC. This
  // includes the current daylight-saving offset and handles date changes.
  const auto date = year(local.tm_year + 1900) / (local.tm_mon + 1) / local.tm_mday;
  const auto clock =
      sys_days(date) + hours(local.tm_hour) + minutes(local.tm_min) + seconds(local.tm_sec);
  const auto offset = duration_cast<minutes>(clock - system_clock::from_time_t(now)).count();
  const int magnitude = static_cast<int>(offset < 0 ? -offset : offset);
  char result[32]{};
  std::snprintf(result, sizeof(result), "D:%04d%02d%02d%02d%02d%02d%c%02d'%02d'",
                local.tm_year + 1900, local.tm_mon + 1, local.tm_mday, local.tm_hour, local.tm_min,
                local.tm_sec, offset < 0 ? '-' : '+', magnitude / 60, magnitude % 60);
  return result;
}

namespace {

void wrapped(std::string_view value) {
  ImGui::PushTextWrapPos();
  ImGui::TextUnformatted(value.data(), value.data() + value.size());
  ImGui::PopTextWrapPos();
}

void wrapped_disabled(std::string_view value) {
  ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
  wrapped(value);
  ImGui::PopStyleColor();
}

bool metadata_input(std::optional<std::string>& value, const char* hint = "") {
  std::string empty;
  if (!ImGui::InputTextWithHint("##value", hint, value ? &*value : &empty))
    return false;
  if (!value)
    value = std::move(empty);
  if (value->empty())
    value.reset();
  return true;
}

// An empty packet still counts as present. Only decode a second copy of
// the XML when the user actually opens the raw editor.
bool has_xmp(const doc::Document& document) {
  const auto* root = document.trailer().get("Root");
  if (!root)
    return false;
  auto catalog = document.dereference(*root);
  if (!catalog || !catalog.value().as_dict())
    return false;
  const auto* packet = catalog.value().as_dict()->get("Metadata");
  return packet && !packet->is_null();
}

bool trapped_combo(std::optional<std::string>& value, const UiText& ui) {
  struct Option {
    const char* name;
    const char* label;
  };
  constexpr Option options[]{{"", "inspector.meta.unset"},
                             {"True", "inspector.meta.true"},
                             {"False", "inspector.meta.false"},
                             {"Unknown", "inspector.meta.unknown"}};
  const auto selected = value.value_or("");
  const char* label = options[0].label;
  for (const auto& option : options) {
    if (selected == option.name)
      label = option.label;
  }
  bool changed = false;
  if (ImGui::BeginCombo("##trapped", ui.text(label))) {
    for (const auto& option : options) {
      if (ImGui::Selectable(ui.label(option.label).c_str(), selected == option.name) &&
          selected != option.name) {
        if (*option.name)
          value = option.name;
        else
          value.reset();
        changed = true;
      }
    }
    ImGui::EndCombo();
  }
  return changed;
}

bool custom_properties(doc::DocumentMetadata& meta, const UiText& ui) {
  ImGui::SeparatorText(ui.text("inspector.meta.custom"));
  const float remove_width =
      ImGui::CalcTextSize(ui.text("action.delete")).x + 2 * ImGui::GetStyle().FramePadding.x;
  const float available =
      ImGui::GetContentRegionAvail().x - 2 * ImGui::GetStyle().ItemSpacing.x - remove_width;
  bool changed = false;
  int remove = -1;
  ImGuiListClipper list;
  list.Begin(static_cast<int>(meta.custom.size()));
  while (list.Step()) {
    for (int i = list.DisplayStart; i < list.DisplayEnd; ++i) {
      ImGui::PushID(i);
      auto& [key, value] = meta.custom[static_cast<std::size_t>(i)];
      ImGui::SetNextItemWidth(available * 0.4f);
      changed |= ImGui::InputTextWithHint("##key", ui.text("inspector.meta.key"), &key);
      ImGui::SameLine();
      ImGui::SetNextItemWidth(available * 0.6f);
      changed |= ImGui::InputTextWithHint("##value", ui.text("inspector.meta.value"), &value);
      ImGui::SameLine();
      if (ImGui::Button(ui.label("action.delete").c_str()))
        remove = i;
      ImGui::PopID();
    }
  }
  if (remove >= 0) {
    meta.custom.erase(meta.custom.begin() + remove);
    changed = true;
  }
  if (ImGui::Button(ui.label("inspector.meta.add").c_str(), {-1, 0})) {
    meta.custom.emplace_back();
    changed = true;
  }
  return changed;
}

// Never hash a PDF string as a widget label. In particular "###" would reset
// the ID stack hash and "##" would hide the rest of the text.
bool choice(int index, const std::string& text, bool selected) {
  ImGui::PushID(index);
  const auto origin = ImGui::GetCursorScreenPos();
  const bool chosen = ImGui::Selectable("##row", selected, 0, {0, ImGui::GetTextLineHeight()});
  if (ImGui::IsItemVisible()) {
    ImGui::GetWindowDrawList()->AddText(origin, ImGui::GetColorU32(ImGuiCol_Text), text.c_str());
    ImGui::SetItemTooltip("%s", text.c_str());
  }
  ImGui::PopID();
  return chosen;
}

void object_text(const std::string& text, std::size_t& chunk, Status& status, const UiText& ui) {
  if (text.empty()) {
    return;
  }
  if (ImGui::Button(ui.label("inspector.copy").c_str())) {
    ImGui::SetClipboardText(text.c_str());
    status.set("status.copied");
  }
  // Limit word wrapping work for a single long COS string.
  // Copy still includes the entire result, and chunks never split a UTF-8 scalar.
  constexpr std::size_t bytes = 16384;
  const auto last = (text.size() - 1) / bytes;
  if (last > 0) {
    ImGui::SameLine();
    if (ImGui::Button("<") && chunk > 0) {
      --chunk;
    }
    ImGui::SameLine();
    ImGui::Text("%zu / %zu", chunk + 1, last + 1);
    ImGui::SameLine();
    if (ImGui::Button(">") && chunk < last) {
      ++chunk;
    }
  }
  const auto boundary = [&](std::size_t pos) {
    pos = std::min(pos, text.size());
    while (pos > 0 && pos < text.size() && (static_cast<unsigned char>(text[pos]) & 0xc0) == 0x80) {
      --pos;
    }
    return text.data() + pos;
  };
  ImGui::PushID(static_cast<int>(chunk));
  if (ImGui::BeginChild("object_text",
                        {0, std::max(5 * ImGui::GetFontSize(), ImGui::GetContentRegionAvail().y)},
                        ImGuiChildFlags_Borders)) {
    ImGui::PushTextWrapPos();
    ImGui::TextUnformatted(boundary(chunk * bytes), boundary((chunk + 1) * bytes));
    ImGui::PopTextWrapPos();
  }
  ImGui::EndChild();
  ImGui::PopID();
}

void diagnostics(const char* id, const std::vector<doc::CheckIssue>& issues, const UiText& ui) {
  if (issues.empty()) {
    ImGui::TextDisabled("%s", ui.text("inspector.no_issues"));
    return;
  }
  if (ImGui::BeginTable(id, 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH)) {
    ImGui::TableSetupColumn(ui.label("inspector.level").c_str(), ImGuiTableColumnFlags_WidthFixed,
                            ImGui::GetFontSize() * 4.5f);
    ImGui::TableSetupColumn(ui.label("inspector.diagnostic").c_str());
    ImGui::TableHeadersRow();
    for (const auto& issue : issues) {
      ImGui::TableNextColumn();
      ImGui::TextUnformatted(ui.text(issue.severity == doc::CheckIssue::Severity::Error
                                         ? "inspector.error"
                                         : "inspector.warning"));
      if (issue.ref) {
        ImGui::TextDisabled("%u %u R", issue.ref->obj_num,
                            static_cast<unsigned>(issue.ref->gen_num));
      }
      ImGui::TableNextColumn();
      wrapped(ui.diagnostic(issue.message));
    }
    ImGui::EndTable();
  }
}

bool edit_field(doc::FormFieldInfo& field, const UiText& ui) {
  using doc::FieldType;
  if (!field.value) {
    field.value.emplace();
  }
  auto& value = *field.value;
  if (field.type == FieldType::Checkbox) {
    bool checked = !value.empty() && value != "Off";
    if (ImGui::Checkbox(ui.label("inspector.checked").c_str(), &checked)) {
      value = checked ? field.on_state.value_or("Yes") : "Off";
      return true;
    }
    return false;
  }
  bool changed = false;
  if (field.type == FieldType::Radio || field.type == FieldType::Choice) {
    // Show the same /Opt labels as the widget, retaining the export value in /V.
    const auto& labels =
        field.option_labels.size() == field.options.size() ? field.option_labels : field.options;
    const auto selected = std::ranges::find(field.options, value);
    const char* preview = value.empty() ? ui.text("inspector.choose") : value.c_str();
    if (selected != field.options.end())
      preview = labels[static_cast<std::size_t>(selected - field.options.begin())].c_str();
    ImGui::SetNextItemWidth(-1);
    if (ImGui::BeginCombo("##choice", preview)) {
      ImGuiListClipper list;
      list.Begin(static_cast<int>(field.options.size()));
      while (list.Step()) {
        for (int i = list.DisplayStart; i < list.DisplayEnd; ++i) {
          const auto& item = field.options[static_cast<std::size_t>(i)];
          if (choice(i, labels[static_cast<std::size_t>(i)], value == item)) {
            value = item;
            changed = true;
          }
        }
      }
      ImGui::EndCombo();
    }
    if (!field.options.empty() && !(field.flags & (1U << 18))) {
      return changed;
    }
  } else if (field.type != FieldType::Text) {
    ImGui::TextDisabled("%s", ui.text("inspector.read_only"));
    return false;
  }
  const bool password = (field.flags & (1U << 13)) != 0;
  ImGui::SetNextItemWidth(-1);
  if (!password && (field.flags & (1U << 12))) {
    return ImGui::InputTextMultiline("##value", &value, {-1, 4 * ImGui::GetTextLineHeight()},
                                     ImGuiInputTextFlags_WordWrap);
  }
  return ImGui::InputText("##value", &value, password ? ImGuiInputTextFlags_Password : 0) ||
         changed;
}

}  // namespace

void Inspector::draw(StudioController& controller, Tab select, Editor& editor, Status& status,
                     const UiText& ui) {
  if (!controller.is_open()) {
    ImGui::TextDisabled("%s", ui.text("menu.inspector"));
    ImGui::Separator();
    ImGui::TextWrapped("%s", ui.text("inspector.empty"));
    return;
  }
  if (revision_ != controller.revision()) {
    revision_ = controller.revision();
    refresh_search_ = !query_.empty();
    fields_.reset();
    structure_.reset();
    tag_dirty_ = false;
    if (!metadata_dirty_ && !xmp_dirty_) {
      metadata_.reset();
      xmp_.reset();
    }
    check_.reset();
    signatures_.reset();
    linearization_.reset();
    object_json_.reset();
  }
  focus_search_ |= select == Tab::Search;
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {5 * dpi, 6 * dpi});
  if (ImGui::BeginTabBar("Inspector", ImGuiTabBarFlags_DrawSelectedOverline)) {
    const auto tab = [&](const char* key, decltype(&Inspector::search) panel,
                         bool selected = false) {
      if (ImGui::BeginTabItem(ui.label(key).c_str(), nullptr,
                              selected ? ImGuiTabItemFlags_SetSelected : 0)) {
        ImGui::Spacing();
        if (ImGui::BeginChild("content")) {
          if (panel)
            (this->*panel)(controller, status, ui);
          else
            editor.draw(controller, status, ui);
        }
        ImGui::EndChild();
        ImGui::EndTabItem();
      }
    };
    tab("inspector.search", &Inspector::search, focus_search_);
    tab("menu.edit", nullptr, select == Tab::Edit);
    tab("inspector.forms", &Inspector::forms, select == Tab::Forms);
    tab("inspector.tags", &Inspector::tags, select == Tab::Tags);
    tab("inspector.document", &Inspector::document, select == Tab::Document);
    tab("inspector.objects", &Inspector::objects);
    ImGui::EndTabBar();
  }
  ImGui::PopStyleVar();
}

void Inspector::search(StudioController& controller, Status& status, const UiText& ui) {
  if (std::exchange(focus_search_, false)) {
    ImGui::SetKeyboardFocusHere();
  }
  ImGui::SetNextItemWidth(-1);
  bool update = ImGui::InputTextWithHint("##query", ui.text("inspector.query"), &query_,
                                         ImGuiInputTextFlags_EscapeClearsAll);
  const bool enter =
      ImGui::IsItemDeactivated() && (ImGui::IsKeyPressed(ImGuiKey_Enter, false) ||
                                     ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false));
  if (enter) {
    ImGui::SetKeyboardFocusHere(-1);
  }
  update |= ImGui::Checkbox(ui.label("inspector.match_case").c_str(), &case_sensitive_);
  if (update || refresh_search_) {
    const auto page = controller.current_page();
    auto result = controller.search(query_, case_sensitive_);
    if (!result) {
      status.error(result.error());
    }
    if (!update) {
      controller.go_to_page(page);
    }
    refresh_search_ = false;
  }
  const auto& matches = controller.matches();
  ImGui::BeginDisabled(matches.empty());
  const bool shift = ImGui::GetIO().KeyShift;
  const auto before = controller.match_index();
  if (ImGui::Button(ui.label("inspector.previous").c_str()) || (enter && shift)) {
    (void)controller.prev_match();
  }
  ImGui::SameLine();
  if (ImGui::Button(ui.label("inspector.next").c_str()) || (enter && !shift)) {
    (void)controller.next_match();
  }
  ImGui::EndDisabled();
  const auto active = controller.match_index();
  const auto count =
      ui.tr_fmt("inspector.match_count",
                {std::to_string(matches.empty() ? 0 : active + 1), std::to_string(matches.size())});
  const auto right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
  if (ImGui::GetItemRectMax().x + ImGui::GetStyle().ItemSpacing.x +
          ImGui::CalcTextSize(count.c_str()).x <=
      right) {
    ImGui::SameLine();
  }
  ImGui::TextUnformatted(count.c_str());
  if (!matches.empty()) {
    const float height = std::max(ImGui::GetContentRegionAvail().y, 3 * ImGui::GetFontSize());
    if (ImGui::BeginListBox("##matches", {-1, height})) {
      ImGuiListClipper list;
      list.Begin(static_cast<int>(matches.size()));
      if (update || active != before) {
        list.IncludeItemByIndex(static_cast<int>(active));
      }
      while (list.Step()) {
        for (int i = list.DisplayStart; i < list.DisplayEnd; ++i) {
          const auto index = static_cast<std::size_t>(i);
          const auto& match = matches[index];
          const auto label = std::to_string(match.page_index + 1) + "   " + match.snippet;
          if (choice(i, label, active == index)) {
            (void)controller.go_to_match(index);
          }
          if ((update || active != before) && active == index) {
            ImGui::SetScrollHereY();
          }
        }
      }
      ImGui::EndListBox();
    }
  } else if (!query_.empty()) {
    ImGui::TextDisabled("%s", ui.text("inspector.no_matches"));
  }
}

void Inspector::forms(StudioController& controller, Status& status, const UiText& ui) {
  if (!fields_) {
    fields_ = controller.fields();
    if (*fields_) {
      for (auto& field : fields_->value()) {
        if (auto it = edits_.find(field.qualified_name); it != edits_.end()) {
          field.value = it->second;
        }
      }
    }
  }
  if (!*fields_) {
    wrapped(ui.error(fields_->error()));
    return;
  }
  auto& fields = fields_->value();
  if (fields.empty()) {
    wrapped_disabled(ui.tr("inspector.no_fields"));
    return;
  }
  wrapped_disabled(ui.tr_fmt("inspector.field_count",
                             {std::to_string(fields.size()), std::to_string(edits_.size())}));
  ImGui::BeginDisabled(edits_.empty());
  if (ImGui::Button(ui.label("inspector.apply").c_str())) {
    auto saved = controller.set_fields(edits_);
    if (saved) {
      status.set("inspector.updated", std::to_string(edits_.size()));
      edits_.clear();
    } else {
      status.error(saved.error());
    }
  }
  ImGui::SameLine();
  const bool reset = ImGui::Button(ui.label("inspector.reset").c_str());
  ImGui::EndDisabled();
  if (reset) {
    edits_.clear();
    fields_.reset();
    return;
  }
  ImGui::BeginDisabled(!edits_.empty());
  const auto title = ui.label("inspector.flatten_confirm");
  if (ImGui::Button(ui.label("inspector.flatten_all").c_str())) {
    ImGui::OpenPopup(title.c_str());
  }
  ImGui::EndDisabled();
  if (ImGui::BeginPopupModal(title.c_str(), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
    ImGui::TextUnformatted(ui.text("inspector.flatten_note"));
    if (ImGui::Button(ui.label("inspector.flatten").c_str())) {
      auto flattened = controller.flatten_forms();
      if (flattened) {
        status.set("inspector.flattened");
      } else {
        status.error(flattened.error());
      }
      ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (ImGui::Button(ui.label("action.cancel").c_str())) {
      ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
  }
  ImGui::Separator();
  for (auto& field : fields) {
    ImGui::PushID(&field);
    wrapped(field.qualified_name);
    ImGui::BeginDisabled((field.flags & 1U) || !field.field_ref.obj_num);
    if (edit_field(field, ui)) {
      edits_[field.qualified_name] = *field.value;
    }
    ImGui::EndDisabled();
    ImGui::Spacing();
    ImGui::PopID();
  }
}

void Inspector::document(StudioController& controller, Status& status, const UiText& ui) {
  signatures(controller, status, ui);
  ImGui::Spacing();
  ImGui::SeparatorText(ui.text("inspector.status"));
  const auto accent = ImGui::GetStyleColorVec4(ImGuiCol_TextLink);
  if (const auto* info = controller.document()->encryption_info()) {
    const auto method = info->stream_method;
    const char* cipher = method == doc::CipherMethod::RC4        ? "RC4"
                         : method == doc::CipherMethod::Identity ? ui.text("inspector.identity")
                                                                 : "AES";
    ImGui::TextColored(
        accent, "%s-%d   V%d / R%d   %s", cipher, info->key_bits, info->V, info->R,
        ui.text(info->authenticated_as_owner ? "inspector.owner" : "inspector.user"));
  } else {
    ImGui::TextDisabled("%s", ui.text("status.unencrypted"));
  }
  if (!linearization_) {
    linearization_ = controller.run_linearization_check();
  }
  if (!*linearization_) {
    wrapped(ui.error(linearization_->error()));
  } else if (linearization_->value().valid()) {
    ImGui::TextColored(accent, "%s", ui.text("status.linearized"));
  } else {
    ImGui::TextDisabled(
        "%s", ui.text(linearization_->value().info.is_linearized ? "inspector.invalid_linearization"
                                                                 : "inspector.not_linearized"));
  }
  if (ImGui::Button(ui.label("inspector.check").c_str(), {-1, 0})) {
    check_ = controller.run_check();
  }
  if (check_) {
    if (*check_) {
      const auto& report = check_->value();
      wrapped(ui.tr_fmt(
          "inspector.check_summary",
          {ui.tr(report.ok() ? "inspector.passed" : "inspector.failed"),
           std::to_string(report.stats.object_count), std::to_string(report.stats.stream_count)}));
      diagnostics("structural", report.issues, ui);
    } else {
      wrapped(ui.error(check_->error()));
    }
  }
  if (ImGui::Button(ui.label("inspector.check_linearization").c_str(), {-1, 0})) {
    linearization_ = controller.run_linearization_check();
    show_linearization_ = true;
  }
  if (show_linearization_ && *linearization_) {
    const auto& report = linearization_->value();
    if (report.info.is_linearized) {
      wrapped(ui.tr_fmt("inspector.page_summary", {std::to_string(report.info.first_page_obj),
                                                   std::to_string(report.info.page_count)}));
    }
    diagnostics("linearization", report.issues, ui);
  }

  ImGui::Spacing();
  const auto& style = ImGui::GetStyle();
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                      {style.ItemSpacing.x, ImGui::GetFontSize() * 0.4f});
  ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                      {style.FramePadding.x, ImGui::GetFontSize() * 0.25f});
  // Either apply path can change the other representation. Only allow one
  // draft at a time so a stale copy cannot silently overwrite a newer edit.
  ImGui::BeginDisabled(xmp_dirty_);
  metadata(controller, status, ui);
  ImGui::EndDisabled();
  xmp(controller, status, ui);
  ImGui::PopStyleVar(2);
}

void Inspector::metadata(StudioController& controller, Status& status, const UiText& ui) {
  ImGui::SeparatorText(ui.text("inspector.metadata"));
  if (!metadata_) {
    metadata_ = controller.metadata();
  }
  if (!sync_xmp_.has_value())
    sync_xmp_ = has_xmp(*controller.document());
  if (!*metadata_) {
    wrapped(ui.error(metadata_->error()));
    return;
  }
  auto& meta = metadata_->value();
  if (ImGui::BeginTable("metadata", 2)) {
    ImGui::TableSetupColumn("##name", ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn("##value", ImGuiTableColumnFlags_WidthStretch);
    const auto row = [&](const char* key) {
      ImGui::TableNextColumn();
      ImGui::AlignTextToFramePadding();
      ImGui::TextDisabled("%s", ui.text(key));
      ImGui::TableNextColumn();
      ImGui::SetNextItemWidth(-1);
    };
    const auto input = [&](const char* key, std::optional<std::string>& value) {
      row(key);
      ImGui::PushID(key);
      metadata_dirty_ |= metadata_input(value);
      ImGui::PopID();
    };
    input("inspector.meta.title", meta.title);
    input("inspector.meta.author", meta.author);
    input("inspector.meta.subject", meta.subject);
    input("inspector.meta.keywords", meta.keywords);
    input("inspector.meta.creator", meta.creator);
    input("inspector.meta.producer", meta.producer);
    row("inspector.meta.trapped");
    metadata_dirty_ |= trapped_combo(meta.trapped, ui);
    input("inspector.meta.language", meta.language);
    ImGui::EndTable();
  }
  const auto date = [&](const char* key, std::optional<std::string>& value) {
    ImGui::PushID(key);
    ImGui::TextDisabled("%s", ui.text(key));
    const float width =
        ImGui::CalcTextSize(ui.text("inspector.meta.now")).x + 2 * ImGui::GetStyle().FramePadding.x;
    ImGui::SetNextItemWidth(-width - ImGui::GetStyle().ItemSpacing.x);
    metadata_dirty_ |= metadata_input(value, "D:YYYYMMDDHHmmSS+08'00'");
    ImGui::SameLine();
    if (ImGui::Button(ui.label("inspector.meta.now").c_str())) {
      if (auto now = pdf_date_now(); !now.empty()) {
        value = std::move(now);
        metadata_dirty_ = true;
      }
    }
    ImGui::PopID();
  };
  date("inspector.meta.created", meta.creation_date);
  date("inspector.meta.modified", meta.mod_date);
  metadata_dirty_ |= custom_properties(meta, ui);
  metadata_dirty_ |= ImGui::Checkbox(ui.label("inspector.meta.sync_xmp").c_str(), &*sync_xmp_);
  ImGui::BeginDisabled(!metadata_dirty_);
  if (ImGui::Button(ui.label("inspector.apply_metadata").c_str())) {
    meta.create_xmp = *sync_xmp_;
    auto result = controller.set_metadata(meta, *sync_xmp_);
    metadata_dirty_ = !result;
    if (result) {
      status.set("inspector.metadata_updated");
    } else {
      status.error(result.error());
    }
  }
  ImGui::SameLine();
  if (ImGui::Button(ui.label("inspector.reset").c_str())) {
    metadata_dirty_ = false;
    metadata_.reset();
    sync_xmp_.reset();
  }
  ImGui::EndDisabled();
}

void Inspector::xmp(StudioController& controller, Status& status, const UiText& ui) {
  if (!ImGui::CollapsingHeader(ui.label("inspector.xmp").c_str())) {
    if (xmp_dirty_)
      wrapped_disabled(ui.tr("inspector.meta_wait"));
    return;
  }
  if (!xmp_)
    xmp_ = controller.xmp_metadata();
  if (!*xmp_) {
    wrapped(ui.error(xmp_->error()));
    return;
  }
  auto& xml = xmp_->value();
  if (xml.find('\0') != std::string::npos) {
    wrapped_disabled(ui.tr("inspector.xmp_encoding"));
    return;
  }
  if (metadata_dirty_)
    wrapped_disabled(ui.tr("inspector.xmp_wait"));
  ImGui::BeginDisabled(metadata_dirty_);
  ImGui::PushID("xmp");
  xmp_dirty_ |= ImGui::InputTextMultiline("##xml", &xml, {-1, 12 * ImGui::GetTextLineHeight()},
                                          ImGuiInputTextFlags_AllowTabInput);
  ImGui::BeginDisabled(!xmp_dirty_);
  if (ImGui::Button(ui.label("inspector.apply_xmp").c_str())) {
    const auto result = controller.set_xmp_metadata(xml);
    if (result) {
      xmp_dirty_ = false;
      sync_xmp_.reset();
      status.set("inspector.xmp_updated");
    } else {
      status.error(result.error());
    }
  }
  ImGui::SameLine();
  if (ImGui::Button(ui.label("inspector.reset").c_str())) {
    xmp_dirty_ = false;
    xmp_.reset();
  }
  ImGui::EndDisabled();
  ImGui::PopID();
  ImGui::EndDisabled();
}

void Inspector::objects(StudioController& controller, Status& status, const UiText& ui) {
  const auto& xref = controller.document()->xref();
  if (!object_json_) {
    compressed_ = free_ = 0;
    for (const auto& [number, entry] : xref.entries) {
      compressed_ += entry.type == doc::XRefEntryType::Compressed;
      free_ += entry.type == doc::XRefEntryType::Free;
    }
  }
  ImGui::SeparatorText(ui.text("inspector.xref"));
  wrapped(ui.tr_fmt("inspector.entries", {std::to_string(xref.entries.size()),
                                          std::to_string(xref.xref_offsets.size())}));
  wrapped_disabled(
      ui.tr_fmt("inspector.xref_counts", {std::to_string(xref.entries.size() - compressed_ - free_),
                                          std::to_string(compressed_), std::to_string(free_)}));
  if (xref.used_recovery_scan) {
    ImGui::TextWrapped("%s", ui.text("inspector.recovered"));
  }
  ImGui::Spacing();
  ImGui::SeparatorText(ui.text("inspector.cos"));
  ImGui::SetNextItemWidth(-1);
  constexpr std::uint32_t step = 1;
  if (ImGui::InputScalar("##number", ImGuiDataType_U32, &object_, &step) || !object_json_) {
    object_json_ = controller.inspect_object_json(object_);
    object_chunk_ = 0;
  }
  if (*object_json_) {
    ImGui::PushID(static_cast<int>(object_));
    object_text(object_json_->value(), object_chunk_, status, ui);
    ImGui::PopID();
  } else {
    wrapped(ui.error(object_json_->error()));
  }
}

void SaveOptions::clear_passwords() {
  crypto::secure_zero(std::as_writable_bytes(std::span(user_)));
  crypto::secure_zero(std::as_writable_bytes(std::span(owner_)));
}

bool SaveOptions::draw(bool require_full_rewrite, const UiText& ui) {
  // The index maps to a writer option. Only the displayed label changes with the locale.
  const auto combo = [&](const char* id, int& current,
                         std::initializer_list<std::string_view> keys) {
    ImGui::SetNextItemWidth(-1);
    bool changed = false;
    if (ImGui::BeginCombo(id, ui.text(keys.begin()[current]))) {
      int index = 0;
      for (const auto key : keys) {
        const bool selected = index == current;
        if (ImGui::Selectable(ui.label(key).c_str(), selected) && !selected) {
          current = index;
          changed = true;
        }
        if (selected) {
          ImGui::SetItemDefaultFocus();
        }
        ++index;
      }
      ImGui::EndCombo();
    }
    return changed;
  };
  ImGui::SeparatorText(ui.text("inspector.save.output"));
  if (require_full_rewrite) {
    incremental_ = false;
    ImGui::TextWrapped("%s", ui.text("inspector.save.rewrite"));
  } else {
    ImGui::Checkbox(ui.label("inspector.save.incremental").c_str(), &incremental_);
  }
  if (incremental_) {
    ImGui::TextWrapped("%s", ui.text("inspector.save.incremental_note"));
  } else {
    combo("##format", format_,
          {"inspector.save.classic", "inspector.save.object_streams", "inspector.save.linearize",
           "inspector.save.qdf"});
  }
  if (incremental_ || format_ != 3) {
    combo("##compression", compression_,
          {"inspector.save.keep_compression", "inspector.save.compress",
           "inspector.save.uncompress"});
  }
  if (incremental_) {
    return true;
  }
  ImGui::SeparatorText(ui.text("inspector.save.security"));
  if (combo("##security", security_,
            {"inspector.save.preserve", "inspector.save.decrypt", "inspector.save.r2",
             "inspector.save.r3", "inspector.save.r4", "inspector.save.r5", "inspector.save.r6"})) {
    clear_passwords();
  }
  if (security_ < 2) {
    return true;
  }
  if (security_ < 6) {
    ImGui::TextWrapped("%s", ui.text("inspector.save.legacy"));
  }
  ImGui::SetNextItemWidth(-1);
  ImGui::InputTextWithHint("##user", ui.text("inspector.save.user_password"), user_.data(),
                           user_.size(), ImGuiInputTextFlags_Password);
  ImGui::SetNextItemWidth(-1);
  ImGui::InputTextWithHint("##owner", ui.text("inspector.save.owner_password"), owner_.data(),
                           owner_.size(), ImGuiInputTextFlags_Password);
  if (security_ <= 4) {
    const auto legacy = [](const char* password) {
      const std::string_view value(password);
      return value.size() <= 32 &&
             std::ranges::all_of(value, [](char c) { return static_cast<unsigned char>(c) < 128; });
    };
    if (!legacy(user_.data()) || !legacy(owner_.data())) {
      ImGui::TextWrapped("%s", ui.text("inspector.save.length"));
      return false;
    }
  }
  return user_.front() != '\0';
}

doc::WriteOptions SaveOptions::options() const {
  doc::WriteOptions result;
  result.stream_compression = static_cast<doc::StreamCompressionMode>(compression_);
  if (!incremental_) {
    result.object_streams =
        format_ == 1 ? doc::ObjectStreamMode::Generate : doc::ObjectStreamMode::Disable;
    result.linearize = format_ == 2;
    result.qdf_mode = format_ == 3;
    result.decrypt = security_ == 1;
    if (security_ >= 2) {
      auto& encryption = result.encrypt.emplace();
      encryption.revision = security_;
      encryption.user_password = user_.data();
      encryption.owner_password = owner_.data();
    }
  }
  return result;
}

}  // namespace vellum::studio
