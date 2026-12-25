#pragma once

#include <string>
#include <string_view>

namespace vellum::core {

inline constexpr std::string_view cjk_families[] = {
    "microsoftyahei",    "simsun",        "simhei",         "yugothic",   "msgothic",
    "msmincho",          "meiryo",        "malgungothic",   "pingfangsc", "notosanscjksc",
    "notosanscjkjp",     "notosanscjktc", "notosanssc",     "notosansjp", "wenquanyizenhei",
    "wenquanyimicrohei", "simsunextb",    "alibabapuhuitir"};

// PDF subset tags are not part of the PostScript name. Fold only ASCII,
// retaining localized family names and avoiding locale-sensitive matching.
inline std::string normalized_font_name(std::string_view name) {
  if (name.size() > 7 && name[6] == '+' &&
      name.substr(0, 6).find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") == name.npos) {
    name.remove_prefix(7);
  }
  std::string key;
  for (char c : name) {
    if (c != ' ' && c != '-' && c != '_' && c != ',') {
      key += c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
    }
  }
  return key;
}

}  // namespace vellum::core
