#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#include <array>
#include <cstdio>
#include <deque>
#include <exception>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

// CommandLineToArgvW requires the Windows types above.
#include <shellapi.h>
#endif

#include "../../../src/common/files.hpp"
#include "../../common/console.hpp"
#include "imgui.h"
#include "imgui_impl_glfw.h"
#include "imgui_impl_opengl3.h"
#include "logo.hpp"
#include "studio_ui.hpp"
#include "window_chrome.hpp"

// The OpenGL backend initializes and owns this loader.
#include "imgui_impl_opengl3_loader.h"

namespace vellum::studio {
namespace {

namespace fs = std::filesystem;

template <std::size_t Size>
auto window_icon() {
  std::array<unsigned char, 4 * Size * Size> pixels{};
  // Four samples per axis keep the sloping edges smooth at taskbar sizes.
  constexpr std::size_t samples = 4;
  for (std::size_t y = 0; y < Size; ++y) {
    for (std::size_t x = 0; x < Size; ++x) {
      const auto& leaf = x < Size / 2 ? logo_left : logo_right;
      unsigned coverage = 0;
      for (std::size_t v = 0; v < samples; ++v) {
        for (std::size_t u = 0; u < samples; ++u) {
          const auto sx = (static_cast<float>(samples * x + u) + 0.5f) / (samples * Size);
          const auto sy = (static_cast<float>(samples * y + v) + 0.5f) / (samples * Size);
          coverage += leaf.contains(sx, sy);
        }
      }
      const auto i = 4 * (y * Size + x);
      pixels[i] = x < Size / 2 ? 0x2c : 0x46;
      pixels[i + 1] = x < Size / 2 ? 0xd4 : 0x97;
      pixels[i + 2] = x < Size / 2 ? 0xb4 : 0xf4;
      pixels[i + 3] = static_cast<unsigned char>(coverage * 255 / (samples * samples));
    }
  }
  return pixels;
}

bool run_window(GLFWwindow* window, WindowChrome& chrome, const fs::path& path, const UiText& text,
                const Preferences& prefs) {
  StudioUi ui(window, &chrome, text.locale(), prefs);
  int frames = 0;
  // Native dialogs may dispatch GLFW events. Apply document changes between frames.
  struct Events {
    std::deque<fs::path> dropped;
    bool close = false;
  } events;
  glfwSetWindowUserPointer(window, &events);
  glfwSetDropCallback(window, [](GLFWwindow* target, int count, const char** paths) {
    auto& dropped = static_cast<Events*>(glfwGetWindowUserPointer(target))->dropped;
    for (int i = 0; i < count; ++i) dropped.push_back(files::native_path(paths[i]));
  });
  glfwSetWindowCloseCallback(window, [](GLFWwindow* target) {
    glfwSetWindowShouldClose(target, GLFW_FALSE);
    static_cast<Events*>(glfwGetWindowUserPointer(target))->close = true;
  });
  if (!path.empty()) {
    ui.open(path);
  }
  float scale = 0;
  while (!glfwWindowShouldClose(window)) {
    glfwPollEvents();
    if (std::exchange(events.close, false)) {
      ui.request_close();
      if (glfwWindowShouldClose(window)) {
        break;
      }
      if (glfwGetWindowAttrib(window, GLFW_ICONIFIED)) {
        glfwRestoreWindow(window);
      }
    }
    // Do not replace a save or password dialog's destination under the user.
    if (!events.dropped.empty() && frames > 0 &&
        !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel)) {
      ui.open(events.dropped.front());
      events.dropped.pop_front();
    }
    int width = 0, height = 0;
    glfwGetFramebufferSize(window, &width, &height);
    if (width <= 0 || height <= 0 || glfwGetWindowAttrib(window, GLFW_ICONIFIED)) {
      glfwWaitEventsTimeout(0.1);
      continue;
    }
    // On Retina and Wayland the framebuffer already provides the scale factor.
    const auto current_scale = ImGui_ImplGlfw_GetContentScaleForWindow(window);
    if (scale != current_scale) {
      scale = current_scale;
      ui.set_scale(scale);
    }
    ImGui_ImplOpenGL3_NewFrame();
    ImGui_ImplGlfw_NewFrame();
    ImGui::NewFrame();
    ui.draw();
    ImGui::Render();
    glViewport(0, 0, width, height);
    const auto& background = ImGui::GetStyle().Colors[ImGuiCol_WindowBg];
    glClearColor(background.x, background.y, background.z, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    glfwSwapBuffers(window);
    if (frames == 0) {
      ++frames;
      glfwShowWindow(window);
    }
  }
  glfwSetDropCallback(window, nullptr);
  glfwSetWindowCloseCallback(window, nullptr);
  glfwSetWindowUserPointer(window, nullptr);
  auto updated = ui.preferences();
  // A command-line language choice is temporary unless changed in Studio.
  if (updated.locale == text.locale())
    updated.locale = prefs.locale;
  if (!save_preferences(preferences_path(), updated))
    print_message(std::cerr, std::string(text.tr("studio.prefs_failed")) + '\n');
  return true;
}

int launch(const fs::path& path, const UiText& ui, const Preferences& prefs) {
  glfwSetErrorCallback([](int code, const char* description) {
    std::cerr << "GLFW error " << code << ": " << description << '\n';
  });
  if (!glfwInit()) {
    return 1;
  }
  glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
#ifdef __APPLE__
  // Cocoa exposes 3.2 and 4.1 core profiles. Use 4.1 for the required 3.3 features.
  glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
  glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 1);
  glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, GLFW_TRUE);
  constexpr auto glsl = "#version 410 core";
#else
  glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
  glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
  constexpr auto glsl = "#version 330 core";
#endif
  glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
  bool maximize_on_start = false;
#ifndef _WIN32
  glfwWindowHint(GLFW_DECORATED, GLFW_FALSE);
#endif
  if (auto* monitor = glfwGetPrimaryMonitor()) {
    int width = 0, height = 0;
    glfwGetMonitorWorkarea(monitor, nullptr, nullptr, &width, &height);
    maximize_on_start = width < 1440 || height < 940;
  }
  constexpr int width = 1440;
  auto* window = glfwCreateWindow(width, width * 5 / 8, "Vellum Studio", nullptr, nullptr);
  if (!window) {
    glfwTerminate();
    return 1;
  }
#ifndef __APPLE__
  auto small = window_icon<32>();
  auto large = window_icon<64>();
  const GLFWimage icons[]{{32, 32, small.data()}, {64, 64, large.data()}};
  glfwSetWindowIcon(window, 2, icons);
#endif
  WindowChrome chrome;
  chrome.install(window);
  if (maximize_on_start) {
    glfwMaximizeWindow(window);
  }
  glfwMakeContextCurrent(window);
  glfwSwapInterval(1);
  IMGUI_CHECKVERSION();
  ImGui::CreateContext();
  auto& io = ImGui::GetIO();
  io.IniFilename = nullptr;
  io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
  const bool platform = ImGui_ImplGlfw_InitForOpenGL(window, true);
  const bool renderer = platform && ImGui_ImplOpenGL3_Init(glsl);
  bool success = false;
  if (renderer) {
    success = run_window(window, chrome, path, ui,
                         prefs);  // Release UI textures before unloading GL.
    ImGui_ImplOpenGL3_Shutdown();
  } else {
    print_message(std::cerr, std::string(ui.tr("studio.backend")) + '\n');
  }
  if (platform) {
    ImGui_ImplGlfw_Shutdown();
  }
  ImGui::DestroyContext();
  glfwDestroyWindow(window);
  glfwTerminate();
  return success ? 0 : 1;
}

