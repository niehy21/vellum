#include <imgui.h>
#include <misc/cpp/imgui_stdlib.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <type_traits>
#include <utility>

#include "../../../src/common/files.hpp"
#include "file_dialog.hpp"
#include "studio_ui.hpp"

namespace vellum::studio {
namespace {

void field(const UiText& ui, const char* key) {
  ImGui::AlignTextToFramePadding();
  ImGui::TextUnformatted(ui.text(key));
  ImGui::SameLine(10.5f * ImGui::GetFontSize());
  ImGui::SetNextItemWidth(-1);
}

void message(const Status& error, const UiText& ui) {
  if (!error.empty()) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4{.88f, .33f, .28f, 1});
    ImGui::TextWrapped("%s", error.render(ui).c_str());
    ImGui::PopStyleColor();
  }
}

bool dismiss(const UiText& ui, const char* key = "action.cancel") {
  if (ImGui::Button(ui.label(key).c_str()) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
    ImGui::CloseCurrentPopup();
    return true;
  }
  return false;
}

constexpr std::array positions{"tools.top_left",    "tools.top_center",    "tools.top_right",
                               "tools.bottom_left", "tools.bottom_center", "tools.bottom_right",
                               "tools.center"};

void position(doc::StampPosition& pos, const UiText& ui, bool corners) {
  field(ui, "tools.position");
  if (ImGui::BeginCombo("##position", ui.text(positions[static_cast<std::size_t>(pos)]))) {
    for (std::size_t i = 0; i < positions.size(); ++i) {
      if (corners && (i == 1 || i == 4 || i == 6))
        continue;
      const auto item = static_cast<doc::StampPosition>(i);
      if (ImGui::Selectable(ui.text(positions[i]), pos == item))
        pos = item;
    }
    ImGui::EndCombo();
  }
}

template <typename Options>
void formatting(Options& options, const UiText& ui, std::string& filter, bool text) {
  ImGui::Separator();
  if (text) {
    stamp_font_picker(options.font, filter, ui);
    field(ui, "editor.size");
    ImGui::InputDouble("##size", &options.font_size, 1, 5, "%.1f pt");
    float rgb[3]{};
    for (std::size_t i = 0; i < 3; ++i) rgb[i] = static_cast<float>(options.color_rgb[i]);
    field(ui, "editor.color");
    if (ImGui::ColorEdit3("##color", rgb,
                          ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel))
      std::copy_n(rgb, 3, options.color_rgb.begin());
  }
  field(ui, "tools.margin_x");
  ImGui::InputDouble("##x", &options.margin_x, 1, 5, "%.1f pt");
  field(ui, "tools.margin_y");
  ImGui::InputDouble("##y", &options.margin_y, 1, 5, "%.1f pt");
  field(ui, "tools.range");
  ImGui::InputTextWithHint("##range", ui.text("tools.all"), &options.page_range);
}

std::string file_size_label(std::size_t bytes) {
  char buf[64];
  if (bytes >= 1024 * 1024)
    std::snprintf(buf, sizeof(buf), "%.2f MiB", static_cast<double>(bytes) / (1024 * 1024));
  else
    std::snprintf(buf, sizeof(buf), "%.2f KiB", static_cast<double>(bytes) / 1024);
  return buf;
}

template <class F>
auto run_task(F work) {
  return std::async(std::launch::async,
                    [task = std::move(work)]() mutable -> std::invoke_result_t<F> {
                      try {
                        return task();
                      } catch (const std::bad_alloc&) {
                        return Error{ErrorCode::ContainerLimitExceeded, 0, "Insufficient memory"};
                      }
                    });
}
template <class T>
bool ready(std::future<T>& job) {
  return job.valid() && job.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
}

}  // namespace

