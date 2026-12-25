#include "window_chrome.hpp"

#include <algorithm>
#include <cmath>

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#ifdef _WIN32
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3native.h>
#include <dwmapi.h>
#include <windows.h>
#include <windowsx.h>
#endif

namespace vellum::studio {

#ifdef _WIN32
namespace {

constexpr wchar_t kChromeProp[] = L"VellumStudioWindowChrome";
constexpr DWORD kDwmUseImmersiveDarkMode = 20;
constexpr DWORD kDwmWindowCornerPreference = 33;
constexpr DWORD kDwmCornerRound = 2;

LRESULT CALLBACK dispatch_wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
  auto* self = reinterpret_cast<WindowChrome*>(GetPropW(hwnd, kChromeProp));
  auto orig = self ? reinterpret_cast<WNDPROC>(self->orig_proc()) : nullptr;
  if (!self || !orig) {
    return DefWindowProcW(hwnd, msg, wparam, lparam);
  }
  const auto& m = self->metrics();
  switch (msg) {
    case WM_NCCALCSIZE: {
      if (wparam == TRUE) {
        auto* params = reinterpret_cast<NCCALCSIZE_PARAMS*>(lparam);
        if (IsZoomed(hwnd) != FALSE) {
          if (HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST)) {
            MONITORINFO info{};
            info.cbSize = sizeof(info);
            if (GetMonitorInfoW(monitor, &info) != FALSE) {
              params->rgrc[0] = info.rcWork;
            }
          }
        }
        return 0;
      }
      break;
    }
    case WM_NCACTIVATE: {
      if (IsIconic(hwnd) == FALSE) {
        // Suppress classic non-client bar redraw while preserving activation state.
        return DefWindowProcW(hwnd, msg, wparam, -1);
      }
      break;
    }
    case WM_GETMINMAXINFO: {
      const LRESULT res = CallWindowProcW(orig, hwnd, msg, wparam, lparam);
      auto* mmi = reinterpret_cast<MINMAXINFO*>(lparam);
      const float scale = std::max(0.75f, m.scale);
      mmi->ptMinTrackSize.x = std::max(640L, static_cast<LONG>(std::lround(640.0f * scale)));
      mmi->ptMinTrackSize.y = std::max(420L, static_cast<LONG>(std::lround(420.0f * scale)));
      return res;
    }
    case WM_NCHITTEST: {
      const POINT screen{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      RECT win{};
      GetWindowRect(hwnd, &win);
      if (IsZoomed(hwnd) == FALSE) {
        const LONG border = std::max(5L, static_cast<LONG>(std::lround(6.0f * m.scale)));
        const bool left = screen.x < win.left + border;
        const bool right = screen.x >= win.right - border;
        const bool top = screen.y < win.top + border;
        const bool bottom = screen.y >= win.bottom - border;
        if (top && left) return HTTOPLEFT;
        if (top && right) return HTTOPRIGHT;
        if (bottom && left) return HTBOTTOMLEFT;
        if (bottom && right) return HTBOTTOMRIGHT;
        if (left) return HTLEFT;
        if (right) return HTRIGHT;
        if (top) return HTTOP;
        if (bottom) return HTBOTTOM;
      }
      POINT client = screen;
      ScreenToClient(hwnd, &client);
      if (!m.popup_open && client.y >= 0 && static_cast<float>(client.y) < m.height) {
        const float x = static_cast<float>(client.x);
        if (x < m.brand_right || (x >= m.drag_left && x < m.drag_right)) {
          return HTCAPTION;
        }
      }
      return HTCLIENT;
    }
    default:
      break;
  }
  return CallWindowProcW(orig, hwnd, msg, wparam, lparam);
}

}  // namespace
#endif

WindowChrome::~WindowChrome() {
#ifdef _WIN32
  if (installed_ && hwnd_ && orig_proc_) {
    auto hwnd = static_cast<HWND>(hwnd_);
    SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(orig_proc_));
    RemovePropW(hwnd, kChromeProp);
  }
#endif
}

void WindowChrome::install(GLFWwindow* window) {
  window_ = window;
  if (!window) {
    return;
  }
#ifdef _WIN32
  HWND hwnd = glfwGetWin32Window(window);
  if (!hwnd) {
    return;
  }
  hwnd_ = hwnd;
  // Keep 1px DWM sheet extension for native Windows 10/11 shadow and rounded corners.
  const MARGINS margins{0, 0, 1, 0};
  (void)DwmExtendFrameIntoClientArea(hwnd, &margins);
  const DWORD corner = kDwmCornerRound;
  (void)DwmSetWindowAttribute(hwnd, kDwmWindowCornerPreference, &corner, sizeof(corner));
  SetPropW(hwnd, kChromeProp, this);
  orig_proc_ = reinterpret_cast<void*>(
      SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&dispatch_wnd_proc)));
  installed_ = orig_proc_ != nullptr;
  SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
               SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
#else
  installed_ = true;
#endif
}

void WindowChrome::set_dark(bool dark) {
#ifdef _WIN32
  if (hwnd_) {
    const BOOL value = dark ? TRUE : FALSE;
    (void)DwmSetWindowAttribute(static_cast<HWND>(hwnd_), kDwmUseImmersiveDarkMode, &value,
                                sizeof(value));
  }
#else
  (void)dark;
#endif
}

void WindowChrome::update(const TitleBarMetrics& metrics) {
  metrics_ = metrics;
}

void WindowChrome::poll_fallback_drag() {
#ifndef _WIN32
  if (!installed_ || !window_) {
    return;
  }
  const bool pressed = glfwGetMouseButton(window_, GLFW_MOUSE_BUTTON_LEFT) == GLFW_PRESS;
  if (!pressed) {
    dragging_ = false;
    return;
  }
  double cx = 0, cy = 0;
  glfwGetCursorPos(window_, &cx, &cy);
  if (!dragging_) {
    if (!metrics_.popup_open && cy >= 0 && cy < static_cast<double>(metrics_.height) &&
        (cx < static_cast<double>(metrics_.brand_right) ||
         (cx >= static_cast<double>(metrics_.drag_left) &&
          cx < static_cast<double>(metrics_.drag_right)))) {
      dragging_ = true;
      drag_origin_x_ = cx;
      drag_origin_y_ = cy;
    }
  } else {
    int wx = 0, wy = 0;
    glfwGetWindowPos(window_, &wx, &wy);
    glfwSetWindowPos(window_, wx + static_cast<int>(std::lround(cx - drag_origin_x_)),
                     wy + static_cast<int>(std::lround(cy - drag_origin_y_)));
  }
#endif
}

}  // namespace vellum::studio
