#include <imgui.h>
#include <misc/cpp/imgui_stdlib.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <set>
#include <utility>

#include "../../../src/common/files.hpp"
#include "file_dialog.hpp"
#include "studio_ui.hpp"
#include "vellum/crypto/primitives.hpp"
#include "vellum/crypto/store.hpp"

namespace vellum::studio {
namespace {

// Read directly into the guarded destination. Even a short read of a private
// key must not leave behind an unwiped temporary vector or a second string.
Result<void> read_credential(const std::string& path, std::string& output, std::size_t limit) {
  std::ifstream input(files::native_path(path), std::ios::binary | std::ios::ate);
  if (!input)
    return Error{ErrorCode::IoError, 0, "Failed to open file: " + path};
  const auto size = static_cast<std::streamoff>(input.tellg());
  if (size <= 0 || std::cmp_greater(size, limit) || !std::in_range<std::streamsize>(size))
    return Error{ErrorCode::IoError, 0, "Failed to read file bytes: " + path};
  output.resize(static_cast<std::size_t>(size));
  input.seekg(0);
  if (!input.read(output.data(), static_cast<std::streamsize>(size)))
    return Error{ErrorCode::IoError, 0, "Failed to read file bytes: " + path};
  return {};
}

template <class Enum>
bool choice(const char* label, Enum& value, Enum item, float width) {
  const bool selected = value == item;
  if (selected) {
    ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_Header));
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextLink));
  }
  const bool clicked = ImGui::Button(label, {width, 0});
  if (selected)
    ImGui::PopStyleColor(2);
  if (clicked)
    value = item;
  return clicked;
}

void file_input(const UiText& ui, const char* title, const char* filter, const char* hint,
                std::string& path) {
  ImGui::PushID(title);
  const float button_width =
      ImGui::CalcTextSize(ui.text("sign.browse")).x + 2 * ImGui::GetStyle().FramePadding.x;
  ImGui::SetNextItemWidth(-button_width - ImGui::GetStyle().ItemSpacing.x);
  ImGui::InputTextWithHint("##path", hint, &path);
  if (!path.empty())
    ImGui::SetItemTooltip("%s", path.c_str());
  ImGui::SameLine();
  if (ImGui::Button(ui.text("sign.browse"))) {
    const auto selected = file_dialog(ui, false, filter, title);
    if (selected.path && !selected.path->empty())
      path = files::utf8(*selected.path);
  }
  ImGui::PopID();
}

// The same normalized coordinates drive the interactive pad, the miniature
// placement preview and the final vector appearance in the PDF.
void draw_ink(const doc::InkStrokes& ink, const std::array<float, 3>& rgb, ImVec2 origin,
              ImVec2 size, float stroke_width) {
  auto* draw = ImGui::GetWindowDrawList();
  const auto color = ImGui::ColorConvertFloat4ToU32({rgb[0], rgb[1], rgb[2], 1});
  draw->PushClipRect(origin, {origin.x + size.x, origin.y + size.y}, true);
  for (const auto& stroke : ink) {
    for (const auto& [x, y] : stroke)
      draw->PathLineTo(
          {origin.x + size.x * static_cast<float>(x), origin.y + size.y * static_cast<float>(y)});
    draw->PathStroke(color, stroke_width);
  }
  draw->PopClipRect();
}

content::Point relative_mouse(ImVec2 origin, ImVec2 size) {
  const auto mouse = ImGui::GetMousePos();
  return {std::clamp((mouse.x - origin.x) / size.x, 0.f, 1.f),
          std::clamp((mouse.y - origin.y) / size.y, 0.f, 1.f)};
}