void StudioUi::layers() {
  auto& rows = tab().layers;
  auto& model = tab().model;
  if (!rows)
    rows = model.layers();
  if (!*rows) {
    ImGui::TextWrapped("%s", ui_.error(rows->error()).c_str());
    return;
  }
  const auto& items = rows->value();
  if (items.empty()) {
    ImGui::TextDisabled("%s", ui_.text("layers.empty"));
    return;
  }
  ImGui::Spacing();
  if (ImGui::Button(ui_.label("layers.reset").c_str()))
    model.reset_layer_visibility();
  ImGui::Spacing();
  const float indent = 13 * scale_;
  ImGuiListClipper clip;
  clip.Begin(static_cast<int>(items.size()), ImGui::GetFrameHeightWithSpacing());
  while (clip.Step()) {
    for (int i = clip.DisplayStart; i < clip.DisplayEnd; ++i) {
      const auto& row = items[static_cast<std::size_t>(i)];
      ImGui::PushID(i);
      ImGui::SetCursorPosX(ImGui::GetCursorPosX() + indent * static_cast<float>(row.depth));
      if (row.is_label) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_TextLink), "%s", row.name.c_str());
      } else {
        ImGui::BeginDisabled(row.locked);
        bool checked = row.visible;
        const bool changed = ImGui::Checkbox("##visible", &checked);
        ImGui::SameLine();
        ImGui::TextUnformatted(row.name.c_str());
        if (changed || (!row.locked && ImGui::IsItemClicked())) {
          if (tab().editor.apply(model, tab().status))
            report(model.set_layer_visibility(row.ref, !row.visible));
        }
        ImGui::EndDisabled();
        if (row.locked) {
          ImGui::SameLine();
          ImGui::TextDisabled("%s", ui_.text("layers.locked"));
        }
      }
      ImGui::PopID();
    }
  }
}

bool StudioUi::prepare_tool() {
  if (!tab().model.is_open() || !tab().editor.apply(tab().model, tab().status))
    return false;
  if (!tab().model.pending_redactions().empty() || tab().inspector.has_drafts()) {
    tab().status.set("status.pending_edits");
    return false;
  }
  modal_error_.clear();
  return true;
}

void StudioUi::show_stamp(StampTool tool) {
  if (!prepare_tool())
    return;
  stamp_ = {};
  switch (tool) {
    case StampTool::Watermark:
      popup_ = Popup::Watermark;
      break;
    case StampTool::HeaderFooter:
      popup_ = Popup::HeaderFooter;
      break;
    case StampTool::Bates:
      popup_ = Popup::Bates;
      break;
  }
}

void StudioUi::tools_menu(bool enabled) {
  if (!ImGui::BeginMenu(ui_.label("menu.tools").c_str(), enabled))
    return;
  if (ImGui::MenuItem(ui_.label("menu.convert_pdfa").c_str()))
    show_pdfa();
  if (ImGui::MenuItem(ui_.label("menu.ocr").c_str(), nullptr, false, tab().model.page_count() > 0))
    show_ocr();
  ImGui::Separator();
  if (ImGui::MenuItem(ui_.label("menu.sign").c_str(), nullptr, false, tab().model.page_count() > 0))
    show_sign();
  ImGui::Separator();
  if (ImGui::MenuItem(ui_.label("menu.watermark").c_str()))
    show_stamp(StampTool::Watermark);
  if (ImGui::MenuItem(ui_.label("menu.header").c_str()))
    show_stamp(StampTool::HeaderFooter);
  if (ImGui::MenuItem(ui_.label("menu.bates").c_str()))
    show_stamp(StampTool::Bates);
  ImGui::Separator();
  if (ImGui::MenuItem(ui_.label("menu.compare").c_str()))
    choose(Action::Compare);
  ImGui::EndMenu();
}

