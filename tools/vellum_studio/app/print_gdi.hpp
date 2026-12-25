#pragma once

#include "print.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace vellum::studio {

// Shared by printer DCs and the in-memory GDI integration test.
struct GdiBandWriter {
  HDC dc;
  int printable_height;

  bool operator()(PrintRect band, const render::Pixmap& pixels) const {
    // Fully clipped bands in Actual size mode have no output scan lines.
    if (band.y >= printable_height || band.y + band.height <= 0)
      return true;
    BITMAPINFO bitmap{};
    auto& header = bitmap.bmiHeader;
    header.biSize = sizeof(header);
    header.biWidth = static_cast<LONG>(pixels.width);
    header.biHeight = -static_cast<LONG>(pixels.height);
    header.biPlanes = 1;
    header.biBitCount = 32;
    header.biCompression = BI_RGB;
    return StretchDIBits(dc, band.x, band.y, band.width, band.height, 0, 0, header.biWidth,
                         -header.biHeight, pixels.rgba.data(), &bitmap, DIB_RGB_COLORS,
                         SRCCOPY) > 0;
  }
};

}  // namespace vellum::studio