void signature_pad(const UiText& ui, doc::InkStrokes& ink, std::array<float, 3>& rgb) {
  const auto em = ImGui::GetFontSize();
  const ImVec2 origin = ImGui::GetCursorScreenPos();
  const ImVec2 size{std::max(1.f, ImGui::GetContentRegionAvail().x), em * 8.6f};
  const ImVec2 end{origin.x + size.x, origin.y + size.y};
  ImGui::InvisibleButton("##signature_pad", size);
  if (ImGui::IsItemHovered() || ImGui::IsItemActive())
    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
  if (ImGui::IsItemActivated())
    ink.emplace_back();
  if ((ImGui::IsItemActive() || ImGui::IsItemDeactivated()) && !ink.empty()) {
    const auto [x, y] = relative_mouse(origin, size);
    auto& path = ink.back();
    if (path.empty() || path.back() != doc::AnnotationPoint{x, y})
      path.push_back({x, y});
    if (ImGui::IsItemDeactivated() && path.size() < 2)
      ink.pop_back();
  }
  auto* draw = ImGui::GetWindowDrawList();
  draw->AddRectFilled(origin, end, IM_COL32_WHITE, em * .35f);
  draw->AddRect(origin, end, ImGui::GetColorU32(ImGuiCol_Border), em * .35f);
  const float line = origin.y + size.y * .77f;
  draw->AddLine({origin.x + em, line}, {end.x - em, line}, IM_COL32(198, 209, 223, 255));
  if (ink.empty()) {
    const auto* hint = ui.text("sign.draw");
    const auto text = ImGui::CalcTextSize(hint);
    draw->AddText({origin.x + (size.x - text.x) / 2, origin.y + (size.y - text.y) / 2},
                  IM_COL32(96, 115, 138, 255), hint);
  }
  draw_ink(ink, rgb, origin, size, em * .16f);
  ImGui::AlignTextToFramePadding();
  ImGui::TextUnformatted(ui.text("sign.ink"));
  ImGui::SameLine();
  ImGui::ColorEdit3(
      "##color", rgb.data(),
      ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel | ImGuiColorEditFlags_NoOptions);
  ImGui::SameLine();
  ImGui::BeginDisabled(ink.empty());
  if (ImGui::Button(ui.text("menu.undo")))
    ink.pop_back();
  ImGui::SameLine();
  if (ImGui::Button(ui.text("sign.clear")))
    ink.clear();
  ImGui::EndDisabled();
}

}  // namespace

void StudioUi::Signing::Password::clear() {
  crypto::secure_zero(std::as_writable_bytes(std::span(text)));
}

void StudioUi::show_sign() {
  auto& model = tab().model;
  if (!model.page_count() || !prepare_tool() || sign_.job.valid())
    return;
  sign_.password.clear();
  sign_ = {};
  sign_.tab = tab().id;
  sign_.revision = model.revision();
  sign_.page = static_cast<int>(model.current_page() + 1);
  std::set<std::string> names;
  if (auto fields = doc::list_form_fields(*model.document()))
    for (const auto& field : fields.value())
      names.insert(field.qualified_name.substr(0, field.qualified_name.find('.')));
  std::size_t n = 1;
  do {
    sign_.field = "Signature" + std::to_string(n++);
  } while (names.contains(sign_.field));
  popup_ = Popup::Sign;
}