void StudioUi::stamp_dialog(Popup id) {
  auto& w = stamp_.watermark;
  auto& h = stamp_.header;
  auto& b = stamp_.bates;
  if (id == Popup::Watermark) {
    if (ImGui::RadioButton(ui_.text("editor.text_label"), !stamp_.use_image))
      stamp_.use_image = false;
    ImGui::SameLine();
    if (ImGui::RadioButton(ui_.text("editor.image"), stamp_.use_image))
      stamp_.use_image = true;
    if (stamp_.use_image) {
      if (ImGui::Button(ui_.text("tools.browse"))) {
        auto choice = file_dialog(ui_, false, "image", "tools.watermark");
        if (choice.path && !choice.path->empty())
          stamp_.image_path = files::utf8(*choice.path);
      }
      ImGui::SameLine();
      ImGui::SetNextItemWidth(-1);
      ImGui::InputTextWithHint("##image", "PNG / JPEG", &stamp_.image_path);
    } else {
      ImGui::SetNextItemWidth(-1);
      ImGui::InputTextWithHint("##text", ui_.text("tools.watermark"), &w.text);
    }
    field(ui_, "tools.angle");
    ImGui::InputDouble("##angle", &w.angle, 1, 15, "%.1f°");
    field(ui_, "editor.opacity");
    float opacity = static_cast<float>(w.opacity) * 100;
    if (ImGui::SliderFloat("##opacity", &opacity, 0, 100, "%.0f%%", ImGuiSliderFlags_AlwaysClamp))
      w.opacity = opacity / 100.;
    field(ui_, "tools.scale");
    ImGui::InputDouble("##scale", &w.scale, .1, .5, "%.2f");
    bool behind = w.order == doc::StampOrder::Underlay;
    if (ImGui::Checkbox(ui_.text("tools.underlay"), &behind))
      w.order = behind ? doc::StampOrder::Underlay : doc::StampOrder::Overlay;
    ImGui::SameLine();
    ImGui::Checkbox(ui_.text("tools.tile"), &w.tiled);
    if (!w.tiled)
      position(w.position, ui_, false);
    formatting(w, ui_, stamp_.font_filter, !stamp_.use_image);
  } else if (id == Popup::HeaderFooter) {
    ImGui::TextWrapped("%s", ui_.text("tools.tokens"));
    for (std::size_t i = 0; i < h.slots.size(); ++i) {
      ImGui::PushID(static_cast<int>(i));
      field(ui_, positions[i]);
      ImGui::InputText("##slot", &h.slots[i]);
      ImGui::PopID();
    }
    formatting(h, ui_, stamp_.font_filter, true);
  } else {
    field(ui_, "tools.prefix");
    ImGui::InputText("##prefix", &b.prefix);
    field(ui_, "tools.start");
    ImGui::InputScalar("##start", ImGuiDataType_U64, &b.start_number);
    field(ui_, "tools.digits");
    ImGui::InputScalar("##digits", ImGuiDataType_U32, &b.digits);
    field(ui_, "tools.suffix");
    ImGui::InputText("##suffix", &b.suffix);
    position(b.position, ui_, true);
    formatting(b, ui_, stamp_.font_filter, true);
  }
  message(modal_error_, ui_);
  ImGui::Separator();
  if (ImGui::Button(ui_.text("tools.apply"))) {
    auto apply = [&]() -> Result<void> {
      auto& model = tab().model;
      if (id == Popup::Bates)
        return model.add_bates(b);
      if (id == Popup::HeaderFooter)
        return model.add_header_footer(h);
      auto mark = w;
      if (stamp_.use_image) {
        auto file = files::read_file_bytes(stamp_.image_path,
                                           model.document()->limits().max_decompressed_bytes);
        if (!file)
          return file.error();
        mark.text.clear();
        mark.image = std::move(file.value());
      }
      return model.add_watermark(mark);
    };
    auto result = apply();
    if (result) {
      tab().status.set("tools.applied");
      ImGui::CloseCurrentPopup();
    } else
      modal_error_.error(result.error());
  }
  ImGui::SameLine();
  dismiss(ui_);
}

