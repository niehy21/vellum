#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace vellum::codec::detail {

inline constexpr std::array<std::uint8_t, 8> png_signature{137, 80, 78, 71, 13, 10, 26, 10};

// Reflected IEEE 802.3 polynomial, with all-ones initial and final XOR.
inline std::uint32_t png_crc(std::span<const std::byte> chunk) {
  static constexpr auto table = [] {
    std::array<std::uint32_t, 256> entries{};
    for (std::uint32_t i = 0; i < entries.size(); ++i) {
      auto value = i;
      for (unsigned bit = 0; bit < 8; ++bit) {
        value = (value >> 1) ^ ((value & 1U) ? 0xedb88320U : 0U);
      }
      entries[i] = value;
    }
    return entries;
  }();
  std::uint32_t crc = 0xffffffffU;
  for (auto byte : chunk) {
    crc = table[(crc ^ std::to_integer<unsigned>(byte)) & 255U] ^ (crc >> 8);
  }
  return ~crc;
}

}  // namespace vellum::codec::detail