void StudioUi::sign_identity() {
  using Source = Signing::Source;
  auto& s = sign_;
  ImGui::SeparatorText(ui_.text("sign.source"));
  const auto previous = s.source;
  const auto width = ImGui::GetContentRegionAvail().x;
  choice("PKCS#12", s.source, Source::Pkcs12, width * .25f);
  ImGui::SameLine();
  choice("PEM / DER", s.source, Source::Pem, width * .25f);
#ifdef _WIN32
  ImGui::SameLine();
  const bool refresh = choice(ui_.text("sign.store"), s.source, Source::Store, -1);
#else
  constexpr bool refresh = false;
#endif
  if (s.source != previous) {
    s.password.clear();
    modal_error_.clear();
  }
  if (s.source == Source::Pkcs12) {
    file_input(ui_, "sign.archive", "pfx", "PKCS#12   (.pfx, .p12)", s.pfx);
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##password", ui_.text("dialog.password_hint"), s.password.text.data(),
                             s.password.text.size(),
                             ImGuiInputTextFlags_Password | ImGuiInputTextFlags_NoUndoRedo);
  } else if (s.source == Source::Pem) {
    file_input(ui_, "sign.cert", "certificate", ui_.text("sign.cert"), s.certificate);
    file_input(ui_, "sign.key", "key", ui_.text("sign.key"), s.key);
  } else {
    if (refresh) {
      s.certificates.clear();
      s.selected = 0;
      modal_error_.clear();
      auto list = crypto::list_signing_certificates();
      if (!list) {
        modal_error_.error(list.error());
      } else {
        for (const auto& item : list.value()) {
          const auto& cert = item.certificate;
          s.certificates.emplace_back(
              item.id, cert.subject_cn + "   /   " + cert.issuer_cn + "   /   " + cert.serial_hex);
        }
      }
    }
    if (s.certificates.empty()) {
      ImGui::TextWrapped("%s", ui_.text("sign.empty_store"));
    } else {
      ImGui::SetNextItemWidth(-1);
      if (ImGui::BeginCombo("##certificates", s.certificates[s.selected].second.c_str())) {
        for (std::size_t i = 0; i < s.certificates.size(); ++i) {
          ImGui::PushID(static_cast<int>(i));
          if (ImGui::Selectable(s.certificates[i].second.c_str(), i == s.selected))
            s.selected = i;
          ImGui::PopID();
        }
        ImGui::EndCombo();
      }
      ImGui::TextWrapped("%s", s.certificates[s.selected].first.c_str());
    }
  }
  ImGui::Checkbox("PAdES / CAdES", &s.cades);
  ImGui::SameLine();
  ImGui::Checkbox("RSA-PSS", &s.pss);
  ImGui::SetItemTooltip("%s", ui_.text("sign.pss"));
  ImGui::SameLine();
  const std::array digests{ui_.text("sign.auto"), "SHA-256", "SHA-384", "SHA-512"};
  ImGui::SetNextItemWidth(-1);
  if (ImGui::BeginCombo("##digest", digests[static_cast<std::size_t>(s.digest)])) {
    for (std::size_t i = 0; i < digests.size(); ++i)
      if (ImGui::Selectable(digests[i], static_cast<std::size_t>(s.digest) == i))
        s.digest = static_cast<int>(i);
    ImGui::EndCombo();
  }
}

void StudioUi::sign_appearance() {
  using Seal = Signing::Seal;
  auto& s = sign_;
  auto& a = s.appearance;
  const auto width = ImGui::GetContentRegionAvail().x;
  ImGui::SeparatorText(ui_.text("sign.appearance"));
  choice(ui_.text("sign.pad"), s.seal, Seal::Pad, width * .34f);
  ImGui::SameLine();
  choice(ui_.text("sign.image"), s.seal, Seal::Image, width * .31f);
  ImGui::SameLine();
  choice(ui_.text("sign.text"), s.seal, Seal::Text, -1);
  if (s.seal == Seal::Pad)
    signature_pad(ui_, a.strokes, s.color);
  else if (s.seal == Seal::Image)
    file_input(ui_, "sign.image", "image", "PNG / JPEG", s.image);
  ImGui::SeparatorText(ui_.text("sign.details"));
  ImGui::SetNextItemWidth(-1);
  ImGui::InputTextWithHint("##reason", ui_.text("sign.reason"), &s.reason);
  ImGui::SetNextItemWidth(-1);
  ImGui::InputTextWithHint("##location", ui_.text("sign.location"), &s.location);
  if (ImGui::TreeNode(ui_.label("sign.display").c_str())) {
    ImGui::Checkbox(ui_.text("sign.name"), &a.show_name);
    ImGui::SameLine();
    ImGui::Checkbox(ui_.text("sign.date"), &a.show_date);
    ImGui::Checkbox(ui_.text("sign.reason"), &a.show_reason);
    ImGui::SameLine();
    ImGui::Checkbox(ui_.text("sign.location"), &a.show_location);
    stamp_font_picker(a.font, s.font_filter, ui_);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(ui_.text("sign.field"));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-1);
    ImGui::InputText("##field", &s.field);
    ImGui::TreePop();
  }
}

