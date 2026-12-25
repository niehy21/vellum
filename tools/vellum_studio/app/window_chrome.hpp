#pragma once

struct GLFWwindow;

namespace vellum::studio {

struct TitleBarMetrics {
  float height = 0;
  float brand_right = 0;
  float drag_left = 0;
  float drag_right = 0;
  float scale = 1.0f;
  bool popup_open = false;
};

// Removes the default OS title bar and outer frame while keeping native window
// dragging, edge resizing, Aero Snap, and DWM shadow/rounding on Windows.
class WindowChrome {
public:
  WindowChrome() = default;
  ~WindowChrome();
  WindowChrome(const WindowChrome&) = delete;
  WindowChrome& operator=(const WindowChrome&) = delete;

  void install(GLFWwindow* window);
  void set_dark(bool dark);
  void update(const TitleBarMetrics& metrics);
  void poll_fallback_drag();

  const TitleBarMetrics& metrics() const noexcept { return metrics_; }
#ifdef _WIN32
  void* orig_proc() const noexcept { return orig_proc_; }
#endif

private:
  GLFWwindow* window_ = nullptr;
  TitleBarMetrics metrics_{};
  bool installed_ = false;
#ifdef _WIN32
  void* hwnd_ = nullptr;
  void* orig_proc_ = nullptr;
#else
  bool dragging_ = false;
  double drag_origin_x_ = 0;
  double drag_origin_y_ = 0;
#endif
};

}  // namespace vellum::studio
