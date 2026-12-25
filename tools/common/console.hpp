#pragma once

#include <iostream>
#include <string>
#include <string_view>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace vellum {

// Only help and diagnostics go through this path. A Windows console may
// use a legacy code page. Redirected streams always receive UTF-8 bytes.
inline void print_message(std::ostream& out, std::string_view text) {
#ifdef _WIN32
  auto handle = GetStdHandle(&out == &std::cerr ? STD_ERROR_HANDLE : STD_OUTPUT_HANDLE);
  DWORD mode;
  if (GetConsoleMode(handle, &mode) && std::in_range<int>(text.size())) {
    const auto size = static_cast<int>(text.size());
    const int count = MultiByteToWideChar(CP_UTF8, 0, text.data(), size, nullptr, 0);
    std::wstring wide(static_cast<std::size_t>(count), L'\0');
    DWORD written;
    if (MultiByteToWideChar(CP_UTF8, 0, text.data(), size, wide.data(), count) &&
        WriteConsoleW(handle, wide.data(), static_cast<DWORD>(count), &written, nullptr)) {
      return;
    }
  }
#endif
  out << text;
}

}  // namespace vellum