void StudioUi::sign_placement() {
  auto& s = sign_;
  auto& model = tab().model;
  ImGui::SeparatorText(ui_.text("sign.place"));
  ImGui::TextWrapped("%s", ui_.text("sign.drag"));
  const auto em = ImGui::GetFontSize();
  ImGui::SetNextItemWidth(em * 8);
  ImGui::InputInt("##number", &s.page, 1, 10, ImGuiInputTextFlags_EnterReturnsTrue);
  s.page = std::clamp(s.page, 1, static_cast<int>(model.page_count()));
  const auto index = static_cast<std::size_t>(s.page - 1);
  ImGui::SameLine();
  ImGui::TextDisabled(
      "%s", ui_.tr_fmt("status.page", {std::to_string(s.page), std::to_string(model.page_count())})
                .c_str());
  const auto sheet = model.page_bounds(index);
  if (sheet.empty())
    return;
  const auto w = sheet.width(), h = sheet.height();
  if (s.preview_page != index) {
    s.start.reset();
    if (s.preview_page || s.rect.empty())
      s.rect = {w * .49, h * .805, w * .94, h * .94};
    s.preview_page = index;
    s.page_texture.reset();
    if (window_) {
      const int dpi = static_cast<int>(std::clamp(72 * 1250 / std::max(w, h), 1., 300.));
      const auto pixels = model.render_page_at_dpi(index, dpi);
      if (pixels)
        s.page_texture = std::make_unique<GlTexture>(*pixels.value());
      else
        modal_error_.error(pixels.error());
    }
  }
  if (window_ && (!s.page_texture || !s.page_texture->id())) {
    ImGui::TextWrapped("%s", ui_.text("status.upload"));
    return;
  }
  const auto area = ImGui::GetContentRegionAvail();
  const auto side = std::max(1.f, area.x - em);
  const auto height = std::max(em * 8, area.y - em * 3.4f);
  const auto factor = std::min(side / w, height / h);
  const ImVec2 size{std::max(1.f, static_cast<float>(w * factor)),
                    std::max(1.f, static_cast<float>(h * factor))};
  const auto at = ImGui::GetCursorScreenPos();
  const ImVec2 a{at.x + (area.x - size.x) / 2, at.y + (height + em - size.y) / 2};
  const ImVec2 b{a.x + size.x, a.y + size.y};
  auto* draw = ImGui::GetWindowDrawList();
  draw->AddRectFilled(at, {at.x + area.x, at.y + height + em}, ImGui::GetColorU32(ImGuiCol_FrameBg),
                      em * .4f);
  draw->AddRectFilled(a, b, IM_COL32_WHITE);
  if (s.page_texture)
    draw->AddImage(s.page_texture->id(), a, b);
  draw->AddRect(a, b, ImGui::GetColorU32(ImGuiCol_Border));
  ImGui::SetCursorScreenPos(a);
  ImGui::InvisibleButton("##signature_rect", size);
  if (ImGui::IsItemHovered() || ImGui::IsItemActive())
    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
  const auto normalized = relative_mouse(a, size);
  const content::Point cursor{normalized.x * w, normalized.y * h};
  if (ImGui::IsItemActivated())
    s.start = cursor;
  if (s.start && (ImGui::IsItemActive() || ImGui::IsItemDeactivated())) {
    const content::Rect next{std::min(cursor.x, s.start->x), std::min(cursor.y, s.start->y),
                             std::max(cursor.x, s.start->x), std::max(cursor.y, s.start->y)};
    if (!next.empty())
      s.rect = next;
    if (ImGui::IsItemDeactivated())
      s.start.reset();
  }
  const auto& r = s.rect;
  const ImVec2 p{a.x + size.x * static_cast<float>(r.x0 / w),
                 a.y + size.y * static_cast<float>(r.y0 / h)};
  const ImVec2 q{a.x + size.x * static_cast<float>(r.x1 / w),
                 a.y + size.y * static_cast<float>(r.y1 / h)};
  const auto color = IM_COL32(0, 125, 105, 255);
  draw->AddRectFilled(p, q, IM_COL32(192, 240, 227, 220));
  draw->AddRect(p, q, color, 0, scale_ * 1.5f);
  for (const auto corner : {p, q, ImVec2{p.x, q.y}, ImVec2{q.x, p.y}})
    draw->AddCircleFilled(corner, scale_ * 3, color);
  const auto& mark = s.appearance;
  const bool has_text = mark.show_name || mark.show_date ||
                        (mark.show_reason && !s.reason.empty()) ||
                        (mark.show_location && !s.location.empty());
  const bool has_ink = s.seal == Signing::Seal::Pad && !mark.strokes.empty();
  auto left = p.x;
  if (has_ink) {
    const float pad = std::min((q.x - p.x) * .04f, (q.y - p.y) * .11f);
    const float width = (q.x - p.x) * (has_text ? .46f : 1.f);
    draw_ink(mark.strokes, s.color, {p.x + pad, p.y + pad}, {width - 2 * pad, q.y - p.y - 2 * pad},
             scale_);
    left += width;
    if (has_text)
      draw->AddLine({left, p.y + pad}, {left, q.y - pad}, IM_COL32(124, 185, 174, 255));
  }
  const auto* label = ui_.text(has_ink && mark.show_name ? "sign.name" : "sign.mark");
  const auto text = ImGui::CalcTextSize(label);
  if (text.x < q.x - left && text.y < q.y - p.y)
    draw->AddText({(left + q.x - text.x) / 2, (p.y + q.y - text.y) / 2}, color, label);
  ImGui::SetCursorScreenPos({at.x, at.y + height + em + ImGui::GetStyle().ItemSpacing.y});
  ImGui::TextDisabled("%.1f x %.1f pt    (%.1f, %.1f)", r.width(), r.height(), r.x0, r.y0);
}

