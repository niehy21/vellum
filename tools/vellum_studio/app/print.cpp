#include "print.hpp"

#include <imgui.h>
#include <misc/cpp/imgui_stdlib.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>

#include "vellum/render/rasterizer.hpp"

#ifdef _WIN32
#include "print_gdi.hpp"

// Common dialogs require the Windows types above.
#include <commdlg.h>
#else
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>

#include "vellum/doc/assembly.hpp"
#include "vellum/doc/writer.hpp"
extern char** environ;
#endif

namespace vellum::studio {
namespace {

Error print_error() {
  return {ErrorCode::IoError, 0, "Could not print the document"};
}

#ifdef _WIN32

// The dialog owns two movable global handles and returns a printer DC.
// Abort on every early return, including raster errors after StartPage.
struct Printer {
  PRINTDLGW dialog{};
  bool started = false;
  ~Printer() {
    if (started)
      AbortDoc(dialog.hDC);
    if (dialog.hDC)
      DeleteDC(dialog.hDC);
    if (dialog.hDevMode)
      GlobalFree(dialog.hDevMode);
    if (dialog.hDevNames)
      GlobalFree(dialog.hDevNames);
  }
};

Result<bool> send_job(StudioController& model, const PrintOptions& options,
                      const std::vector<std::size_t>& pages) {
  Printer printer;
  auto& dialog = printer.dialog;
  dialog.lStructSize = sizeof(dialog);
  dialog.hwndOwner = GetActiveWindow();
  dialog.Flags = PD_RETURNDC | PD_NOPAGENUMS | PD_NOSELECTION | PD_USEDEVMODECOPIESANDCOLLATE |
                 PD_HIDEPRINTTOFILE;
  dialog.nCopies = 1;
  if (!PrintDlgW(&dialog)) {
    if (CommDlgExtendedError() == 0)
      return false;
    return print_error();
  }
  const HDC dc = dialog.hDC;
  if (!dc)
    return print_error();
  const auto name = model.file_path().filename().wstring();
  DOCINFOW info{};
  info.cbSize = sizeof(info);
  info.lpszDocName = name.empty() ? L"Vellum Studio" : name.c_str();
  if (StartDocW(dc, &info) <= 0)
    return print_error();
  printer.started = true;
  const PrintArea area{GetDeviceCaps(dc, HORZRES), GetDeviceCaps(dc, VERTRES),
                       GetDeviceCaps(dc, LOGPIXELSX), GetDeviceCaps(dc, LOGPIXELSY)};
  for (auto index : pages) {
    const auto target = print_rect(model.page_bounds(index), area, options.fit);
    if (!target || StartPage(dc) <= 0)
      return print_error();
    SetStretchBltMode(dc, HALFTONE);
    SetBrushOrgEx(dc, 0, 0, nullptr);
    const auto result =
        print_bands(model, index, options.dpi, *target, GdiBandWriter{dc, area.height});
    if (!result)
      return result.error();
    if (EndPage(dc) <= 0)
      return print_error();
  }
  if (EndDoc(dc) <= 0)
    return print_error();
  printer.started = false;
  return true;
}

#else

Result<bool> send_job(StudioController& model, const PrintOptions& options,
                      const std::vector<std::size_t>& pages) {
  // Spool just the selected pages of the current edited snapshot. An anonymous
  // file avoids shell quoting, dangling files, and a SIGPIPE if lpr exits early.
  auto selected = doc::assemble_pages({{model.document(), pages}});
  if (!selected)
    return selected.error();
  auto bytes = doc::Writer::write(selected.value());
  if (!bytes)
    return bytes.error();
  std::unique_ptr<std::FILE, decltype(&std::fclose)> spool(std::tmpfile(), std::fclose);
  if (!spool ||
      std::fwrite(bytes.value().data(), 1, bytes.value().size(), spool.get()) !=
          bytes.value().size() ||
      std::fseek(spool.get(), 0, SEEK_SET) != 0)
    return print_error();
  std::string scaling = options.fit ? "print-scaling=fit" : "print-scaling=none";
  std::string resolution = "Resolution=" + std::to_string(options.dpi) + "dpi";
  char program[] = "lpr", option[] = "-o";
  char* args[]{program, option, scaling.data(), option, resolution.data(), nullptr};
  pid_t child{};
  posix_spawn_file_actions_t actions;
  if (posix_spawn_file_actions_init(&actions) != 0)
    return print_error();
  const bool launched =
      posix_spawn_file_actions_adddup2(&actions, fileno(spool.get()), STDIN_FILENO) == 0 &&
      posix_spawnp(&child, program, &actions, nullptr, args, environ) == 0;
  posix_spawn_file_actions_destroy(&actions);
  if (!launched)
    return print_error();
  int status = 0;
  while (waitpid(child, &status, 0) < 0) {
    if (errno != EINTR)
      return print_error();
  }
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
    return print_error();
  return true;
}
#endif

}  // namespace

Result<std::vector<std::size_t>> PrintOptions::pages(std::size_t count, std::size_t current) const {
  if (!count || (range == Range::Current && current >= count))
    return Error{ErrorCode::NotFound, 0, "Page index out of range"};
  if (range == Range::Current)
    return std::vector<std::size_t>{current};
  if (range == Range::All)
    return doc::parse_page_range("1-z", count);
  return doc::parse_page_range(custom, count);
}

std::optional<PrintRect> print_rect(content::Rect page, PrintArea area, bool fit) {
  double w = page.width() * area.dpi_x / 72;
  double h = page.height() * area.dpi_y / 72;
  if (!(w > 0 && h > 0 && std::isfinite(w) && std::isfinite(h)) || area.width <= 0 ||
      area.height <= 0 || area.dpi_x <= 0 || area.dpi_y <= 0)
    return {};
  const double scale = fit ? std::min(area.width / w, area.height / h) : 1;
  if (!(w * scale <= std::numeric_limits<int>::max() &&
        h * scale <= std::numeric_limits<int>::max()))
    return {};
  const int width = std::max(1, static_cast<int>(std::round(w * scale)));
  const int height = std::max(1, static_cast<int>(std::round(h * scale)));
  return PrintRect{(area.width - width) / 2, (area.height - height) / 2, width, height};
}

Result<void> print_bands(StudioController& model, std::size_t index, int dpi, PrintRect target,
                         const PrintSink& sink) {
  if (!model.pending_redactions().empty())
    return Error{ErrorCode::SyntaxError, 0, "Apply or clear the pending redactions first"};
  if ((dpi != 150 && dpi != 300 && dpi != 600) || target.width <= 0 || target.height <= 0 ||
      target.y > std::numeric_limits<int>::max() - target.height)
    return print_error();
  const auto list = model.display_list(index);
  if (!list)
    return list.error();
  const auto& page = *list.value();
  const double width = std::ceil(page.width * dpi / 72);
  const double height = std::ceil(page.height * dpi / 72);
  if (!(width >= 1 && width <= render::RasterOptions{}.max_dimension && height >= 1 &&
        height <= std::numeric_limits<int>::max()))
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "Raster dimension limit exceeded"};
  const int rows = static_cast<int>(height);
  const double px = dpi / 72.0;
  // Share the same rounded edge between consecutive bands. This avoids seams
  // when the printer's device DPI differs from the selected raster DPI.
  const auto edge = [&](int y) {
    return target.y + static_cast<int>(std::lround(static_cast<double>(y) * target.height / rows));
  };
  const int step = std::min(1024, 4 * 1024 * 1024 / static_cast<int>(width));
  for (int y = 0; y < rows;) {
    const int end = y + std::min(step, rows - y);
    const auto top = edge(y), bottom = edge(end);
    if (bottom > top) {
      auto tile = render::rasterize_region(page, dpi, {0, y / px, page.width, end / px}, {},
                                           model.document()->limits());
      if (!tile)
        return tile.error();
      auto& pixels = tile.value().pixmap;
      for (std::size_t i = 0; i < pixels.rgba.size(); i += 4)
        std::swap(pixels.rgba[i], pixels.rgba[i + 2]);
      if (!sink({target.x, top, target.width, bottom - top}, pixels))
        return print_error();
    }
    y = end;
  }
  return {};
}