void ensure_console_output() {
#ifdef _WIN32
  const HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
  const HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
  const bool out_valid =
      out && out != INVALID_HANDLE_VALUE && GetFileType(out) != FILE_TYPE_UNKNOWN;
  const bool err_valid =
      err && err != INVALID_HANDLE_VALUE && GetFileType(err) != FILE_TYPE_UNKNOWN;
  if (!out_valid && !err_valid && AttachConsole(ATTACH_PARENT_PROCESS) != FALSE) {
#ifdef _MSC_VER
    FILE* stream = nullptr;
    (void)freopen_s(&stream, "CONOUT$", "w", stdout);
    (void)freopen_s(&stream, "CONOUT$", "w", stderr);
#else
    (void)std::freopen("CONOUT$", "w", stdout);
    (void)std::freopen("CONOUT$", "w", stderr);
#endif
  }
#endif
}

int run(int argc, fs::path::value_type** argv) {
  UiText ui(i18n::detect_system_locale());
  const auto usage_error = [&] {
    ensure_console_output();
    print_message(std::cerr, std::string(ui.tr("studio.usage")) + '\n');
    return 2;
  };
  fs::path arg;
  bool explicit_locale = false;
  for (int i = 1; i < argc; ++i) {
    const auto option = files::utf8(argv[i]);
    if (option == "--lang" || option.starts_with("--lang=")) {
      if (option == "--lang" && ++i == argc)
        return usage_error();
      const auto locale = i18n::parse_locale(
          option == "--lang" ? files::utf8(argv[i])
                             : option.substr(std::string_view("--lang=").size()));
      if (!locale)
        return usage_error();
      ui.set_locale(*locale);
      explicit_locale = true;
    } else if (arg.empty()) {
      arg = argv[i];
    } else {
      return usage_error();
    }
  }
  if (arg == "--help" || arg == "-h") {
    ensure_console_output();
    print_message(std::cout, std::string(ui.tr("studio.usage")) + '\n');
    return 0;
  }
  if (arg == "--version") {
    ensure_console_output();
    std::cout << "vellum-studio " << VELLUM_VERSION << '\n';
    return 0;
  }
  if (arg.native().starts_with('-'))
    return usage_error();
  Preferences prefs = load_preferences(preferences_path());
  if (!explicit_locale)
    ui.set_locale(prefs.locale);
  return launch(arg, ui, prefs);
}

}  // namespace
}  // namespace vellum::studio

#ifdef _WIN32
int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
  int argc = 0;
  wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  int code = 1;
  try {
    code = vellum::studio::run(argc, argv);
  } catch (const std::exception& error) {
    vellum::studio::ensure_console_output();
    std::cerr << "vellum-studio: " << error.what() << '\n';
    code = 1;
  }
  if (argv) {
    LocalFree(argv);
  }
  return code;
}
#else
int main(int argc, char** argv) {
  try {
    return vellum::studio::run(argc, argv);
  } catch (const std::exception& error) {
    std::cerr << "vellum-studio: " << error.what() << '\n';
    return 1;
  }
}
#endif