void StudioUi::begin_signing() {
  auto& s = sign_;
  auto& model = tab().model;
  if (tab().id != s.tab || model.revision() != s.revision) {
    modal_error_.set("sign.stale");
    return;
  }
  const auto page = static_cast<std::size_t>(s.page - 1);
  const auto rect = model.to_pdf_rect(page, s.rect);
  if (!rect) {
    modal_error_.error(rect.error());
    return;
  }
  auto input = model.signing_document();
  if (!input) {
    modal_error_.error(input.error());
    return;
  }
  auto options = std::make_unique<doc::SignOptions>();
  auto& opts = *options;
  opts.field_name = s.field;
  opts.reason = s.reason;
  opts.location = s.location;
  opts.rsa_pss = s.pss;
  opts.signature_slot_bytes = 32768;
  if (s.cades)
    opts.sub_filter = "ETSI.CAdES.detached";
  if (s.digest) {
    using Hash = crypto::DigestAlgorithm;
    constexpr std::array hashes{Hash::Sha256, Hash::Sha384, Hash::Sha512};
    opts.digest = hashes[static_cast<std::size_t>(s.digest - 1)];
  }
  auto& visible = opts.visible.emplace(s.appearance);
  visible.page_index = page;
  visible.rect = rect.value();
  if (s.seal == Signing::Seal::Pad)
    std::copy(s.color.begin(), s.color.end(), visible.ink_color.begin());
  else
    visible.strokes.clear();
  if (s.source == Signing::Source::Pkcs12)
    opts.password = s.password.text.data();
  if (s.source == Signing::Source::Store)
    opts.store_id = s.certificates.at(s.selected).first;
  s.password.clear();
  modal_error_.clear();
  // The worker owns its document snapshot and private key buffers. The tab
  // and dialog remain on the UI thread, including the destination picker.
  s.job = std::async(
      std::launch::async,
      [document = std::move(input.value()), options = std::move(options), source = s.source,
       certificate = s.certificate, key = s.key, pfx = s.pfx,
       image = s.seal == Signing::Seal::Image
                   ? s.image
                   : std::string{}]() mutable -> Result<std::vector<std::byte>> {
        try {
          auto credentials = std::move(options);
          const auto limit = document.limits().max_string_bytes;
          if (source == Signing::Source::Pkcs12) {
            auto archive = read_credential(pfx, credentials->pkcs12, limit);
            if (!archive)
              return archive.error();
          } else if (source == Signing::Source::Pem) {
            auto cert = read_credential(certificate, credentials->cert_pem_or_der, limit);
            if (!cert)
              return cert.error();
            auto secret = read_credential(key, credentials->key_pem_or_der, limit);
            if (!secret)
              return secret.error();
          }
          if (!image.empty()) {
            auto bytes = files::read_file_bytes(image, document.limits().max_decompressed_bytes);
            if (!bytes)
              return bytes.error();
            if (bytes.value().empty())
              return Error{ErrorCode::IoError, 0, "Failed to read file bytes: " + image};
            credentials->visible->image = std::move(bytes.value());
          }
          return doc::SignatureSigner::sign_incremental(document, *credentials);
        } catch (const std::bad_alloc&) {
          return Error{ErrorCode::ContainerLimitExceeded, 0, "Insufficient memory"};
        } catch (const std::filesystem::filesystem_error& error) {
          return Error{ErrorCode::IoError, 0, error.what()};
        }
      });
}

