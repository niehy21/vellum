#pragma once

#include "utf8.hpp"
#include "vellum/core/standard14.hpp"
#include "vellum/doc/encoding.hpp"
#include "vellum/doc/font_embed.hpp"

namespace vellum::doc::detail {

// Initial creation and subsequent appearance regeneration must agree about
// Standard 14 advances, glyph aliases and the two native symbolic encodings.
inline Result<void> simple_encoding(EmbeddedFont& face, const core::Standard14Metrics* metrics,
                                    const cos::CosObject* encoding, const Document* doc = nullptr) {
  std::string_view builtin = "StandardEncoding";
  if (metrics) {
    face.ascent_em = metrics->ascent / 1000.;
    face.descent_em = metrics->descent / 1000.;
    if (metrics->name == "Symbol") {
      builtin = "SymbolEncoding";
    } else if (metrics->name == "ZapfDingbats") {
      builtin = "ZapfDingbatsEncoding";
    }
  }
  auto table = resolve_encoding(encoding ? *encoding : cos::CosObject{}, builtin, doc);
  if (!table) {
    return table.error();
  }
  for (std::uint16_t code = 0; code < 256; ++code) {
    const auto text = table.value().utf8(static_cast<std::uint8_t>(code));
    if (!text.empty()) {
      std::string_view rest = text;
      const auto cp = next_scalar(rest);
      if (cp && rest.empty()) {
        face.unicode_to_code.try_emplace(cp.value(), code);
      }
    }
    const int width = metrics ? metrics->width(table.value().names[code]) : 500;
    face.code_width_em.emplace(code, width / 1000.);
  }
  return {};
}

}  // namespace vellum::doc::detail
