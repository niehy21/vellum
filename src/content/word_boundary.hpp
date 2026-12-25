#pragma once

#include <string_view>

namespace vellum::content::detail {

inline bool whitespace(std::string_view text) {
  return text == " " || text == "\t" || text == "\n" || text == "\r" || text == "\u00a0" ||
         text == "\u3000";
}

// UTF-8 preserves scalar order. Inspect the boundary scalar only, including
// supplementary-plane ideographs in multi-scalar /ActualText or ToUnicode.
inline bool cjk(std::string_view text, bool last) {
  if (text.empty()) {
    return false;
  }
  if (last) {
    auto i = text.size() - 1;
    while (i && (static_cast<unsigned char>(text[i]) & 0xc0U) == 0x80U) {
      --i;
    }
    text.remove_prefix(i);
  }
  return (text >= "\u2e80" && text < "\ua000") || (text >= "\uac00" && text < "\ud7b0") ||
         (text >= "\uf900" && text < "\ufb00") || (text >= "\uff00" && text < "\ufff0") ||
         (text >= "\U00020000" && text < "\U00032400");
}

inline bool adjacent_cjk(std::string_view a, std::string_view b) {
  return cjk(a, true) && cjk(b, false);
}

inline bool word_gap(double gap, double space_width, std::string_view before,
                     std::string_view after) {
  return gap > .32 * space_width && !adjacent_cjk(before, after);
}

}  // namespace vellum::content::detail