void StudioUi::sign_dialog() {
  auto& s = sign_;
  if (s.job.valid() && s.job.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
    auto result = s.job.get();
    if (result) {
      s.output = std::move(result.value());
      ImGui::CloseCurrentPopup();
      choose(Action::SaveSigned);
      return;
    }
    modal_error_.error(result.error());
  }
  const auto space = ImGui::GetContentRegionAvail();
  const auto em = ImGui::GetFontSize();
  const bool stacked = space.x < 50 * em;
  const float height = std::max(em * 12, space.y - 3.5f * em);
  const bool busy = s.job.valid();
  ImGui::BeginDisabled(busy);
  if (ImGui::BeginChild("sign_settings", {stacked ? 0.f : space.x * .53f, height},
                        ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar)) {
    sign_identity();
    sign_appearance();
  }
  ImGui::EndChild();
  if (!stacked)
    ImGui::SameLine();
  if (ImGui::BeginChild("sign_preview", {0, height}, ImGuiChildFlags_Borders))
    sign_placement();
  ImGui::EndChild();
  ImGui::Separator();
  const bool missing =
      s.field.empty() || !s.preview_page || s.rect.empty() ||
      (window_ && (!s.page_texture || !s.page_texture->id())) ||
      (s.source == Signing::Source::Pkcs12 && s.pfx.empty()) ||
      (s.source == Signing::Source::Pem && (s.key.empty() || s.certificate.empty())) ||
      (s.source == Signing::Source::Store && s.certificates.empty()) ||
      (s.seal == Signing::Seal::Pad && s.appearance.strokes.empty()) ||
      (s.seal == Signing::Seal::Image && s.image.empty());
  ImGui::BeginDisabled(missing);
  ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_Header));
  ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextLink));
  if (ImGui::Button(ui_.text("sign.save")))
    begin_signing();
  ImGui::PopStyleColor(2);
  ImGui::EndDisabled();
  ImGui::SameLine();
  if (ImGui::Button(ui_.text("action.cancel")) ||
      (!s.job.valid() && ImGui::IsKeyPressed(ImGuiKey_Escape, false))) {
    s.password.clear();
    s.appearance.strokes.clear();
    modal_error_.clear();
    ImGui::CloseCurrentPopup();
  }
  ImGui::EndDisabled();
  ImGui::SameLine();
  ImGui::AlignTextToFramePadding();
  if (!modal_error_.empty()) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4{.88f, .33f, .28f, 1});
    ImGui::TextWrapped("%s", modal_error_.render(ui_).c_str());
    ImGui::PopStyleColor();
  } else {
    ImGui::TextDisabled("%s", ui_.text(busy ? "tools.busy" : "sign.copy"));
  }
}

