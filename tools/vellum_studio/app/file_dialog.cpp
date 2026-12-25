#include "file_dialog.hpp"

#include <array>
#include <cstdio>
#include <cwchar>
#include <string>
#include <utility>

#include "editor.hpp"

#ifdef _WIN32
#include <windows.h>

// Common dialogs require the Windows types above.
#include <commdlg.h>
#include <shellapi.h>
#else
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <thread>

extern char** environ;
#endif

namespace vellum::studio {
namespace fs = std::filesystem;

bool open_url(std::string_view uri) {
  if (!supported_url(uri))
    return false;
#ifdef _WIN32
  const auto wide = fs::path(std::u8string(uri.begin(), uri.end())).wstring();
  const auto result =
      ShellExecuteW(GetActiveWindow(), L"open", wide.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
  return reinterpret_cast<INT_PTR>(result) > 32;
#else
  // Pass a single literal argument. Neither the URL nor its query string
  // should ever be parsed as shell syntax.
#ifdef __APPLE__
  char program[] = "open";
#else
  char program[] = "xdg-open";
#endif
  std::string arg(uri);
  char* args[]{program, arg.data(), nullptr};
  pid_t child{};
  if (posix_spawnp(&child, program, nullptr, nullptr, args, environ) != 0)
    return false;
  std::thread([child] {
    while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {
    }
  }).detach();
  return true;
#endif
}

#ifndef _WIN32
namespace {

std::optional<fs::path> choose_path(const std::string& command) {
  std::FILE* pipe = popen(command.c_str(), "r");
  if (!pipe) {
    return std::nullopt;
  }
  std::string path;
  std::array<char, 4096> buffer{};
  while (std::fgets(buffer.data(), static_cast<int>(buffer.size()), pipe)) {
    path += buffer.data();
  }
  const bool failed = std::ferror(pipe) != 0;
  const int status = pclose(pipe);
  if (failed || status == -1 || !WIFEXITED(status)) {
    return std::nullopt;
  }
#ifndef __APPLE__
  if (WEXITSTATUS(status) == 1) {
    return fs::path{};  // Both Linux pickers return 1 on Cancel.
  }
#endif
  if (WEXITSTATUS(status) != 0) {
    return std::nullopt;
  }
  if (path.ends_with('\n')) {
    path.pop_back();
  }
  return fs::path(path);
}

}  // namespace
#endif

FileChoice file_dialog(const i18n::Translator& ui, bool save, std::string_view extension,
                       std::string_view title_key, std::vector<fs::path>* multiple) {
  if (extension.starts_with('.')) {
    extension.remove_prefix(1);
  }
#ifdef _WIN32
  // filesystem::path performs the UTF-8 to UTF-16 conversion and keeps the result native.
  const auto suffix = fs::path(std::u8string(extension.begin(), extension.end())).wstring();
  std::wstring filter;
  if (extension == "pfx") {
    filter = std::wstring(L"PKCS#12") + L'\0' + L"*.pfx;*.p12" + L'\0';
  } else if (extension == "certificate") {
    filter = std::wstring(L"X.509") + L'\0' + L"*.pem;*.cer;*.der;*.crt" + L'\0';
  } else if (extension == "key") {
    filter = std::wstring(L"PKCS#8 / SEC1 / PKCS#1") + L'\0' + L"*.pem;*.key;*.der" + L'\0';
  } else if (extension == "image") {
    filter = std::wstring(L"PNG / JPEG") + L'\0' + L"*.png;*.jpg;*.jpeg" + L'\0';
  } else if (!suffix.empty()) {
    filter = L"*." + suffix + L'\0' + L"*." + suffix + L'\0';
  }
  const auto all_files = ui.tr("dialog.all_files");
  filter += fs::path(std::u8string(all_files.begin(), all_files.end())).wstring();
  const auto title_text = ui.tr(!title_key.empty()     ? title_key
                                : extension == "image" ? "editor.replace"
                                : save                 ? "action.save_as"
                                                       : "action.open");
  const auto title = fs::path(std::u8string(title_text.begin(), title_text.end())).wstring();
  filter += L'\0';
  filter += L"*.*";
  filter += L'\0';  // c_str() provides the second terminator.
  std::array<wchar_t, 32768> path{};
  OPENFILENAMEW dialog{};
  dialog.lStructSize = sizeof(dialog);
  dialog.hwndOwner = GetActiveWindow();
  dialog.lpstrTitle = title.c_str();
  dialog.lpstrFilter = filter.c_str();
  const bool grouped = extension == "image" || extension == "certificate" || extension == "key";
  dialog.lpstrDefExt = grouped || suffix.empty() ? nullptr : suffix.c_str();
  dialog.lpstrFile = path.data();
  dialog.nMaxFile = static_cast<DWORD>(path.size());
  // Studio confirms replacements in the active language after the picker closes.
  dialog.Flags = OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST | OFN_EXPLORER;
  if (!save)
    dialog.Flags |= OFN_FILEMUSTEXIST;
  if (!save && multiple)
    dialog.Flags |= OFN_ALLOWMULTISELECT;
  if (save ? GetSaveFileNameW(&dialog) : GetOpenFileNameW(&dialog)) {
    if (multiple && !save && dialog.nFileOffset && path[dialog.nFileOffset - 1] == L'\0') {
      const fs::path directory(path.data());
      for (auto* name = path.data() + dialog.nFileOffset; *name; name += std::wcslen(name) + 1)
        multiple->push_back(directory / name);
      return {fs::path{}};
    }
    return {fs::path(path.data())};
  }
  if (CommDlgExtendedError() != 0) {
    return {};
  }
  return {fs::path{}};
#else
  (void)title_key;
  (void)multiple;
  // Only a short alphanumeric extension may enter a command. Paths and document data never do.
  if (extension.size() > 16 ||
      extension.find_first_not_of(
          "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") !=
          std::string_view::npos) {
    return {};
  }
  const auto name = extension.empty() ? "document" : "document." + std::string(extension);
#ifdef __APPLE__
  (void)ui;
  const std::string action =
      save ? "choose file name default name \"" + name + "\"" : "choose file";
  return {choose_path("osascript -e 'try' -e 'return POSIX path of (" + action +
                      ")' -e 'on error number -128' -e 'return \"\"' -e 'end try'"),
          true};
#else
  // Limit gettext's language preference to the picker process. No user data
  // or mutable process-wide locale settings are involved.
  const std::string language = ui.locale() == i18n::Locale::ZhCn   ? "LANGUAGE=zh_CN "
                               : ui.locale() == i18n::Locale::JaJp ? "LANGUAGE=ja "
                                                                   : "LANGUAGE=en ";
  const std::string zenity =
      save ? "zenity --file-selection --save --filename=" + name : "zenity --file-selection";
  if (auto path = choose_path(language + zenity)) {
    return {std::move(path)};
  }
  return {choose_path(language +
                      (save ? "kdialog --getsavefilename " + name : "kdialog --getopenfilename")),
          true};
#endif
#endif
}

}  // namespace vellum::studio