void StudioUi::show_optimize() {
  if (!prepare_tool())
    return;
  optimize_ = {};
  optimize_.tab = tab().id;
  optimize_.revision = tab().model.revision();
  analyze_size();
  popup_ = Popup::Optimize;
}

void StudioUi::analyze_size() {
  optimize_.result.reset();
  modal_error_.clear();
  if (tab().model.requires_full_gc_rewrite())
    optimize_.options.garbage_collect = true;
  optimize_.job = run_task([document = *tab().model.document(), opts = optimize_.options] {
    return doc::optimize_document(document, opts);
  });
}

void StudioUi::optimize_dialog() {
  auto& state = optimize_;
  auto& o = state.options;
  if (ready(state.job)) {
    auto r = state.job.get();
    if (!r)
      modal_error_.error(r.error());
    else
      state.result = std::move(r.value());
  }
  const bool busy = state.job.valid();
  ImGui::BeginDisabled(busy);
  ImGui::SeparatorText(ui_.text("optimize.images"));
  field(ui_, "optimize.dpi");
  bool changed = ImGui::InputInt("##dpi", &o.max_image_dpi, 25, 100);
  o.max_image_dpi = std::max(0, o.max_image_dpi);
  ImGui::SetItemTooltip("%s", ui_.text("optimize.zero"));
  field(ui_, "optimize.encoding");
  if (ImGui::RadioButton("Flate", !o.jpeg)) {
    o.jpeg = false;
    changed = true;
  }
  ImGui::SameLine();
  if (ImGui::RadioButton("JPEG", o.jpeg)) {
    o.jpeg = true;
    changed = true;
  }
  if (o.jpeg) {
    field(ui_, "optimize.quality");
    changed |=
        ImGui::SliderInt("##quality", &o.jpeg_quality, 50, 95, "%d", ImGuiSliderFlags_AlwaysClamp);
  }
  ImGui::SeparatorText(ui_.text("optimize.structure"));
  changed |= ImGui::Checkbox(ui_.text("optimize.dedup"), &o.deduplicate);
  changed |= ImGui::Checkbox(ui_.text("optimize.objstm"), &o.object_streams);
  const bool forced = tab().model.requires_full_gc_rewrite() || o.strip_metadata ||
                      o.strip_thumbnails || o.strip_piece_info;
  if (forced)
    o.garbage_collect = true;
  ImGui::BeginDisabled(forced);
  changed |= ImGui::Checkbox(ui_.text("optimize.gc"), &o.garbage_collect);
  ImGui::EndDisabled();
  ImGui::SeparatorText(ui_.text("optimize.remove"));
  changed |= ImGui::Checkbox(ui_.text("optimize.metadata"), &o.strip_metadata);
  ImGui::SameLine();
  changed |= ImGui::Checkbox(ui_.text("optimize.thumbnails"), &o.strip_thumbnails);
  ImGui::SameLine();
  changed |= ImGui::Checkbox(ui_.text("optimize.private"), &o.strip_piece_info);
  ImGui::EndDisabled();
  if (changed)
    state.result.reset();
  ImGui::SeparatorText(ui_.text("optimize.summary"));
  if (state.result) {
    const auto& s = state.result->stats;
    if (ImGui::BeginTable("bytes", 3, ImGuiTableFlags_SizingStretchSame)) {
      ImGui::TableNextColumn();
      ImGui::TextDisabled("%s", ui_.text("optimize.original"));
      ImGui::TextUnformatted(file_size_label(s.before_bytes).c_str());
      ImGui::SetItemTooltip("%zu B", s.before_bytes);
      ImGui::TableNextColumn();
      ImGui::TextDisabled("%s", ui_.text("optimize.output"));
      ImGui::TextUnformatted(file_size_label(s.after_bytes).c_str());
      ImGui::SetItemTooltip("%zu B", s.after_bytes);
      ImGui::TableNextColumn();
      ImGui::TextDisabled(
          "%s", ui_.text(s.before_bytes >= s.after_bytes ? "optimize.saved" : "optimize.increase"));
      ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_TextLink), "%.2f%%",
                         std::abs(s.savings_percent()));
      ImGui::EndTable();
    }
    ImGui::Spacing();
    ImGui::TextWrapped("%s", ui_.tr_fmt("optimize.details", {std::to_string(s.images_downsampled),
                                                             std::to_string(s.images_reencoded),
                                                             std::to_string(s.streams_deduplicated),
                                                             std::to_string(s.objects_removed)})
                                 .c_str());
  } else if (modal_error_.empty()) {
    ImGui::TextDisabled("%s", ui_.text(busy ? "tools.busy" : "optimize.recalculate"));
  }
  message(modal_error_, ui_);
  ImGui::Spacing();
  ImGui::Separator();
  ImGui::BeginDisabled(busy);
  if (ImGui::Button(ui_.text("optimize.analyze")))
    analyze_size();
  ImGui::SameLine();
  ImGui::BeginDisabled(!state.result);
  if (ImGui::Button(ui_.text("optimize.save"))) {
    ImGui::CloseCurrentPopup();
    choose(Action::SaveOptimized);
  }
  ImGui::EndDisabled();
  ImGui::SameLine();
  if (!busy && dismiss(ui_))
    state.result.reset();
  ImGui::EndDisabled();
}

