#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
// msi.h and shellapi.h depend on the Windows base types above.
#include <msi.h>
#include <shellapi.h>

#include <array>
#include <string>
#include <string_view>

namespace {

// Must match UpgradeCode in packaging/windows/vellum.wxs.
constexpr wchar_t kUpgradeCode[] = L"{7A4D8F2E-9C3B-4E61-B2A5-8F1E3D7C4A90}";

std::wstring system_msiexec_path() {
  std::wstring dir(MAX_PATH, L'\0');
  const UINT len = GetSystemDirectoryW(dir.data(), static_cast<UINT>(dir.size()));
  if (len == 0 || len >= dir.size())
    return L"msiexec.exe";
  dir.resize(len);
  if (!dir.empty() && dir.back() != L'\\')
    dir.push_back(L'\\');
  dir += L"msiexec.exe";
  return dir;
}

bool is_zh_ui() {
  const LANGID lang = GetUserDefaultUILanguage();
  return PRIMARYLANGID(lang) == LANG_CHINESE;
}

bool is_ja_ui() {
  const LANGID lang = GetUserDefaultUILanguage();
  return PRIMARYLANGID(lang) == LANG_JAPANESE;
}

void show_not_installed() {
  if (is_zh_ui()) {
    MessageBoxW(nullptr, L"未检测到通过 Windows 安装程序安装的 Vellum Studio。",
                L"卸载 Vellum Studio", MB_OK | MB_ICONINFORMATION);
  } else if (is_ja_ui()) {
    MessageBoxW(nullptr, L"Windows インストーラーでインストールされた Vellum Studio が見つかりません。",
                L"Vellum Studio のアンインストール", MB_OK | MB_ICONINFORMATION);
  } else {
    MessageBoxW(nullptr, L"Vellum Studio is not currently installed via Windows Installer.",
                L"Uninstall Vellum Studio", MB_OK | MB_ICONINFORMATION);
  }
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
  std::wstring ui_flag;
  int argc = 0;
  if (wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc)) {
    for (int i = 1; i < argc; ++i) {
      const std::wstring_view arg(argv[i]);
      if (arg == L"/S" || arg == L"/s" || arg == L"/qn" || arg == L"--quiet" || arg == L"-q") {
        ui_flag = L" /qn";
      } else if (arg == L"/qb" || arg == L"--passive") {
        ui_flag = L" /qb";
      }
    }
    LocalFree(argv);
  }

  std::array<wchar_t, 39> product_code{};
  if (MsiEnumRelatedProductsW(kUpgradeCode, 0, 0, product_code.data()) != ERROR_SUCCESS) {
    if (ui_flag != L" /qn")
      show_not_installed();
    return 1;
  }

  const std::wstring msiexec = system_msiexec_path();
  std::wstring cmdline = L"\"" + msiexec + L"\" /x " + product_code.data() + ui_flag;

  std::wstring sys_dir = msiexec;
  if (const auto sep = sys_dir.find_last_of(L'\\'); sep != std::wstring::npos)
    sys_dir.resize(sep);

  // Launch msiexec detached from System32 and exit immediately so uninstall.exe
  // holds neither a file handle nor a working-directory lock on the install folder.
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  if (!CreateProcessW(msiexec.c_str(), cmdline.data(), nullptr, nullptr, FALSE,
                      DETACHED_PROCESS, nullptr,
                      sys_dir.empty() ? nullptr : sys_dir.c_str(), &si, &pi)) {
    return 1;
  }
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return 0;
}
