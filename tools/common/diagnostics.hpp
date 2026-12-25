#pragma once

#include <string>
#include <string_view>

#include "vellum/i18n/i18n.hpp"

namespace vellum {

// The PDF layers own the English diagnostics. Translate only at the presentation
// boundary, keeping paths, PDF names and unknown technical details verbatim.
inline std::string diagnostic_text(const i18n::Translator& tr, std::string_view message) {
  if (tr.locale() == i18n::Locale::EnUs)
    return std::string(message);

  struct Pattern {
    std::string_view prefix;
    std::string_view key;
    std::string_view suffix = {};
  };
  static constexpr Pattern patterns[] = {
      {"Failed to open file: ", "diagnostic.open"},
      {"Failed to determine file size: ", "diagnostic.size"},
      {"File exceeds size limit: ", "diagnostic.file_limit"},
      {"Malformed PKCS#12 ", "diagnostic.pfx_malformed"},
      {"Unsupported PKCS#12 ", "diagnostic.pfx_unsupported"},
      {"Failed to read file bytes: ", "diagnostic.read"},
      {"Font has no glyph for U+", "diagnostic.missing_glyph"},
      {"No installed font can display U+", "diagnostic.stamp_glyph"},
      {"Install an embeddable font covering character ", "diagnostic.import_font"},
      {"[pdfa.font] /", "diagnostic.archive_font",
       " - No matching embeddable installed face covers the required glyphs"},
      {"Unknown system font: ", "diagnostic.stamp_font"},
      {"Cannot open output ", "diagnostic.output"},
      {"Cannot write ", "diagnostic.write"},
      {"Cannot create split directory: ", "diagnostic.split_dir"},
      {"Choose an empty directory. Cannot create ", "diagnostic.split_path"},
      {"Unknown button state for ", "diagnostic.button_state"},
      {"Field cannot be filled: ", "diagnostic.fill"},
      {"Unknown option for ", "diagnostic.option"},
      {"Unknown form field: ", "diagnostic.field"},
      {"Ambiguous field name: ", "diagnostic.ambiguous"},
      {"Expected a string or boolean for field ", "diagnostic.value"},
      {"Invalid XRef free-list link at ", "diagnostic.free_link"},
      {"Changed /Encrypt entry /", "diagnostic.changed"},
      {"Duplicate dictionary key /", "diagnostic.duplicate"},
      {"Dangling reference to ", "diagnostic.dangling"},
      {"Incorrect /Pages /Count, expected ", "diagnostic.count"},
      {"Expected consecutive page or shared objects at byte ", "diagnostic.consecutive"},
      {"Circular object dependency at object ", "diagnostic.cycle"},
      {"Object stream member missing from XRef: ", "diagnostic.member"},
      {"Codec not registered: ", "diagnostic.codec"},
      {"Unexpected keyword '", "diagnostic.keyword", "'"},
      {"Duplicate dictionary key '/", "diagnostic.duplicate_strict", "' in Strict mode"},
      {"Duplicate dictionary key '/", "diagnostic.duplicate_last", "'; last value wins"},
  };

  const auto translate = [&](std::string_view detail) {
    const auto text = tr.tr(detail);
    if (text != detail)
      return std::string(text);
    for (const auto& pattern : patterns) {
      if (detail.starts_with(pattern.prefix) && detail.ends_with(pattern.suffix) &&
          detail.size() >= pattern.prefix.size() + pattern.suffix.size()) {
        detail.remove_prefix(pattern.prefix.size());
        detail.remove_suffix(pattern.suffix.size());
        return tr.tr_fmt(pattern.key, {detail});
      }
    }
    return std::string(detail);
  };

  // Checker appends a byte offset to parser warnings. Do not parse a suffix
  // on a file or form error, where the same text can be part of a user value.
  constexpr std::string_view marker = " (offset ";
  constexpr std::string_view recovery = "Rebuilding XRef by scanning objects: ";
  constexpr std::string_view skipped = "Skipped decoding: ";
  if (message.starts_with(skipped))
    return tr.tr_fmt("diagnostic.skipped", {translate(message.substr(skipped.size()))});
  const auto recover = [&](std::string_view detail) {
    return tr.tr_fmt("diagnostic.rebuild", {translate(detail.substr(recovery.size()))});
  };
  if (message.ends_with(')')) {
    const auto pos = message.rfind(marker);
    if (pos != message.npos) {
      const auto base = message.substr(0, pos);
      const auto number =
          message.substr(pos + marker.size(), message.size() - pos - marker.size() - 1);
      if (!number.empty() && number.find_first_not_of("0123456789") == number.npos) {
        if (base.starts_with(recovery))
          return tr.tr_fmt("diagnostic.offset", {recover(base), number});
        if (i18n::has_translation(tr.locale(), base) ||
            base.starts_with("Duplicate dictionary key '/"))
          return tr.tr_fmt("diagnostic.offset", {translate(base), number});
      }
    }
  }
  return message.starts_with(recovery) ? recover(message) : translate(message);
}

}  // namespace vellum