bool StudioUi::show_comparison(const std::filesystem::path& path) {
  if (!prepare_tool())
    return false;
  auto other = std::make_unique<StudioController>();
  if (!report(other->open_file(path)))
    return false;
  if (!other->page_count() && !tab().model.page_count())
    return false;
  compare_ = {};
  compare_.other = std::move(other);
  compare_.page = static_cast<int>(tab().model.current_page()) + 1;
  compare_page();
  popup_ = Popup::Compare;
  return true;
}

void StudioUi::compare_page() {
  auto& view = compare_;
  view.result.reset();
  view.textures = {};
  view.changes.clear();
  view.selected.reset();
  modal_error_.clear();
  auto index = [page = static_cast<std::size_t>(view.page - 1)](
                   const StudioController& model) -> std::optional<std::size_t> {
    if (page >= model.page_count())
      return {};
    return page;
  };
  const auto& model = tab().model;
  view.job = run_task([left = *model.document(), right = *view.other->document(), a = index(model),
                       b = index(*view.other), dpi = view.dpi, options = model.display_options()] {
    return render::compare_pages(left, a, right, b, dpi, options);
  });
}

void StudioUi::compare_dialog() {
  auto& v = compare_;
  if (ready(v.job)) {
    auto result = v.job.get();
    if (!result)
      modal_error_.error(result.error());
    else {
      v.result = std::move(result.value());
      for (std::size_t i = 0; i < v.result->spans.size(); ++i)
        if (v.result->spans[i].kind != render::DiffKind::Unchanged)
          v.changes.push_back(i);
    }
  }
  const auto pages = static_cast<int>(std::max(tab().model.page_count(), v.other->page_count()));
  const auto em = ImGui::GetFontSize();
  ImGui::BeginDisabled(v.job.valid());
  ImGui::BeginDisabled(v.page <= 1);
  if (ImGui::ArrowButton("##prev", ImGuiDir_Left)) {
    --v.page;
    compare_page();
  }
  ImGui::EndDisabled();
  ImGui::SameLine();
  ImGui::Text("%d / %d", v.page, pages);
  ImGui::SameLine();
  ImGui::BeginDisabled(v.page >= pages);
  if (ImGui::ArrowButton("##next", ImGuiDir_Right)) {
    ++v.page;
    compare_page();
  }
  ImGui::EndDisabled();
  ImGui::SameLine(0, em);
  ImGui::SetNextItemWidth(6 * em);
  if (ImGui::BeginCombo("##dpi", ui_.tr_fmt("status.dpi", {std::to_string(v.dpi)}).c_str())) {
    for (int dpi : {72, 96, 144, 200, 300, 600}) {
      if (ImGui::Selectable(ui_.tr_fmt("status.dpi", {std::to_string(dpi)}).c_str(),
                            dpi == v.dpi)) {
        v.dpi = dpi;
        compare_page();
      }
    }
    ImGui::EndCombo();
  }
  ImGui::SameLine(0, em);
  if (ImGui::RadioButton(ui_.text("diff.side"), !v.overlay))
    v.overlay = false;
  ImGui::SameLine();
  if (ImGui::RadioButton(ui_.text("diff.overlay"), v.overlay))
    v.overlay = true;
  ImGui::SameLine(0, em);
  if (ImGui::SmallButton(" - "))
    v.zoom = std::max(1.f, v.zoom / 1.25f);
  ImGui::SameLine();
  if (ImGui::SmallButton(ui_.text("action.page")))
    v.zoom = 1;
  ImGui::SameLine();
  if (ImGui::SmallButton(" + "))
    v.zoom = std::min(8.f, v.zoom * 1.25f);
  ImGui::SameLine();
  const bool closed = !v.job.valid() && dismiss(ui_, "menu.close");
  ImGui::EndDisabled();
  if (closed && !v.job.valid()) {
    v = {};
    return;
  }
  ImGui::Separator();
  if (!v.result) {
    if (v.job.valid())
      ImGui::TextDisabled("%s", ui_.text("tools.busy"));
    message(modal_error_, ui_);
    return;
  }

  const auto& diff = *v.result;
  const auto& img = diff.visual.image;
  const auto red = ImVec4{.89f, .24f, .29f, 1}, added = ImVec4{.02f, .59f, .67f, 1};
  const float text_width = std::clamp(ImGui::GetContentRegionAvail().x * .22f, 13 * em, 18 * em);
  const float width = std::max(
      1.f, ImGui::GetContentRegionAvail().x - text_width - ImGui::GetStyle().ItemSpacing.x);
  if (ImGui::BeginChild("##visual", {width, 0}, ImGuiChildFlags_Borders,
                        ImGuiWindowFlags_HorizontalScrollbar)) {
    const auto area = ImGui::GetContentRegionAvail();
    const auto w = static_cast<float>(img.width), h = static_cast<float>(img.height);
    const auto cell = v.overlay ? area.x : (area.x - em) * .5f;
    const float factor = v.zoom * std::max(.01f, std::min(cell / w, (area.y - 2 * em) / h));
    auto page = [&](std::size_t slot, const render::Pixmap& pixels, const std::string& name) {
      ImGui::BeginGroup();
      ImGui::TextUnformatted(name.c_str());
      const auto origin = ImGui::GetCursorScreenPos();
      const float px = origin.x + std::max(0.f, (cell - w * factor) * .5f);
      const float py = origin.y + std::max(0.f, (area.y - 2 * em - h * factor) * .5f);
      auto* draw = ImGui::GetWindowDrawList();
      if (pixels.width && window_) {
        if (!v.textures[slot])
          v.textures[slot] = std::make_unique<GlTexture>(pixels);
        const auto texture = v.textures[slot]->id();
        if (texture)
          draw->AddImage(texture, {px, py},
                         {px + static_cast<float>(pixels.width) * factor,
                          py + static_cast<float>(pixels.height) * factor});
        else
          ImGui::TextDisabled("%s", ui_.text("diff.texture"));
      } else if (!pixels.width)
        ImGui::TextDisabled("%s", ui_.text("diff.absent"));
      // Match the sidebar's change colors without obscuring the artwork.
      // A selected word is emphasized in both views, even when it moved.
      const auto unit = factor * static_cast<float>(v.dpi) / 72.f;
      auto mark = [&](const std::optional<content::Rect>& box, bool selected) {
        if (!box)
          return;
        const ImVec2 a{px + unit * static_cast<float>(box->x0),
                       py + unit * static_cast<float>(box->y0)};
        const ImVec2 b{px + unit * static_cast<float>(box->x1),
                       py + unit * static_cast<float>(box->y1)};
        if (selected) {
          draw->AddRectFilled(a, b, IM_COL32(255, 197, 17, 80));
          draw->AddRect(a, b, IM_COL32(243, 157, 0, 255), 1, 0, 2 * scale_);
        } else {
          draw->AddRectFilled(a, b,
                              slot == 0 ? IM_COL32(224, 48, 65, 48) : IM_COL32(0, 162, 181, 52));
          draw->AddLine({a.x, b.y}, b,
                        slot == 0 ? IM_COL32(224, 48, 65, 235) : IM_COL32(0, 139, 157, 235),
                        scale_);
        }
      };
      if (slot != 2) {
        for (auto i : v.changes) {
          const auto& span = diff.spans[i];
          mark(slot == 0 ? span.before : span.after, false);
        }
      }
      if (v.selected) {
        const auto& span = diff.spans[*v.selected];
        if (slot != 1)
          mark(span.before, true);
        if (slot != 0)
          mark(span.after, true);
      }
      ImGui::Dummy({std::max(cell, w * factor), std::max(1.f, h * factor)});
      ImGui::EndGroup();
    };
    if (v.overlay)
      page(2, img, tab().model.display_name() + "   /   " + v.other->display_name());
    else {
      page(0, diff.before, tab().model.display_name());
      ImGui::SameLine(0, em);
      page(1, diff.after, v.other->display_name());
    }
  }
  ImGui::EndChild();
  ImGui::SameLine();
  if (ImGui::BeginChild("##words", {0, 0}, ImGuiChildFlags_Borders)) {
    ImGui::TextDisabled("%s", ui_.text("diff.pixels"));
    ImGui::Text("%.4f%%   (%zu)", diff.visual.changed_percent, diff.visual.changed_pixels);
    ImGui::SeparatorText(ui_.text("diff.text"));
    ImGui::TextColored(red, "-  %s", ui_.text("diff.removed"));
    ImGui::SameLine();
    ImGui::TextColored(added, "+  %s", ui_.text("diff.added"));
    ImGui::Checkbox(ui_.text("diff.unchanged"), &v.show_all);
    ImGui::Separator();
    if (v.changes.empty())
      ImGui::TextWrapped("%s", ui_.text("diff.same"));
    if (ImGui::BeginChild("##spans")) {
      ImGuiListClipper clip;
      clip.Begin(static_cast<int>(v.show_all ? diff.spans.size() : v.changes.size()));
      while (clip.Step())
        for (int i = clip.DisplayStart; i < clip.DisplayEnd; ++i) {
          const auto n = static_cast<std::size_t>(i);
          const auto idx = v.show_all ? n : v.changes[n];
          const auto& s = diff.spans[idx];
          const bool remove = s.kind == render::DiffKind::Removed,
                     add = s.kind == render::DiffKind::Added;
          ImGui::PushID(i);
          ImGui::PushStyleColor(ImGuiCol_Text, remove ? red
                                               : add  ? added
                                                      : ImGui::GetStyleColorVec4(ImGuiCol_Text));
          const auto pos = ImGui::GetCursorScreenPos();
          if (ImGui::Selectable("##word", idx == v.selected))
            v.selected = idx;
          ImGui::SetItemTooltip("%s", s.text.c_str());
          const auto label = (remove ? "-  " : add ? "+  " : "   ") + s.text;
          ImGui::GetWindowDrawList()->AddText(pos, ImGui::GetColorU32(ImGuiCol_Text),
                                              label.c_str());
          ImGui::PopStyleColor();
          ImGui::PopID();
        }
    }
    ImGui::EndChild();
  }
  ImGui::EndChild();
}

}  // namespace vellum::studio
