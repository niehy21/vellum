#include "preferences.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

#include "../../../src/common/files.hpp"
#include "case_fold.hpp"

namespace vellum::studio {
namespace fs = std::filesystem;
namespace {

constexpr std::size_t max_recent = 10;
constexpr std::size_t max_bytes = 1024 * 1024;

std::string_view zoom_name(ZoomMode mode) {
  switch (mode) {
    case ZoomMode::FitPage:
      return "fit_page";
    case ZoomMode::FitWidth:
      return "fit_width";
    case ZoomMode::Custom:
      return "custom";
  }
  return "fit_page";
}

bool valid_ini_value(std::string_view value) {
  return value.find_first_of("\r\n\0", 0, 3) == value.npos;
}

std::string_view trim(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
  return s;
}

std::optional<bool> parse_bool(std::string_view s) {
  if (s == "true" || s == "1")
    return true;
  if (s == "false" || s == "0")
    return false;
  return {};
}

std::optional<int> parse_int(std::string_view s) {
  int value = 0;
  const auto* end = s.data() + s.size();
  const auto [ptr, ec] = std::from_chars(s.data(), end, value);
  if (ec != std::errc{} || ptr != end)
    return {};
  return value;
}

fs::path executable_directory() {
#ifdef _WIN32
  std::wstring buffer(260, L'\0');
  for (;;) {
    const DWORD len = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (len == 0)
      return {};
    if (len < buffer.size()) {
      buffer.resize(len);
      return fs::path(buffer).parent_path();
    }
    if (buffer.size() >= 32768)
      return {};
    buffer.resize(buffer.size() * 2);
  }
#elif defined(__APPLE__)
  std::uint32_t size = 0;
  _NSGetExecutablePath(nullptr, &size);
  if (size == 0 || size > 32768)
    return {};
  std::string buffer(size, '\0');
  if (_NSGetExecutablePath(buffer.data(), &size) != 0)
    return {};
  std::error_code ec;
  const auto canonical = fs::weakly_canonical(fs::path(buffer.c_str()), ec);
  return (ec ? fs::path(buffer.c_str()) : canonical).parent_path();
#else
  std::error_code ec;
  const auto exe = fs::read_symlink("/proc/self/exe", ec);
  return ec ? fs::path{} : exe.parent_path();
#endif
}

// Compute each key once even for a malformed list with many duplicates.
// Comparing paths must never open a network share or require the file to exist.
struct RecentFiles {
  std::vector<std::string> names;
  std::vector<std::string> keys;

