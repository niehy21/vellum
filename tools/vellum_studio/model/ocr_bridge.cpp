#include "ocr_bridge.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <span>
#include <string>
#include <system_error>

#include "vellum/content/extractor.hpp"
#include "vellum/doc/pages.hpp"
#include "vellum/render/rasterizer.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
extern char** environ;
#endif

namespace vellum::studio {
namespace {
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
constexpr auto timeout = std::chrono::minutes(2);
constexpr double dpi = 300;

bool valid_languages(std::string_view codes) {
  if (codes.size() > 256)
    return false;
  bool first = true;
  for (char c : codes) {
    if (c == '+') {
      if (first)
        return false;
      first = true;
    } else {
      if (!(c >= 'A' && c <= 'Z') && !(c >= 'a' && c <= 'z') &&
          (first || (c != '_' && c != '-' && !(c >= '0' && c <= '9'))))
        return false;
      first = false;
    }
  }
  return !first;
}

bool runnable(const fs::path& file) {
  std::error_code ec;
  if (!file.is_absolute() ||
      file.native().find(fs::path::value_type{}) != fs::path::string_type::npos ||
      !fs::is_regular_file(file, ec))
    return false;
#ifdef _WIN32
  return _wcsicmp(file.extension().c_str(), L".exe") == 0;
#else
  return access(file.c_str(), X_OK) == 0;
#endif
}

// PATH must not implicitly select a binary alongside an untrusted document.
fs::path find_tesseract() {
#ifdef _WIN32
  const auto* path = _wgetenv(L"PATH");
  constexpr auto separator = L';';
  constexpr auto name = L"tesseract.exe";
#else
  const auto* path = std::getenv("PATH");
  constexpr auto separator = ':';
  constexpr auto name = "tesseract";
#endif
  if (!path)
    return {};
  std::error_code ec;
  const auto cwd = fs::current_path(ec);
  if (ec)
    return {};
  std::basic_string_view<fs::path::value_type> entries(path);
  while (!entries.empty()) {
    auto entry = entries.substr(0, entries.find(separator));
    entries.remove_prefix(std::min(entries.size(), entry.size() + 1));
    if (entry.size() >= 2 && entry.front() == '"' && entry.back() == '"')
      entry = entry.substr(1, entry.size() - 2);
    fs::path dir(entry);
    if (!dir.is_absolute() || fs::equivalent(cwd, dir, ec) || ec)
      continue;
    auto candidate = dir / name;
    if (runnable(candidate))
      return candidate;
  }
  return {};
}

Error failed() {
  return {ErrorCode::IoError, 0,
          "OCR command failed. Check the executable and installed language data"};
}
Error expired() {
  return {ErrorCode::IoError, 0, "OCR command timed out"};
}
Error too_large() {
  return {ErrorCode::ContainerLimitExceeded, 0, "OCR output exceeds limit"};
}

#ifdef _WIN32
struct Handle {
  HANDLE value = nullptr;
  ~Handle() { close(); }
  void close() {
    if (value && value != INVALID_HANDLE_VALUE)
      CloseHandle(value);
    value = nullptr;
  }
};

struct Attributes {
  std::vector<std::byte> storage;
  LPPROC_THREAD_ATTRIBUTE_LIST list = nullptr;

  ~Attributes() {
    if (list)
      DeleteProcThreadAttributeList(list);
  }

  bool inherit(std::span<HANDLE> handles) {
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
    storage.resize(bytes);
    auto* data = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!InitializeProcThreadAttributeList(data, 1, 0, &bytes))
      return false;
    list = data;
    return UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles.data(),
                                     handles.size_bytes(), nullptr, nullptr) != FALSE;
  }
};