namespace {

std::string utc_label(std::string stamp) {
  if (stamp.size() == 13 && stamp.back() == 'Z')
    stamp.insert(0, stamp[0] < '5' ? "20" : "19");
  if (stamp.size() < 15 || stamp.back() != 'Z' || stamp.find_first_not_of("0123456789") != 14)
    return stamp;
  return stamp.substr(0, 4) + "-" + stamp.substr(4, 2) + "-" + stamp.substr(6, 2) + "  " +
         stamp.substr(8, 2) + ":" + stamp.substr(10, 2) + ":" +
         stamp.substr(12, stamp.size() - 13) + " UTC";
}

void report_signature(const UiText& ui, const doc::SignatureInfo& item, bool modified) {
  const bool valid = item.byte_range_valid && item.digest_valid && item.signature_valid;
  const bool unmodified = valid && item.covers_whole_document && !modified;
  const auto positive = ImGui::GetStyleColorVec4(ImGuiCol_TextLink);
  const auto neutral = ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
  const bool dark = ImGui::GetStyleColorVec4(ImGuiCol_WindowBg).x < .5f;
  const ImVec4 warning = dark ? ImVec4{1, .77f, .36f, 1} : ImVec4{.61f, .34f, .04f, 1};
  const ImVec4 negative = dark ? ImVec4{1, .58f, .55f, 1} : ImVec4{.73f, .17f, .17f, 1};
  if (ImGui::BeginTable("##status", 2, ImGuiTableFlags_SizingStretchProp)) {
    ImGui::TableSetupColumn("##label", ImGuiTableColumnFlags_WidthStretch, 1.65f);
    ImGui::TableSetupColumn("##value", ImGuiTableColumnFlags_WidthStretch, 1.f);
    auto line = [&](const char* label, const char* value, ImVec4 color) {
      ImGui::TableNextRow();
      ImGui::TableNextColumn();
      ImGui::TextWrapped("%s", ui.text(label));
      ImGui::TableNextColumn();
      ImGui::PushStyleColor(ImGuiCol_Text, color);
      ImGui::TextWrapped("%s", ui.text(value));
      ImGui::PopStyleColor();
    };
    line("sign.integrity", valid ? "sign.valid" : "sign.invalid", valid ? positive : negative);
    line("sign.unmodified", unmodified ? "sign.yes" : "sign.no",
         unmodified ? positive
         : valid    ? warning
                    : negative);
    line("sign.trust",
         item.trusted       ? "sign.trusted"
         : item.chain_valid ? "sign.untrusted"
                            : "sign.incomplete",
         item.trusted ? positive : warning);
    if (!item.trust_message.empty())
      ImGui::SetItemTooltip("%s", ui.diagnostic(item.trust_message).c_str());
    line("sign.timestamp",
         !item.timestamp_present  ? "sign.absent"
         : !item.timestamp_valid  ? "sign.invalid"
         : item.timestamp_trusted ? "sign.trusted"
                                  : "sign.untrusted",
         !item.timestamp_present  ? neutral
         : !item.timestamp_valid  ? negative
         : item.timestamp_trusted ? positive
                                  : warning);
    ImGui::EndTable();
  }
  if (item.timestamp_valid) {
    ImGui::TextColored(item.timestamp_trusted ? positive : warning, "%s",
                       utc_label(item.timestamp_time).c_str());
    ImGui::TextWrapped("%s   %s", ui.text("sign.tsa"), item.tsa_name.c_str());
  }
  if (valid && !unmodified)
    ImGui::TextWrapped("%s", ui.text(modified ? "sign.unsaved" : "sign.later"));
  if (!item.trusted && !item.trust_message.empty())
    ImGui::TextWrapped("%s", ui.diagnostic(item.trust_message).c_str());
  if (item.certificate) {
    const auto& cert = *item.certificate;
    ImGui::SeparatorText(ui.text("sign.certificate"));
    ImGui::TextWrapped("%s", cert.subject_cn.c_str());
    ImGui::TextDisabled("%s   /   %zu bit", item.algorithm.c_str(), cert.key_bits);
    const auto detail = [&](const char* key, const std::string& value) {
      if (!value.empty())
        ImGui::TextWrapped("%s   %s", ui.text(key), value.c_str());
    };
    detail("sign.issuer", cert.issuer_cn);
    detail("sign.serial", cert.serial_hex);
    detail("sign.from", utc_label(cert.not_before));
    detail("sign.until", utc_label(cert.not_after));
    detail("sign.reason", item.reason);
    detail("sign.location", item.location);
  }
  if (!item.issues.empty() && ImGui::TreeNode(ui.label("sign.issues").c_str())) {
    for (const auto& issue : item.issues) ImGui::TextWrapped("%s", ui.diagnostic(issue).c_str());
    ImGui::TreePop();
  }
}

}  // namespace

Result<void> Inspector::load_trust_anchors(const std::string& path) {
  std::string pem;
  if (!path.empty()) {
    auto loaded = read_credential(path, pem, SecurityLimits{}.max_string_bytes);
    if (!loaded)
      return loaded.error();
    if (pem.find("-----BEGIN CERTIFICATE-----") == std::string::npos)
      return Error{ErrorCode::SyntaxError, 0, "Expected PEM certificates"};
  }
  verify_options_.trust_anchors_pem = std::move(pem);
  anchor_entry_ = anchor_path_ = path;
  signatures_.reset();
  verifying_revision_ = 0;
  return {};
}

