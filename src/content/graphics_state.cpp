#include "vellum/content/graphics_state.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <string_view>
#include <utility>

#include "vellum/doc/document.hpp"

namespace vellum::content {
namespace {

using cos::CosArray;
using cos::CosDict;
using cos::CosObject;

Result<CosObject> resolve(const CosObject& value, const doc::Document* document) {
  if (value.is_ref() && document) {
    return document->dereference(value);
  }
  return value;
}

Error invalid(std::string_view key) {
  return {ErrorCode::SyntaxError, 0, "Invalid /ExtGState /" + std::string(key)};
}

Result<std::string> blend_mode(const CosObject& value, const doc::Document* document) {
  if (const auto* name = value.as_name()) {
    return name->value;
  }
  const auto* modes = value.as_array();
  if (!modes) {
    return invalid("BM");
  }
  // A legacy array lists alternatives in order of preference.
  constexpr std::string_view standard[] = {
      "Normal",    "Compatible", "Multiply",   "Screen",    "Overlay",   "Darken",
      "Lighten",   "ColorDodge", "ColorBurn",  "HardLight", "SoftLight", "Difference",
      "Exclusion", "Hue",        "Saturation", "Color",     "Luminosity"};
  for (const auto& entry : modes->elements) {
    auto direct = resolve(entry, document);
    if (!direct) {
      return direct.error();
    }
    const auto* name = direct.value().as_name();
    if (!name) {
      return invalid("BM");
    }
    if (std::ranges::find(standard, name->value) != std::end(standard)) {
      return name->value;
    }
  }
  return std::string("Normal");
}

Result<void> apply_pair(GraphicsState& state, std::string_view key, const CosObject& value,
                        const doc::Document* document) {
  const auto* pair = value.as_array();
  if (!pair || pair->elements.size() != 2) {
    return invalid(key);
  }
  auto first = resolve(pair->elements[0], document);
  if (!first) {
    return first.error();
  }
  auto second = resolve(pair->elements[1], document);
  if (!second) {
    return second.error();
  }
  const auto number = second.value().as_number();
  if (!number || !std::isfinite(*number)) {
    return invalid(key);
  }
  if (key == "D") {
    const auto* pattern = first.value().as_array();
    if (!pattern) {
      return invalid(key);
    }
    return set_line_dash(state, *pattern, *number, document);
  }

  // /Font normally supplies the font dictionary itself. Some producers use a resource name.
  if (const auto* font = first.value().as_dict()) {
    state.text_state.font = pair->elements[0];
    state.text_state.font_name.clear();
    for (const auto name_key : {"BaseFont", "Name"}) {
      if (const auto* entry = font->get(name_key)) {
        auto direct = resolve(*entry, document);
        if (!direct) {
          return direct.error();
        }
        if (const auto* name = direct.value().as_name()) {
          state.text_state.font_name = name->value;
          break;
        }
      }
    }
  } else if (const auto* name = first.value().as_name()) {
    state.text_state.font = {};
    state.text_state.font_name = name->value;
  } else {
    return invalid(key);
  }
  state.text_state.font_size = *number;
  return {};
}

Result<void> apply_parameter(GraphicsState& state, std::string_view key, const CosObject& value,
                             const doc::Document* document) {
  if (key == "D" || key == "Font") {
    return apply_pair(state, key, value, document);
  }
  if (key == "BM") {
    auto mode = blend_mode(value, document);
    if (!mode) {
      return mode.error();
    }
    state.blend_mode = std::move(mode.value());
  } else if (key == "SMask") {
    if (value.as_dict()) {
      state.soft_mask = value;
      state.soft_mask_ctm = state.ctm;
    } else if (value.as_name() && value.as_name()->value == "None") {
      state.soft_mask = CosObject{};
      state.soft_mask_ctm = {};
    } else {
      return invalid(key);
    }
  } else if (key == "RI") {
    const auto* name = value.as_name();
    if (!name) {
      return invalid(key);
    }
    state.rendering_intent = name->value;
  } else if (key == "LC" || key == "LJ") {
    const auto style = value.as_int();
    if (!style || *style < 0 || *style > 2) {
      return invalid(key);
    }
    (key == "LC" ? state.line_cap : state.line_join) = static_cast<int>(*style);
  } else {
    const auto n = value.as_number();
    if (!n || !std::isfinite(*n)) {
      return invalid(key);
    }
    if (key == "LW" && *n >= 0) {
      state.line_width = *n;
    } else if (key == "ML" && *n >= 1) {
      state.miter_limit = *n;
    } else if (key == "FL" && *n >= 0 && *n <= 100) {
      state.flatness = *n;
    } else if ((key == "ca" || key == "CA") && *n >= 0 && *n <= 1) {
      (key == "ca" ? state.fill_alpha : state.stroke_alpha) = *n;
    } else {
      return invalid(key);
    }
  }
  return {};
}

}  // namespace

Result<void> set_line_dash(GraphicsState& state, const CosArray& pattern, double phase,
                           const doc::Document* document) {
  const auto max_elements = document ? document->limits().max_container_elements
                                     : SecurityLimits{}.max_container_elements;
  if (pattern.elements.size() > max_elements) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Line dash pattern exceeds element limit"};
  }
  if (!std::isfinite(phase)) {
    return Error{ErrorCode::SyntaxError, 0, "Invalid dash phase"};
  }
  std::vector<double> lengths;
  lengths.reserve(pattern.elements.size());
  bool any_positive = false;
  for (const auto& entry : pattern.elements) {
    auto length = resolve(entry, document);
    if (!length) {
      return length.error();
    }
    const auto n = length.value().as_number();
    if (!n || !std::isfinite(*n) || *n < 0) {
      return Error{ErrorCode::SyntaxError, 0, "Invalid dash length"};
    }
    any_positive |= *n > 0;
    lengths.push_back(*n);
  }
  if (!lengths.empty() && !any_positive) {
    return Error{ErrorCode::SyntaxError, 0, "Dash lengths cannot all be zero"};
  }
  state.dash_array = std::move(lengths);
  state.dash_phase = phase;
  return {};
}

Result<void> apply_ext_gstate(GraphicsState& state, const CosDict& dict,
                              const doc::Document* document) {
  constexpr std::string_view keys[] = {"LW", "LC", "LJ",   "ML", "D",  "ca",
                                       "CA", "BM", "Font", "RI", "FL", "SMask"};
  GraphicsState updated = state;
  for (const auto key : keys) {
    const auto* entry = dict.get(key);
    if (!entry) {
      continue;
    }
    auto value = resolve(*entry, document);
    if (!value) {
      return value.error();
    }
    if (value.value().is_null()) {
      continue;
    }
    auto status = apply_parameter(updated, key, value.value(), document);
    if (!status) {
      return status.error();
    }
  }
  state = std::move(updated);
  return {};
}

}  // namespace vellum::content