Result<std::string> invoke(const fs::path& executable, std::string_view languages,
                           std::span<const std::byte> image, std::size_t limit) {
  // A private delete-on-close input handle avoids deadlocking two full
  // pipes. Only the standard streams are inherited by the worker process.
  SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
  std::error_code ec;
  const auto dir = fs::temp_directory_path(ec);
  if (ec || !std::in_range<DWORD>(image.size()))
    return failed();
  const auto name = dir / (L"vellum-ocr-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                           std::to_wstring(Clock::now().time_since_epoch().count()) + L".tmp");
  Handle input{CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, &security, CREATE_NEW,
                           FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr)};
  DWORD written = 0;
  if (input.value == INVALID_HANDLE_VALUE ||
      !WriteFile(input.value, image.data(), static_cast<DWORD>(image.size()), &written, nullptr) ||
      written != image.size() || !SetFilePointerEx(input.value, {}, nullptr, FILE_BEGIN))
    return failed();
  Handle read_pipe, write_pipe;
  Handle diagnostic{CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                &security, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
  if (diagnostic.value == INVALID_HANDLE_VALUE ||
      !CreatePipe(&read_pipe.value, &write_pipe.value, &security, 0) ||
      !SetHandleInformation(read_pipe.value, HANDLE_FLAG_INHERIT, 0))
    return failed();
  Attributes attributes;
  HANDLE handles[] = {input.value, write_pipe.value, diagnostic.value};
  if (!attributes.inherit(handles))
    return failed();
  STARTUPINFOEXW startup{};
  startup.StartupInfo.cb = sizeof(startup);
  startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  startup.StartupInfo.hStdInput = input.value;
  startup.StartupInfo.hStdOutput = write_pipe.value;
  startup.StartupInfo.hStdError = diagnostic.value;
  startup.lpAttributeList = attributes.list;
  PROCESS_INFORMATION process{};
  std::wstring command = L"\"" + executable.native() + L"\" stdin stdout -l " +
                         std::wstring(languages.begin(), languages.end()) + L" --dpi 300 tsv";
  if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE,
                      CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr,
                      executable.parent_path().c_str(), &startup.StartupInfo, &process))
    return failed();
  Handle child{process.hProcess}, thread{process.hThread};
  input.close();
  write_pipe.close();
  const auto abort = [&](Error error) -> Result<std::string> {
    TerminateProcess(child.value, 1);
    WaitForSingleObject(child.value, 5000);
    return error;
  };
  std::string output;
  std::array<char, 32768> buffer;
  const auto end = Clock::now() + timeout;
  while (Clock::now() < end) {
    DWORD available = 0;
    if (!PeekNamedPipe(read_pipe.value, nullptr, 0, nullptr, &available, nullptr) &&
        GetLastError() != ERROR_BROKEN_PIPE)
      return abort(failed());
    if (available) {
      DWORD n = 0;
      if (!ReadFile(read_pipe.value, buffer.data(),
                    std::min<DWORD>(available, static_cast<DWORD>(buffer.size())), &n, nullptr) ||
          !n)
        return abort(failed());
      if (n > limit - output.size())
        return abort(too_large());
      output.append(buffer.data(), n);
      continue;
    }
    const auto status = WaitForSingleObject(child.value, 10);
    if (status == WAIT_TIMEOUT)
      continue;
    if (status != WAIT_OBJECT_0)
      return abort(failed());
    // The process could have flushed stdout between Peek and Wait.
    if (PeekNamedPipe(read_pipe.value, nullptr, 0, nullptr, &available, nullptr) && available)
      continue;
    DWORD code = 0;
    if (!GetExitCodeProcess(child.value, &code) || code)
      return failed();
    return output;
  }
  return abort(expired());
}

#else

struct Pipe {
  int ends[2]{-1, -1};
  ~Pipe() {
    for (const auto fd : ends)
      if (fd >= 0)
        close(fd);
  }
};

