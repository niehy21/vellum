#include "vellum/doc/font_embed.hpp"

#include <algorithm>
#include <utility>

#include "appearance_encoding.hpp"
#include "doc_util.hpp"
#include "truetype_subset.hpp"
#include "utf8.hpp"
#include "vellum/core/standard14.hpp"

namespace vellum::doc {
namespace {

using cos::CosArray;
using cos::CosDict;
using cos::CosObject;

template <typename Visit>
bool visit_codes(const EmbeddedFont& font, std::string_view text, Visit visit) {
  bool complete = true;
  while (!text.empty()) {
    const auto cp = detail::next_scalar(text);
    const auto it = cp ? font.unicode_to_code.find(cp.value()) : font.unicode_to_code.end();
    if (it == font.unicode_to_code.end()) {
      complete = false;
      visit(font.is_composite ? 0 : '?');
    } else {
      visit(it->second);
    }
  }
  return complete;
}

void hex_word(std::string& out, std::uint32_t value) {
  for (int shift : {12, 8, 4, 0}) {
    out += "0123456789ABCDEF"[(value >> shift) & 15];
  }
}

// ISO 32000-1 §9.10.3. Each bfchar block has at most 100 records.
std::string to_unicode(const std::map<std::uint32_t, std::uint16_t>& codes) {
  std::string out = R"(/CIDInit /ProcSet findresource begin
12 dict begin
begincmap
/CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def
/CMapName /Adobe-Identity-UCS def
/CMapType 2 def
1 begincodespacerange
<0000> <FFFF>
endcodespacerange
)";
  auto it = codes.begin();
  for (auto remaining = codes.size(); remaining;) {
    const auto count = std::min<std::size_t>(100, remaining);
    out += std::to_string(count) + " beginbfchar\n";
    for (std::size_t i = 0; i < count; ++i, ++it) {
      const auto [cp, gid] = *it;
      out += '<';
      hex_word(out, gid);
      out += "> <";
      if (cp < 0x10000) {
        hex_word(out, cp);
      } else {
        hex_word(out, 0xd800 + ((cp - 0x10000) >> 10));
        hex_word(out, 0xdc00 + (cp & 0x3ff));
      }
      out += ">\n";
    }
    out += "endbfchar\n";
    remaining -= count;
  }
  out += "endcmap\nCMapName currentdict /CMap defineresource pop\nend end\n";
  return out;
}

Result<cos::CosRef> compressed_stream(Document& doc, CosDict dict,
                                      std::span<const std::byte> data) {
  auto filter = CosObject::make_name("FlateDecode");
  auto encoded =
      doc.codecs().encode_pipeline(data, filter, nullptr, doc.limits().max_decompressed_bytes);
  if (!encoded) {
    return encoded.error();
  }
  dict.set("Filter", std::move(filter));
  return detail::store_stream(doc, std::move(dict), std::move(encoded.value()));
}

Result<EmbeddedFont> embed_subset(Document& doc, detail::FontSubset& face) {
  const auto cmap = to_unicode(face.unicode_to_code);
  const auto limit = doc.limits().max_decompressed_bytes;
  if (face.bytes.size() > limit || cmap.size() > limit - face.bytes.size()) {
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "Font stream budget exceeded"};
  }
  if (face.widths_em.size() > doc.limits().max_container_elements) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many CIDFont widths"};
  }
  CosDict file;
  if (face.cff)
    file.set("Subtype", CosObject::make_name("CIDFontType0C"));
  else
    file.set("Length1", CosObject::make_int(static_cast<std::int64_t>(face.bytes.size())));
  auto program = compressed_stream(doc, std::move(file), face.bytes);
  if (!program) {
    return program.error();
  }
  auto mapping = compressed_stream(doc, {}, std::as_bytes(std::span(cmap)));
  if (!mapping) {
    return mapping.error();
  }

  const auto name = CosObject::make_name(face.base_font);
  const auto units = [](double em) { return CosObject::make_real(em * 1000); };
  CosArray box;
  for (double coord : face.bbox_em) {
    box.elements.push_back(units(coord));
  }
  CosDict descriptor;
  descriptor.set("Type", CosObject::make_name("FontDescriptor"));
  descriptor.set("FontName", name);
  // CID fonts use a symbolic encoding, independent of the Latin character set.
  descriptor.set("Flags",
                 CosObject::make_int(4 | (face.fixed_pitch ? 1 : 0) | (face.italic ? 64 : 0)));
  descriptor.set("FontBBox", CosObject::make_array(std::move(box)));
  descriptor.set("ItalicAngle", CosObject::make_real(face.italic_angle));
  descriptor.set("Ascent", units(face.ascent_em));
  descriptor.set("Descent", units(face.descent_em));
  descriptor.set("CapHeight", units(face.cap_height_em));
  descriptor.set("FontWeight", CosObject::make_int(face.bold ? 700 : 400));
  descriptor.set("StemV", CosObject::make_int(face.bold ? 120 : 80));
  descriptor.set(face.cff ? "FontFile3" : "FontFile2", CosObject(program.value()));
  auto desc = detail::allocate(doc, CosObject::make_dict(std::move(descriptor)));
  if (!desc) {
    return desc.error();
  }

  EmbeddedFont result;
  CosArray widths;
  for (std::size_t gid = 0; gid < face.widths_em.size(); ++gid) {
    const auto width = face.widths_em[gid];
    result.code_width_em.emplace(static_cast<std::uint16_t>(gid), width);
    widths.elements.push_back(units(width));
  }
  CosDict system;
  system.set("Registry", CosObject::make_string("Adobe"));
  system.set("Ordering", CosObject::make_string("Identity"));
  system.set("Supplement", CosObject::make_int(0));
  CosDict child;
  child.set("Type", CosObject::make_name("Font"));
  child.set("Subtype", CosObject::make_name(face.cff ? "CIDFontType0" : "CIDFontType2"));
  child.set("BaseFont", name);
  child.set("CIDSystemInfo", CosObject::make_dict(std::move(system)));
  child.set("FontDescriptor", CosObject(desc.value()));
  if (!face.cff)
    child.set("CIDToGIDMap", CosObject::make_name("Identity"));
  child.set("W", CosObject::make_array(
                     {{CosObject::make_int(0), CosObject::make_array(std::move(widths))}}));
  auto cid = detail::allocate(doc, CosObject::make_dict(std::move(child)));
  if (!cid) {
    return cid.error();
  }
  CosDict font;
  font.set("Type", CosObject::make_name("Font"));
  font.set("Subtype", CosObject::make_name("Type0"));
  font.set("BaseFont", name);
  font.set("Encoding", CosObject::make_name("Identity-H"));
  font.set("DescendantFonts", CosObject::make_array({{CosObject(cid.value())}}));
  font.set("ToUnicode", CosObject(mapping.value()));
  auto ref = detail::allocate(doc, CosObject::make_dict(std::move(font)));
  if (!ref) {
    return ref.error();
  }
  result.font_resource = CosObject(ref.value());
  result.pdf_base_font = std::move(face.base_font);
  result.is_composite = true;
  result.ascent_em = face.ascent_em;
  result.descent_em = face.descent_em;
  result.unicode_to_code = std::move(face.unicode_to_code);
  return result;
}

}  // namespace