  void append(std::string_view name) {
    if (names.size() >= max_recent || name.empty() || !valid_ini_value(name))
      return;
#ifdef _WIN32
    std::string key;
    detail::append_folded(key, name);
    std::replace(key.begin(), key.end(), '/', '\\');
#else
    std::string key(name);
#endif
    if (std::ranges::find(keys, key) == keys.end()) {
      keys.push_back(std::move(key));
      names.emplace_back(name);
    }
  }
};

}  // namespace

std::string_view layout_name(PageLayoutMode mode) {
  switch (mode) {
    case PageLayoutMode::Single:
      return "single";
    case PageLayoutMode::Continuous:
      return "continuous";
    case PageLayoutMode::TwoPage:
      return "two_page";
    case PageLayoutMode::TwoPageCover:
      return "two_page_cover";
  }
  return "continuous";
}

std::optional<PageLayoutMode> parse_layout(std::string_view name) {
  for (auto mode : {PageLayoutMode::Single, PageLayoutMode::Continuous, PageLayoutMode::TwoPage,
                    PageLayoutMode::TwoPageCover})
    if (name == layout_name(mode))
      return mode;
  return {};
}

void Preferences::remember_file(const fs::path& path) {
  if (path.empty())
    return;
  std::error_code ec;
  auto absolute = fs::absolute(path, ec);
  if (ec)
    return;
  auto name = files::utf8(absolute.lexically_normal());
  if (!valid_ini_value(name))
    return;
  RecentFiles next;
  next.append(name);
  for (const auto& item : recent_files) next.append(item);
  recent_files = std::move(next.names);
}

fs::path preferences_path() {
  const auto dir = executable_directory();
  return dir.empty() ? fs::path{} : dir / "config.ini";
}

Preferences load_preferences(const fs::path& path) {
  Preferences prefs;
  if (path.empty())
    return prefs;
  auto data = files::read_file_bytes(files::utf8(path), max_bytes);
  if (!data || data.value().empty())
    return prefs;
  std::string_view content(reinterpret_cast<const char*>(data.value().data()), data.value().size());
  if (content.starts_with("\xEF\xBB\xBF"))
    content.remove_prefix(3);

  std::string_view section;
  RecentFiles recent;
  while (!content.empty()) {
    const auto nl = content.find('\n');
    auto line = nl == content.npos ? content : content.substr(0, nl);
    content = nl == content.npos ? std::string_view{} : content.substr(nl + 1);
    if (!line.empty() && line.back() == '\r')
      line.remove_suffix(1);
    line = trim(line);
    if (line.empty() || line.front() == ';' || line.front() == '#')
      continue;
    if (line.front() == '[' && line.back() == ']') {
      section = trim(line.substr(1, line.size() - 2));
      continue;
    }
    const auto eq = line.find('=');
    if (eq == line.npos)
      continue;
    const auto key = trim(line.substr(0, eq));
    const auto value = trim(line.substr(eq + 1));

    if (section == "ui") {
      if (key == "theme_dark") {
        if (auto b = parse_bool(value))
          prefs.theme_dark = *b;
      } else if (key == "locale") {
        prefs.locale = i18n::parse_locale(value).value_or(prefs.locale);
      } else if (key == "show_sidebar") {
        if (auto b = parse_bool(value))
          prefs.show_sidebar = *b;
      } else if (key == "show_inspector") {
        if (auto b = parse_bool(value))
          prefs.show_inspector = *b;
      }
    } else if (section == "view") {
      if (key == "page_layout_mode") {
        prefs.page_layout_mode = parse_layout(value).value_or(prefs.page_layout_mode);
      } else if (key == "zoom_mode") {
        for (auto mode : {ZoomMode::FitPage, ZoomMode::FitWidth, ZoomMode::Custom})
          if (zoom_name(mode) == value)
            prefs.zoom_mode = mode;
      } else if (key == "dpi_auto") {
        if (auto b = parse_bool(value))
          prefs.dpi_auto = *b;
      } else if (key == "dpi") {
        if (auto dpi = parse_int(value); dpi && *dpi >= 72 && *dpi <= 600)
          prefs.dpi = *dpi;
      }
    } else if (section == "ocr") {
      if (key == "executable") {
        if (value.size() <= 32768 && valid_ini_value(value) &&
            (value.empty() || files::native_path(value).is_absolute()))
          prefs.ocr_executable = std::string(value);
      } else if (key == "languages") {
        if (!value.empty() && value.size() <= 128 && valid_ini_value(value))
          prefs.ocr_languages = std::string(value);
      }
    } else if (section == "recent") {
      if (key.starts_with("file"))
        recent.append(value);
    }
  }
  prefs.recent_files = std::move(recent.names);
  return prefs;
}

bool save_preferences(const fs::path& path, const Preferences& prefs) {
  if (path.empty())
    return false;
  RecentFiles recent;
  for (const auto& name : prefs.recent_files) recent.append(name);

  std::string out;
  out.reserve(512);
  auto put = [&](std::string_view key, std::string_view value) {
    out += key;
    out += '=';
    if (valid_ini_value(value))
      out += value;
    out += '\n';
  };
  auto put_bool = [&](std::string_view key, bool value) { put(key, value ? "true" : "false"); };

  out += "[ui]\n";
  put_bool("theme_dark", prefs.theme_dark);
  put("locale", i18n::locale_code(prefs.locale));
  put_bool("show_sidebar", prefs.show_sidebar);
  put_bool("show_inspector", prefs.show_inspector);

  out += "\n[view]\n";
  put("page_layout_mode", layout_name(prefs.page_layout_mode));
  put("zoom_mode", zoom_name(prefs.zoom_mode));
  put_bool("dpi_auto", prefs.dpi_auto);
  put("dpi", std::to_string(prefs.dpi));

  out += "\n[ocr]\n";
  put("executable", prefs.ocr_executable);
  put("languages", prefs.ocr_languages);

  out += "\n[recent]\n";
  for (std::size_t i = 0; i < recent.names.size(); ++i)
    put("file" + std::to_string(i), recent.names[i]);

  if (out.size() > max_bytes)
    return false;
  std::error_code ec;
  if (path.has_parent_path())
    fs::create_directories(path.parent_path(), ec);
  return !ec && files::save(path, std::as_bytes(std::span(out)), true).has_value();
}

}  // namespace vellum::studio
