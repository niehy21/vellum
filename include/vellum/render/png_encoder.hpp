#pragma once

/**
 * @file vellum/render/png_encoder.hpp
 * @ingroup vellum_render
 * @brief Straight RGBA8 Pixmap container and pure C++20 PNG encoder.
 */

#include <cstddef>
#include <cstdint>
#include <vector>

#include "vellum/core/result.hpp"

namespace vellum::render {

/// Straight (unpremultiplied) RGBA8, four bytes per pixel, top row first.
struct Pixmap {
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::vector<std::uint8_t> rgba;
};

/// Encode a non-interlaced RGBA PNG using Vellum's adaptive PNG predictor and Flate codec.
[[nodiscard]] Result<std::vector<std::byte>> encode_png(const Pixmap& pixmap);

}  // namespace vellum::render