void Inspector::signatures(StudioController& model, Status& status, const UiText& ui) {
  ImGui::SeparatorText(ui.text("sign.signatures"));
  ImGui::BeginDisabled(!model.page_count());
  if (ImGui::Button(ui.label("menu.sign").c_str()))
    sign_requested = true;
  ImGui::EndDisabled();
  ImGui::SameLine();
  ImGui::BeginDisabled(verifying());
  if (ImGui::Button(ui.label("sign.options").c_str()))
    ImGui::OpenPopup("##trust");
  if (ImGui::BeginPopup("##trust")) {
    ImGui::SeparatorText(ui.text("sign.anchors"));
    ImGui::PushItemWidth(15 * ImGui::GetFontSize());
    if (ImGui::Button(ui.label("sign.browse").c_str())) {
      const auto file = file_dialog(ui, false, "pem", "sign.anchors");
      if (file.path && !file.path->empty())
        anchor_entry_ = files::utf8(*file.path);
    }
    ImGui::SameLine();
    ImGui::InputTextWithHint("##pem", "PEM", &anchor_entry_);
    ImGui::PopItemWidth();
#ifdef _WIN32
    if (ImGui::Checkbox(ui.text("sign.os"), &verify_options_.use_os_trust))
      signatures_.reset();
#endif
    if (ImGui::Button(ui.label("sign.verify").c_str())) {
      auto loaded = load_trust_anchors(anchor_entry_);
      if (loaded)
        ImGui::CloseCurrentPopup();
      else
        status.error(loaded.error());
    }
    ImGui::SameLine();
    if (ImGui::Button(ui.label("sign.reset").c_str())) {
      verify_options_.use_os_trust = false;
      (void)load_trust_anchors({});
      ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
  }
  ImGui::EndDisabled();
  if (!anchor_path_.empty()) {
    const auto name = files::utf8(files::native_path(anchor_path_).filename());
    ImGui::TextDisabled("%s   %s", ui.text("sign.anchors"), name.c_str());
    ImGui::SetItemTooltip("%s", anchor_path_.c_str());
  }
  if (verify_options_.use_os_trust)
    ImGui::TextDisabled("%s", ui.text("sign.os"));

  if (verifying() && verification_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
    auto result = verification_.get();
    if (verifying_revision_ == model.revision()) {
      signatures_ = std::move(result);
      if (*signatures_ && !signatures_->value().empty()) {
        const auto& values = signatures_->value();
        selected_signature_ = values.size() - 1;
        for (std::size_t i = 0; i < values.size(); ++i)
          if (values[i].covers_whole_document)
            selected_signature_ = i;
      }
    }
  }
  if (!signatures_ && !verifying()) {
    verifying_revision_ = model.revision();
    verification_ =
        std::async(std::launch::async,
                   [document = *model.document(), options = verify_options_]() -> Verification {
                     try {
                       return doc::SignatureVerifier::verify_all(document, options);
                     } catch (const std::bad_alloc&) {
                       return Error{ErrorCode::ContainerLimitExceeded, 0, "Insufficient memory"};
                     }
                   });
  }
  if (!signatures_) {
    ImGui::TextDisabled("%s", ui.text("sign.verifying"));
  } else if (!*signatures_) {
    ImGui::TextWrapped("%s", ui.error(signatures_->error()).c_str());
  } else if (signatures_->value().empty()) {
    ImGui::TextDisabled("%s", ui.text("sign.none"));
  } else {
    const auto& values = signatures_->value();
    const auto label = [&](std::size_t i) {
      return std::to_string(i + 1) + " / " + std::to_string(values.size()) + "    " +
             values[i].field_name;
    };
    ImGui::SetNextItemWidth(-1);
    if (ImGui::BeginCombo("##signature", label(selected_signature_).c_str())) {
      for (std::size_t i = 0; i < values.size(); ++i) {
        ImGui::PushID(static_cast<int>(i));
        if (ImGui::Selectable(label(i).c_str(), i == selected_signature_))
          selected_signature_ = i;
        ImGui::PopID();
      }
      ImGui::EndCombo();
    }
    report_signature(ui, values[selected_signature_], model.is_modified());
  }
}

}  // namespace vellum::studio
