#pragma once

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "studio_controller.hpp"
#include "ui_text.hpp"

namespace vellum::studio {

struct PrintArea {
  int width, height, dpi_x, dpi_y;
};

struct PrintRect {
  int x, y, width, height;
  bool operator==(const PrintRect&) const = default;
};

// Device units, relative to the printable area. Actual size can be clipped.
std::optional<PrintRect> print_rect(content::Rect page, PrintArea area, bool fit);

struct PrintOptions {
  enum class Range { All, Current, Custom };
  Range range = Range::All;
  std::string custom;
  bool fit = true;
  int dpi = 300;

  Result<std::vector<std::size_t>> pages(std::size_t count, std::size_t current) const;
  void draw(StudioController& model, const UiText& ui, Status& status);
  Status error;
};

// The sink borrows one opaque, top-down BGRA band at a time.
using PrintSink = std::function<bool(PrintRect, const render::Pixmap&)>;
Result<void> print_bands(StudioController& model, std::size_t index, int dpi, PrintRect target,
                         const PrintSink& sink);

}  // namespace vellum::studio