Result<std::string> invoke(const fs::path& executable, std::string_view languages,
                           std::span<const std::byte> image, std::size_t limit) {
  std::unique_ptr<std::FILE, decltype(&std::fclose)> input(std::tmpfile(), std::fclose);
  Pipe channel;
  auto& [reader, writer] = channel.ends;
  if (!input || std::fwrite(image.data(), 1, image.size(), input.get()) != image.size() ||
      std::fseek(input.get(), 0, SEEK_SET) != 0 || pipe(channel.ends) != 0 ||
      fcntl(reader, F_SETFL, O_NONBLOCK) < 0)
    return failed();
  std::string program = executable.string(), codes(languages);
  char source[] = "stdin", target[] = "stdout", lang[] = "-l", resolution[] = "--dpi",
       value[] = "300", format[] = "tsv";
  char* args[]{program.data(), source, target, lang,   codes.data(),
               resolution,     value,  format, nullptr};
  pid_t child{};
  posix_spawn_file_actions_t actions;
  if (posix_spawn_file_actions_init(&actions) != 0)
    return failed();
  const bool launched =
      posix_spawn_file_actions_adddup2(&actions, fileno(input.get()), STDIN_FILENO) == 0 &&
      posix_spawn_file_actions_addclose(&actions, reader) == 0 &&
      posix_spawn_file_actions_adddup2(&actions, writer, STDOUT_FILENO) == 0 &&
      posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0) == 0 &&
      posix_spawn(&child, program.c_str(), &actions, nullptr, args, environ) == 0;
  posix_spawn_file_actions_destroy(&actions);
  if (!launched)
    return failed();
  input.reset();
  close(writer);
  writer = -1;
  int status = 0;
  bool done = false;
  const auto abort = [&](Error error) -> Result<std::string> {
    if (!done) {
      kill(child, SIGKILL);
      while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
      }
    }
    return error;
  };
  std::string output;
  std::array<char, 32768> buffer;
  const auto end = Clock::now() + timeout;
  while (Clock::now() < end) {
    const auto n = read(reader, buffer.data(), buffer.size());
    if (n > 0) {
      const auto bytes = static_cast<std::size_t>(n);
      if (bytes > limit - output.size())
        return abort(too_large());
      output.append(buffer.data(), bytes);
      continue;
    }
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0 && errno != EAGAIN)
      return abort(failed());
    if (done) {
      if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        return failed();
      return output;
    }
    const auto result = waitpid(child, &status, WNOHANG);
    if (result == child) {
      done = true;
      continue;
    }
    if (result < 0 && errno != EINTR)
      return failed();
    pollfd event{reader, POLLIN, 0};
    if (poll(&event, n == 0 ? 0U : 1U, 10) < 0 && errno != EINTR)
      return abort(failed());
  }
  return abort(expired());
}
#endif

}  // namespace

Result<std::vector<content::OcrPageResult>> recognize_scans(const doc::Document& pdf,
                                                            const std::filesystem::path& executable,
                                                            std::string_view languages) {
  if (!valid_languages(languages))
    return Error{ErrorCode::SyntaxError, 0, "Expected language codes separated by '+'"};
  const auto command = executable.empty() ? find_tesseract() : executable;
  if (!runnable(command))
    return Error{ErrorCode::NotFound, 0, "Install Tesseract or choose its executable"};
  const auto count = doc::page_count(pdf);
  if (!count)
    return count.error();
  std::vector<content::OcrPageResult> results;
  auto remaining = pdf.limits().max_decompressed_bytes;
  render::ResourceCache cache(pdf);
  for (std::size_t i = 0; i < count.value(); ++i) {
    // Include existing invisible OCR text so re-running is idempotent.
    const auto text = content::TextExtractor{}.extract_page(
        pdf, i, {.include_invisible_text = true}, &cache.font_cache(pdf));
    if (!text)
      return text.error();
    if (std::ranges::any_of(text.value().glyphs,
                            [](const auto& g) { return !g.is_space && !g.utf8.empty(); }))
      continue;
    auto list = render::build_display_list(pdf, i, {}, &cache);
    if (!list)
      return list.error();
    auto& page = list.value();
    if (page.first_annotation < page.commands.size())
      page.commands.resize(page.first_annotation);
    if (std::ranges::none_of(page.commands, [](const auto& op) {
          return std::holds_alternative<render::DrawImage>(op);
        }))
      continue;
    auto image = render::rasterize(page, {.dpi = dpi}, pdf.limits());
    if (!image)
      return image.error();
    auto encoded = render::encode_png(image.value());
    if (!encoded)
      return encoded.error();
    auto tsv = invoke(command, languages, encoded.value(),
                      std::min(remaining, pdf.limits().max_string_bytes));
    if (!tsv)
      return tsv.error();
    remaining -= tsv.value().size();
    auto parsed = content::parse_tesseract_tsv(tsv.value(), i, 72. / dpi, pdf.limits());
    if (!parsed)
      return parsed.error();
    if (parsed.value().words.empty())
      continue;
    for (auto& word : parsed.value().words) {
      // Raster dimensions round outward. Accept just that subpixel overhang.
      auto& b = word.bbox;
      if (b.x0 >= page.width || b.y0 >= page.height || b.x1 > page.width + 72. / dpi ||
          b.y1 > page.height + 72. / dpi)
        return Error{ErrorCode::SyntaxError, i, "OCR word outside raster"};
      b.x1 = std::min(b.x1, page.width);
      b.y1 = std::min(b.y1, page.height);
    }
    if (results.size() >= pdf.limits().max_container_elements)
      return too_large();
    results.push_back(std::move(parsed.value()));
  }
  return results;
}

}  // namespace vellum::studio
