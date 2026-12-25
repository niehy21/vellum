#pragma once

/**
 * @file vellum/core/byte_reader.hpp
 * @ingroup vellum_core
 * @brief Zero-copy bounded binary slice reader with endian-safe decoding helpers.
 */

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace vellum {

/// Non-owning, bounds-checked, zero-copy binary cursor over a byte buffer.
class ByteReader {
 public:
  explicit constexpr ByteReader(std::span<const std::byte> data, std::size_t pos = 0) noexcept
      : data_(data), pos_(pos <= data.size() ? pos : data.size()) {}

  [[nodiscard]] static ByteReader from_string_view(std::string_view sv) noexcept {
    return ByteReader(std::as_bytes(std::span<const char>(sv.data(), sv.size())));
  }

  [[nodiscard]] constexpr std::span<const std::byte> data() const noexcept { return data_; }
  [[nodiscard]] constexpr std::size_t size() const noexcept { return data_.size(); }
  [[nodiscard]] constexpr std::size_t position() const noexcept { return pos_; }
  [[nodiscard]] constexpr std::size_t remaining() const noexcept { return data_.size() - pos_; }
  [[nodiscard]] constexpr bool at_eof() const noexcept { return pos_ >= data_.size(); }

  constexpr bool seek(std::size_t pos) noexcept {
    if (pos > data_.size()) {
      return false;
    }
    pos_ = pos;
    return true;
  }

  constexpr bool skip(std::size_t count) noexcept {
    if (count > remaining()) {
      return false;
    }
    pos_ += count;
    return true;
  }

  [[nodiscard]] constexpr std::optional<std::uint8_t> peek() const noexcept {
    if (pos_ >= data_.size()) {
      return std::nullopt;
    }
    return std::to_integer<std::uint8_t>(data_[pos_]);
  }

  [[nodiscard]] constexpr std::optional<std::uint8_t> peek_at(std::size_t delta) const noexcept {
    if (delta >= remaining()) {
      return std::nullopt;
    }
    return std::to_integer<std::uint8_t>(data_[pos_ + delta]);
  }

  [[nodiscard]] constexpr std::optional<std::uint8_t> read_byte() noexcept {
    if (pos_ >= data_.size()) {
      return std::nullopt;
    }
    return std::to_integer<std::uint8_t>(data_[pos_++]);
  }

  [[nodiscard]] constexpr std::optional<std::span<const std::byte>> read_slice(
      std::size_t count) noexcept {
    if (count > remaining()) {
      return std::nullopt;
    }
    const auto view = data_.subspan(pos_, count);
    pos_ += count;
    return view;
  }

  [[nodiscard]] constexpr std::optional<std::span<const std::byte>> slice(
      std::size_t offset, std::size_t count) const noexcept {
    if (offset > data_.size() || count > data_.size() - offset) {
      return std::nullopt;
    }
    return data_.subspan(offset, count);
  }

  [[nodiscard]] bool starts_with(std::string_view prefix) const noexcept {
    if (prefix.size() > remaining()) {
      return false;
    }
    for (std::size_t i = 0; i < prefix.size(); ++i) {
      if (std::to_integer<std::uint8_t>(data_[pos_ + i]) !=
          static_cast<std::uint8_t>(prefix[i])) {
        return false;
      }
    }
    return true;
  }

  /// Searches backwards for the last occurrence of `needle`.
  /// When `max_tail_bytes > 0`, restricts the search to the final `max_tail_bytes` of the buffer.
  [[nodiscard]] std::optional<std::size_t> find_last(std::string_view needle,
                                                     std::size_t max_tail_bytes = 0) const noexcept {
    if (needle.empty() || needle.size() > data_.size()) {
      return std::nullopt;
    }
    const std::size_t window_start =
        (max_tail_bytes == 0 || max_tail_bytes >= data_.size()) ? 0 : data_.size() - max_tail_bytes;
    if (data_.size() - window_start < needle.size()) {
      return std::nullopt;
    }

    const std::size_t max_start = data_.size() - needle.size();
    for (std::size_t i = max_start;; --i) {
      bool match = true;
      for (std::size_t j = 0; j < needle.size(); ++j) {
        if (std::to_integer<std::uint8_t>(data_[i + j]) !=
            static_cast<std::uint8_t>(needle[j])) {
          match = false;
          break;
        }
      }
      if (match) {
        return i;
      }
      if (i == window_start) {
        break;
      }
    }
    return std::nullopt;
  }

 private:
  std::span<const std::byte> data_;
  std::size_t pos_ = 0;
};

}  // namespace vellum
