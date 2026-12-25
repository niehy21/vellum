#pragma once

#include <cstddef>
#include <cstdint>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "vellum/core/result.hpp"

namespace vellum::convert::detail {

/// Single-disk, deterministic ZIP32 writer. The byte budget applies to both
/// the aggregate uncompressed payload and the archive including its directory.
class ZipWriter {
public:
  enum class Method : std::uint16_t { Store = 0, Deflate = 8 };

  explicit ZipWriter(std::size_t budget = SecurityLimits{}.max_decompressed_bytes);
  [[nodiscard]] Result<void> add(std::string_view name, std::span<const std::byte> contents,
                                 Method method = Method::Deflate);
  [[nodiscard]] Result<void> add(std::string_view name, std::string_view contents,
                                 Method method = Method::Deflate) {
    return add(name, std::as_bytes(std::span(contents)), method);
  }
  [[nodiscard]] Result<std::vector<std::byte>> finish() &&;

private:
  std::size_t budget_;
  std::size_t unpacked_ = 0;
  std::set<std::string, std::less<>> names_;
  std::vector<std::byte> data_;
  std::vector<std::byte> directory_;
};

}  // namespace vellum::convert::detail