std::string EmbeddedFont::encode_utf8(std::string_view utf8) const {
  std::string out;
  visit_codes(*this, utf8, [&](std::uint16_t code) {
    if (is_composite) {
      out += static_cast<char>(code >> 8);
    }
    out += static_cast<char>(code & 255);
  });
  return out;
}

bool EmbeddedFont::can_encode(std::string_view utf8) const {
  return visit_codes(*this, utf8, [](std::uint16_t) {});
}

double EmbeddedFont::width_em(std::string_view utf8) const {
  double width = 0;
  visit_codes(*this, utf8, [&](std::uint16_t code) {
    if (auto it = code_width_em.find(code); it != code_width_em.end()) {
      width += it->second;
    }
  });
  return width;
}

std::span<const std::string_view> builtin_font_names() noexcept {
  static constexpr std::string_view names[] = {
      "Helvetica",   "Helvetica-Bold", "Helvetica-Oblique", "Helvetica-BoldOblique",
      "Times-Roman", "Times-Bold",     "Times-Italic",      "Times-BoldItalic",
      "Courier",     "Courier-Bold",   "Courier-Oblique",   "Courier-BoldOblique",
      "Symbol",      "ZapfDingbats"};
  return names;
}

Result<EmbeddedFont> builtin_font(std::string_view name) {
  const auto* metrics = core::standard14_metrics(name);
  if (!metrics || metrics->name != name) {
    return Error{ErrorCode::NotFound, 0, "Unknown Standard 14 font"};
  }
  EmbeddedFont face;
  face.pdf_base_font = name;
  CosDict dict;
  dict.set("Type", CosObject::make_name("Font"));
  dict.set("Subtype", CosObject::make_name("Type1"));
  dict.set("BaseFont", CosObject::make_name(face.pdf_base_font));
  if (name != "Symbol" && name != "ZapfDingbats") {
    dict.set("Encoding", CosObject::make_name("WinAnsiEncoding"));
  }
  if (auto status = detail::simple_encoding(face, metrics, dict.get("Encoding")); !status) {
    return status.error();
  }
  face.font_resource = CosObject::make_dict(std::move(dict));
  return face;
}

Result<EmbeddedFont> embed_font_for_text(Document& doc, const FontSpec& spec,
                                         std::string_view utf8_text) {
  return embed_font_for_text(doc, spec, utf8_text, SystemFontCoverage::RequireAll);
}

Result<EmbeddedFont> embed_font_for_text(Document& doc, const FontSpec& spec,
                                         std::string_view utf8_text, SystemFontCoverage coverage) {
  if (utf8_text.size() > doc.limits().max_string_bytes) {
    return Error{ErrorCode::StringLimitExceeded, 0, "Text exceeds byte limit"};
  }
  if (spec.kind == FontKind::Builtin) {
    return builtin_font(spec.name);
  }
  auto face = detail::subset_sfnt(spec, utf8_text, doc.limits(), coverage);
  if (!face) {
    return face.error();
  }
  if (coverage == SystemFontCoverage::Available && face.value().unicode_to_code.empty())
    return EmbeddedFont{};
  // Publish the five interdependent objects atomically, including when a
  // custom codec or a document object limit prevents the last allocation.
  auto draft = doc;
  auto font = embed_subset(draft, face.value());
  if (font) {
    doc = std::move(draft);
  }
  return font;
}

}  // namespace vellum::doc
