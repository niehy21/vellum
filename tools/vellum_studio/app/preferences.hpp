#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "page_layout.hpp"
#include "studio_controller.hpp"
#include "vellum/i18n/i18n.hpp"

namespace vellum::studio {

struct Preferences {
  bool theme_dark = true;
  i18n::Locale locale = i18n::detect_system_locale();
  PageLayoutMode page_layout_mode = PageLayoutMode::Continuous;
  ZoomMode zoom_mode = ZoomMode::FitPage;
  bool dpi_auto = true;
  int dpi = 150;
  bool show_sidebar = true;
  bool show_inspector = true;
  std::string ocr_executable;
  std::string ocr_languages = "eng";
  std::vector<std::string> recent_files;  // UTF-8, most recent first.

  void remember_file(const std::filesystem::path& path);
  bool operator==(const Preferences&) const = default;
};

std::string_view layout_name(PageLayoutMode mode);
std::optional<PageLayoutMode> parse_layout(std::string_view name);

// Returns `<executable_dir>/config.ini`. An empty path disables reads/writes.
// Missing or malformed INI keys fall back to the defaults above.
std::filesystem::path preferences_path();
Preferences load_preferences(const std::filesystem::path& path);
bool save_preferences(const std::filesystem::path& path, const Preferences& prefs);

}  // namespace vellum::studio
