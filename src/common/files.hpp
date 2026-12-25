#pragma once

#include <chrono>
#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "vellum/core/result.hpp"

namespace vellum::files {

namespace fs = std::filesystem;

// Windows supplies UTF-16 arguments. Convert once so attachment text, passwords
// and file names do not depend on the active ANSI code page.
inline std::string utf8(const std::filesystem::path& text) {
  const auto bytes = text.u8string();
  return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

inline std::filesystem::path native_path(std::string_view text) {
  return std::filesystem::path(std::u8string(text.begin(), text.end()));
}

inline Result<std::vector<std::byte>> read_file_bytes(
    const std::string& path, std::size_t limit = std::numeric_limits<std::size_t>::max()) {
  std::ifstream ifs(native_path(path), std::ios::binary | std::ios::ate);
  if (!ifs) {
    return Error{ErrorCode::IoError, 0, "Failed to open file: " + path};
  }
  const auto end_pos = ifs.tellg();
  if (end_pos < 0) {
    return Error{ErrorCode::IoError, 0, "Failed to determine file size: " + path};
  }
  const auto length = static_cast<std::streamoff>(end_pos);
  if (std::cmp_greater(length, limit) || !std::in_range<std::streamsize>(length)) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "File exceeds size limit: " + path};
  }
  const auto size = static_cast<std::size_t>(length);
  std::vector<std::byte> buffer(size);
  ifs.seekg(0, std::ios::beg);
  if (size > 0 &&
      !ifs.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(size))) {
    return Error{ErrorCode::IoError, 0, "Failed to read file bytes: " + path};
  }
  return buffer;
}

inline Result<void> save(const fs::path& destination, std::span<const std::byte> bytes,
                         bool replace) {
  // Keep the temporary file on the same volume. Exclusive creation prevents a
  // name collision from overwriting an unrelated file or following a symlink.
  auto path = destination;
  if (replace) {
    path += ".vellum-" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".tmp";
  }
#ifdef _WIN32
  std::FILE* file = nullptr;
  _wfopen_s(&file, path.c_str(), replace ? L"wbx" : L"wb");
#else
  auto* file = std::fopen(path.c_str(), replace ? "wbx" : "wb");
#endif
  if (!file) {
    return Error{ErrorCode::IoError, 0, "Cannot open output " + utf8(path)};
  }
  std::error_code ec;
#ifndef _WIN32
  if (replace) {
    const auto permissions = fs::status(destination, ec).permissions();
    if (!ec && permissions != fs::perms::unknown) {
      fs::permissions(path, permissions, ec);
    } else if (ec == std::errc::no_such_file_or_directory) {
      ec.clear();
    }
  }
#endif
  const bool written =
      !ec && (bytes.empty() || std::fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size());
  const bool closed = std::fclose(file) == 0;
  if (written && closed) {
    if (!replace) {
      return {};
    }
    fs::rename(path, destination, ec);
    if (!ec) {
      return {};
    }
  }
  if (replace) {
    std::error_code ignored;
    fs::remove(path, ignored);
  }
  return Error{ErrorCode::IoError, 0,
               "Cannot write " + utf8(destination) + (ec ? ": " + ec.message() : "")};
}

}  // namespace vellum::files
