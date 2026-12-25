#pragma once

/**
 * @file vellum/content/graphics_state.hpp
 * @ingroup vellum_content
 * @brief ISO 32000 PDF graphics state, text state, color values, and marked-content stack.
 */

#include <optional>
#include <string>
#include <vector>

#include "vellum/content/geometry.hpp"
#include "vellum/core/result.hpp"
#include "vellum/cos/object.hpp"

namespace vellum::doc {
class Document;
}

namespace vellum::content {

enum class ColorSpaceKind { DeviceGray, DeviceRGB, DeviceCMYK, Named, Other };

struct ColorValue {
  ColorSpaceKind space = ColorSpaceKind::DeviceGray;
  std::string space_name = "DeviceGray";
  std::vector<double> components{0.0};
  std::optional<std::string> pattern_name;
};

struct TextState {
  double char_space = 0.0;
  double word_space = 0.0;
  double horizontal_scale = 100.0;
  double leading = 0.0;
  std::string font_name;
  double font_size = 0.0;
  int render_mode = 0;
  double rise = 0.0;
  // The selected font survives q/Q and entering a Form with its own resources.
  cos::CosObject font;  // Direct dictionary or indirect reference, if known.
};

/// Parameters saved by q and restored by Q. The text matrices belong to the text object.
struct GraphicsState {
  Matrix3x2 ctm{};
  ColorValue fill_color{};
  ColorValue stroke_color{};
  double line_width = 1.0;
  int line_cap = 0;
  int line_join = 0;
  double miter_limit = 10.0;
  std::vector<double> dash_array;
  double dash_phase = 0.0;
  double fill_alpha = 1.0;
  double stroke_alpha = 1.0;
  std::string blend_mode = "Normal";
  TextState text_state{};
  std::string rendering_intent = "RelativeColorimetric";
  double flatness = 1.0;
  cos::CosObject soft_mask;   // Resolved /SMask dictionary, or null for /None.
  Matrix3x2 soft_mask_ctm{};  // Captured at gs. Later cm operators move only the artwork.
};

struct MarkedContentFrame {
  std::string tag;
  cos::CosDict properties;
  std::optional<std::string> actual_text;  // UTF-8
  bool visible = true;                    // Includes all enclosing /OC frames.
};

/// Shared validation for the d operator and /ExtGState /D.
[[nodiscard]] Result<void> set_line_dash(GraphicsState& state, const cos::CosArray& pattern,
                                         double phase, const doc::Document* document = nullptr);

/// Apply recognized parameters atomically. Provide a document for indirect values.
[[nodiscard]] Result<void> apply_ext_gstate(GraphicsState& state, const cos::CosDict& dict,
                                            const doc::Document* document = nullptr);

}  // namespace vellum::content
