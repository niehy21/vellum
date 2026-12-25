#pragma once

#include <string_view>

namespace vellum::content {

// Computer Modern's extension font names size variants separately. Preserve
// the original name for GID selection, folding only the extracted text.
inline std::string_view type1_math_utf8(std::string_view name) noexcept {
  struct Mapping {
    std::string_view stem, text;
  };
  constexpr Mapping delimiters[] = {
      {"parenleft", "("},
      {"parenright", ")"},
      {"bracketleft", "["},
      {"bracketright", "]"},
      {"braceleft", "{"},
      {"braceright", "}"},
      {"slash", "/"},
      {"backslash", "\\"},
      {"floorleft", "\u230a"},
      {"floorright", "\u230b"},
      {"ceilingleft", "\u2308"},
      {"ceilingright", "\u2309"},
      {"angbracketleft", "\u27e8"},
      {"angbracketright", "\u27e9"},
      {"radical", "\u221a"},
  };
  constexpr Mapping operators[] = {
      {"summation", "\u2211"},      {"product", "\u220f"},      {"coproduct", "\u2210"},
      {"integral", "\u222b"},       {"contintegral", "\u222e"}, {"union", "\u22c3"},
      {"intersection", "\u22c2"},   {"unionmulti", "\u2a04"},   {"unionsq", "\u2a06"},
      {"logicaland", "\u22c0"},     {"logicalor", "\u22c1"},    {"circleplus", "\u2a01"},
      {"circlemultiply", "\u2a02"}, {"circledot", "\u2a00"},
  };
  const auto match = [&](std::string_view suffix, const auto& table) -> std::string_view {
    if (name.ends_with(suffix)) {
      const auto stem = name.substr(0, name.size() - suffix.size());
      for (const auto& entry : table) {
        if (entry.stem == stem) {
          return entry.text;
        }
      }
    }
    return {};
  };
  for (const auto suffix : {"big", "Big", "bigg", "Bigg"}) {
    if (const auto text = match(suffix, delimiters); !text.empty()) {
      return text;
    }
  }
  return name.ends_with("display") ? match("display", operators) : match("text", operators);
}

}  // namespace vellum::content