void PrintOptions::draw(StudioController& model, const UiText& ui, Status& status) {
  const float unit = ImGui::GetStyle().FontScaleDpi;
  ImGui::TextWrapped("%s", model.display_name().c_str());
  ImGui::Spacing();
  ImGui::SeparatorText(ui.text("print.pages"));
  const auto choice = [&](Range value, const char* key) {
    if (ImGui::RadioButton(ui.label(key).c_str(), range == value)) {
      range = value;
      error.clear();
    }
  };
  choice(Range::All, "print.all");
  ImGui::SameLine(0, 20 * unit);
  choice(Range::Current, "print.current");
  ImGui::SameLine(0, 20 * unit);
  choice(Range::Custom, "print.custom");
  ImGui::SetNextItemWidth(-1);
  if (ImGui::InputTextWithHint("##pages", ui.text("dialog.range"), &custom) ||
      ImGui::IsItemActivated()) {
    range = Range::Custom;
    error.clear();
  }
  ImGui::Spacing();
  ImGui::SeparatorText(ui.text("print.scaling"));
  if (ImGui::RadioButton(ui.label("print.fit").c_str(), fit))
    fit = true;
  ImGui::SameLine(0, 20 * unit);
  if (ImGui::RadioButton(ui.label("print.actual").c_str(), !fit))
    fit = false;
  ImGui::Spacing();
  ImGui::SeparatorText(ui.text("print.quality"));
  for (auto value : {150, 300, 600}) {
    if (value != 150)
      ImGui::SameLine(0, 20 * unit);
    if (ImGui::RadioButton((std::to_string(value) + " DPI").c_str(), dpi == value))
      dpi = value;
  }
  ImGui::Spacing();
  ImGui::Separator();
  if (!error.empty())
    ImGui::TextWrapped("%s", error.render(ui).c_str());
  if (ImGui::Button(ui.label("print.title").c_str(), {112 * unit, 0})) {
    auto selection = pages(model.page_count(), model.current_page());
    if (!selection)
      error.set("print.invalid");
    else if (!model.pending_redactions().empty())
      error.set("status.pending_edits");
    else {
      auto result = send_job(model, *this, selection.value());
      if (!result)
        error.error(result.error());
      else if (result.value()) {
        status.set("status.printed");
        ImGui::CloseCurrentPopup();
      }
    }
  }
  ImGui::SameLine();
  if (ImGui::Button(ui.label("action.cancel").c_str(), {112 * unit, 0}) ||
      ImGui::IsKeyPressed(ImGuiKey_Escape, false))
    ImGui::CloseCurrentPopup();
}

}  // namespace vellum::studio
