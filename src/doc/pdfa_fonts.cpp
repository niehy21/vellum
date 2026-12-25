#include "pdfa_fonts.hpp"

#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../core/font_name.hpp"
#include "doc_util.hpp"
#include "utf8.hpp"
#include "vellum/content/interpreter.hpp"
#include "vellum/core/standard14.hpp"
#include "vellum/doc/cmap.hpp"
#include "vellum/doc/encoding.hpp"
#include "vellum/doc/font_embed.hpp"
#include "vellum/doc/pages.hpp"

namespace vellum::doc::detail {
namespace {

using cos::CosDict;
using cos::CosObject;
using cos::CosRef;
using Code = std::pair<std::size_t, std::uint32_t>;

struct Font {
  CosRef owner;
  const CosDict* dictionary;
  std::string base;
  std::optional<CMap> encoding;
  std::set<Code> used;
  std::string blocker;
};

Result<CMap> read_map(const Document& doc, const CosObject& object, std::size_t depth = 0) {
  if (depth >= doc.limits().max_nesting_depth || depth > doc.limits().max_indirect_hops)
    return Error{ErrorCode::NestingDepthExceeded, 0, "Too many /UseCMap levels"};
  if (const auto* name = object.as_name())
    return CMap::predefined(name->value);
  const auto* stream = object.as_stream();
  if (!stream)
    return Error{ErrorCode::SyntaxError, 0, "Expected CMap stream or name"};
  std::shared_ptr<const CMap> parent;
  if (stream->dict.contains("UseCMap")) {
    auto entry = lookup(doc, stream->dict, "UseCMap");
    if (!entry)
      return entry.error();
    auto base = read_map(doc, entry.value(), depth + 1);
    if (!base)
      return base.error();
    parent = std::make_shared<CMap>(std::move(base.value()));
  }
  auto data = doc.decode_stream(*stream);
  if (!data)
    return data.error();
  auto result = CMap::parse(data.value(), {ParseMode::Strict, doc.limits()}, std::move(parent));
  if (result && stream->dict.get_int("WMode") == 1)
    result.value().set_vertical_mode(true);
  return result;
}

bool embedded(const Document& doc, const CosDict& font) {
  auto desc = lookup(doc, font, "FontDescriptor");
  if (desc && desc.value().is_dict()) {
    for (auto key : {"FontFile", "FontFile2", "FontFile3"}) {
      auto program = lookup(doc, *desc.value().as_dict(), key);
      if (program && program.value().is_stream())
        return true;
    }
  }
  return false;
}

// Bind Tf and ExtGState using the regular interpreter. In particular a form
// may shadow a caller's resource name, inherit a selection or restore it via Q.
class Usage final : public content::IContentSink {
public:
  explicit Usage(const Document& source) : doc_(source) {}

  Result<void> collect();
  std::vector<Font> fonts;

private:
  void visit(CosRef owner, const CosObject& object);
  void inspect(CosRef owner, const CosDict& dict);
  Result<content::Point> show_text(const content::ContentOp& instruction,
                                   const content::InterpreterState& state) override;
  const Document& doc_;
  std::map<const CosDict*, std::size_t> index_;
  std::vector<const cos::CosStream*> forms_;
};

void Usage::inspect(CosRef owner, const CosDict& dict) {
  auto subtype = lookup(doc_, dict, "Subtype");
  if (!subtype || !subtype.value().is_name())
    return;
  auto& kind = subtype.value().as_name()->value;
  if (kind != "TrueType" && kind != "Type1" && kind != "MMType1" && kind != "Type0")
    return;
  auto name = lookup(doc_, dict, "BaseFont");
  if (!name || !name.value().is_name())
    return;
  const bool composite = kind == "Type0";
  if (composite) {
    auto children = lookup(doc_, dict, "DescendantFonts");
    auto* array = children ? children.value().as_array() : nullptr;
    if (!array || array->elements.size() != 1)
      return;  // Structural check reports malformed descendants.
    auto child = doc_.dereference(array->elements.front());
    if (!child || !child.value().is_dict() || embedded(doc_, *child.value().as_dict()))
      return;
  } else if (embedded(doc_, dict)) {
    return;
  }
  if (!index_.emplace(&dict, fonts.size()).second)
    return;
  auto& font = fonts.emplace_back(Font{owner, &dict, name.value().as_name()->value, {}, {}, {}});
  if (composite) {
    auto entry = lookup(doc_, dict, "Encoding");
    if (!entry) {
      font.blocker = entry.error().message;
      return;
    }
    auto map = read_map(doc_, entry.value());
    if (!map) {
      font.blocker = map.error().message;
      return;
    }
    font.encoding = std::move(map.value());
  }
}

// Input has been strictly reopened with object streams disabled. Follow only
// direct children here. Each indirect object is reached once through its xref.
void Usage::visit(CosRef owner, const CosObject& object) {
  const auto* stream = object.as_stream();
  const auto* dict = stream ? &stream->dict : object.as_dict();
  if (dict) {
    if (stream && (dict->get_name("Subtype") == "Form" || dict->get_int("PatternType") == 1))
      forms_.push_back(stream);
    if (dict->contains("BaseFont"))
      inspect(owner, *dict);
    for (const auto& field : dict->entries) visit(owner, field.value);
  } else if (const auto* array = object.as_array()) {
    for (const auto& item : array->elements) visit(owner, item);
  }
}

Result<content::Point> Usage::show_text(const content::ContentOp& instruction,
                                        const content::InterpreterState& state) {
  const auto selected = doc_.dereference(state.graphics.text_state.font);
  if (!selected)
    return selected.error();
  auto current = index_.find(selected.value().as_dict());
  if (current == index_.end())
    return content::Point{};
  auto& font = fonts[current->second];
  if (!font.blocker.empty())
    return content::Point{};
  auto record = [&](const CosObject& value) {
    if (const auto* text = value.as_string()) {
      std::string_view bytes = text->bytes;
      while (!bytes.empty()) {
        const CMapCode code = font.encoding
                                  ? font.encoding->read_code(bytes)
                                  : CMapCode{static_cast<unsigned char>(bytes.front()), 1, true};
        if (!code.valid) {
          font.blocker = "Cannot decode a character with the declared /Encoding";
          return;
        }
        font.used.emplace(code.length, code.value);
        if (font.used.size() > doc_.limits().max_container_elements) {
          font.blocker = "Too many distinct character codes";
          return;
        }
        bytes.remove_prefix(code.length);
      }
    }
  };
  for (const auto& item : instruction.operands) {
    if (const auto* array = item.as_array()) {
      for (const auto& element : array->elements) record(element);
    } else {
      record(item);
    }
  }
  return content::Point{};
}

Result<void> Usage::collect() {
  for (auto number : doc_.object_numbers()) {
    const auto& entry = doc_.xref().entries.at(number);
    const CosRef ref{number, static_cast<std::uint16_t>(entry.field2)};
    auto object = doc_.resolve_object(ref);
    if (!object)
      return object.error();
    visit(ref, object.value());
  }
  if (fonts.empty())
    return {};
  auto pages = resolve_pages(doc_);
  if (!pages)
    return pages.error();
  const content::InterpretOptions limits{doc_.limits().max_content_ops,
                                         doc_.limits().max_nesting_depth};
  for (const auto& page : pages.value()) {
    auto status = content::ContentInterpreter::interpret_resolved_page(doc_, page, *this, limits);
    if (!status)
      return status.error();
  }
  // Annotation appearances and tiling patterns need not be invoked by Do.
  for (const auto* form : forms_) {
    auto resources = lookup(doc_, form->dict, "Resources");
    if (!resources)
      return resources.error();
    const auto* dict = resources.value().as_dict();
    if (!dict)
      continue;
    auto bytes = doc_.decode_stream(*form);
    if (!bytes)
      return bytes.error();
    auto status =
        content::ContentInterpreter::interpret_stream(doc_, bytes.value(), *dict, *this, limits);
    if (!status)
      return status.error();
  }
  return {};
}

// Exact PostScript, display and localized names first. Only the known
// Standard 14 families permit fallback to a metrically compatible family.
std::vector<const SystemFontInfo*> candidates(const std::vector<SystemFontInfo>& system,
                                              std::string_view base) {
  std::vector<const SystemFontInfo*> exact, compatible;
  const auto name = core::normalized_font_name(base);
  const auto* standard = core::standard14_metrics(base);
  const bool bold = standard ? standard->is_bold : name.find("bold") != name.npos;
  const bool italic = standard
                          ? standard->is_italic
                          : name.find("italic") != name.npos || name.find("oblique") != name.npos;
  for (const auto& face : system) {
    const auto family = core::normalized_font_name(face.family);
    const bool styled = face.is_bold == bold && face.is_italic == italic;
    if (name == core::normalized_font_name(face.postscript_name) ||
        name == core::normalized_font_name(face.display_name) ||
        (styled &&
         (family == name || std::ranges::any_of(face.localized_names, [&](const auto& local) {
            return core::normalized_font_name(local) == name;
          })))) {
      exact.push_back(&face);
      continue;
    }
    if (!standard || !styled)
      continue;
    auto alias = core::standard14_metrics(face.postscript_name);
    if (alias == standard ||
        (standard->name.starts_with("Helvetica") && family == "liberationsans") ||
        (standard->name.starts_with("Times") && family == "liberationserif") ||
        (standard->name.starts_with("Courier") && family == "liberationmono") ||
        (standard->name == "Symbol" &&
         (family == "standardsymbolsps" || family == "segoeuisymbol")) ||
        (standard->name == "ZapfDingbats" && (family == "d050000l" || family == "segoeuisymbol")))
      compatible.push_back(&face);
  }
  exact.insert(exact.end(), compatible.begin(), compatible.end());
  return exact;
}

using Characters = std::map<Code, std::uint32_t>;

Result<Characters> decode(const Document& doc, const Font& font) {
  std::optional<SimpleEncoding> simple;
  auto mapping = lookup(doc, *font.dictionary, "ToUnicode");
  if (!mapping)
    return mapping.error();
  std::optional<CMap> unicode;
  if (!mapping.value().is_null()) {
    auto map = read_map(doc, mapping.value());
    if (!map)
      return map.error();
    unicode = std::move(map.value());
  }
  if (!font.encoding) {
    std::string_view builtin = "StandardEncoding";
    if (const auto* standard = core::standard14_metrics(font.base)) {
      if (standard->name == "Symbol")
        builtin = "SymbolEncoding";
      if (standard->name == "ZapfDingbats")
        builtin = "ZapfDingbatsEncoding";
    }
    auto entry = lookup(doc, *font.dictionary, "Encoding");
    if (!entry)
      return entry.error();
    auto encoding = resolve_encoding(entry.value(), builtin, &doc);
    if (!encoding)
      return encoding.error();
    simple = std::move(encoding.value());
  }
  Characters result;
  auto add = [&](Code code) {
    const auto [length, value] = code;
    auto text = unicode ? unicode->lookup_unicode(value, length) : std::string{};
    if (text.empty())
      text = simple ? simple->utf8(static_cast<std::uint8_t>(value))
                    : font.encoding->lookup_unicode(value, length);
    // Keep the original ToUnicode for text extraction even where an existing
    // ligature is represented by a multi-scalar Unicode sequence.
    std::string_view rest = text;
    auto scalar = next_scalar(rest);
    if (scalar && !rest.empty() && simple) {
      text = simple->utf8(static_cast<std::uint8_t>(value));
      rest = text;
      scalar = next_scalar(rest);
    }
    if (!scalar || !rest.empty() || scalar.value() == 0 || scalar.value() == '\n' ||
        scalar.value() == '\r')
      return false;
    result.emplace(code, scalar.value());
    return true;
  };
  for (auto code : font.used) {
    if (!add(code))
      return Error{ErrorCode::NotFound, 0, "No single glyph mapping for a used character code"};
  }
  if (font.used.empty() && simple) {
    // Unused resources can still be selected by interactive fields.
    for (std::uint32_t i = 0; i != 256; ++i) add({1, i});
  } else if (font.used.empty() && unicode) {
    for (auto [cp, cid] : unicode->identity_codes()) result.emplace(Code{2, cid}, cp);
  }
  if (result.empty())
    return Error{ErrorCode::NotFound, 0, "No usable Unicode mapping for this font"};
  return result;
}

std::string hex_code(std::uint32_t code, std::size_t bytes) {
  std::string text(2 * bytes, '0');
  for (std::size_t n = text.size(); n > 0; --n) {
    text[n - 1] = "0123456789ABCDEF"[code & 15];
    code >>= 4;
  }
  return text;
}

std::string utf16(std::uint32_t cp) {
  if (cp < 0x10000)
    return hex_code(cp, 2);
  cp -= 0x10000;
  return hex_code(0xd800 + (cp >> 10), 2) + hex_code(0xdc00 + (cp & 1023), 2);
}

Result<CosRef> make_cmap(Document& doc, const std::vector<CMapCodeSpace>& spaces,
                         const Characters& chars, const EmbeddedFont& subset,
                         const std::string& name, bool vertical, bool unicode) {
  const std::string ordering = unicode ? "UCS" : "Identity";
  std::string text =
      "/CIDInit /ProcSet findresource begin\n12 dict begin\nbegincmap\n"
      "/CIDSystemInfo << /Registry (Adobe) /Ordering (" +
      ordering + ") /Supplement 0 >> def\n/CMapName /" + name + " def\n/CMapType " +
      (unicode ? "2" : "1") + " def\n";
  if (vertical && !unicode)
    text += "/WMode 1 def\n";
  for (std::size_t pos = 0; pos < spaces.size();) {
    const auto count = std::min<std::size_t>(100, spaces.size() - pos);
    text += std::to_string(count) + " begincodespacerange\n";
    for (std::size_t n = 0; n < count; ++n) {
      const auto& [low, high, length] = spaces[pos++];
      text += "<" + hex_code(low, length) + "> <" + hex_code(high, length) + ">\n";
    }
    text += "endcodespacerange\n";
  }
  auto it = chars.begin();
  for (std::size_t remaining = chars.size(); remaining;) {
    const auto count = std::min<std::size_t>(100, remaining);
    text += std::to_string(count) + (unicode ? " beginbfchar\n" : " begincidchar\n");
    for (std::size_t n = 0; n < count; ++n, ++it) {
      const auto& [code, cp] = *it;
      text += "<" + hex_code(code.second, code.first) + "> ";
      if (unicode)
        text += "<" + utf16(cp) + ">\n";
      else
        text += std::to_string(subset.unicode_to_code.at(cp)) + "\n";
    }
    text += unicode ? "endbfchar\n" : "endcidchar\n";
    remaining -= count;
  }
  text += "endcmap\nCMapName currentdict /CMap defineresource pop\nend end\n";
  if (text.size() > doc.limits().max_decompressed_bytes)
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "Replacement CMap exceeds stream limit"};
  CosDict dict;
  if (!unicode) {
    CosDict info;
    info.set("Registry", CosObject::make_string("Adobe"));
    info.set("Ordering", CosObject::make_string(ordering));
    info.set("Supplement", CosObject::make_int(0));
    dict.set("Type", CosObject::make_name("CMap"));
    dict.set("CMapName", CosObject::make_name(name));
    dict.set("WMode", CosObject::make_int(vertical ? 1 : 0));
    dict.set("CIDSystemInfo", CosObject::make_dict(std::move(info)));
  }
  const auto data = std::as_bytes(std::span(text));
  return store_stream(doc, std::move(dict), {data.begin(), data.end()});
}

// Keep every original text-show byte and the one-byte space semantics. A
// custom Type 0 encoding maps those bytes to the subset's new CIDs, including
// after a source /Differences remapping or a mixed-width composite encoding.
Result<CosObject> replace_font(Document& doc, const Font& font, Characters chars,
                               const EmbeddedFont& subset) {
  auto entry = doc.dereference(subset.font_resource);
  if (!entry)
    return entry.error();
  auto result = *entry.value().as_dict();
  const auto spaces =
      font.encoding ? font.encoding->code_spaces() : std::vector<CMapCodeSpace>{{0, 255, 1}};
  if (spaces.empty())
    return Error{ErrorCode::SyntaxError, 0, "Replacement needs a valid CMap codespace"};
  const bool vertical = font.encoding && font.encoding->vertical_mode();
  const auto name = "Vellum-" + std::to_string(subset.font_resource.as_ref()->obj_num);
  if (font.used.empty())
    std::erase_if(chars,
                  [&](const auto& pair) { return !subset.unicode_to_code.contains(pair.second); });
  auto encoding = make_cmap(doc, spaces, chars, subset, name, vertical, false);
  if (!encoding)
    return encoding.error();
  result.set("Encoding", CosObject(encoding.value()));
  const auto* descendants = result.get("DescendantFonts")->as_array();
  auto cid = doc.dereference(descendants->elements.front());
  if (!cid)
    return cid.error();
  if (cid.value().as_dict()->get_name("Subtype") == "CIDFontType0")
    result.set("BaseFont", CosObject::make_name(subset.pdf_base_font + "-" + name));
  if (auto* mapping = font.dictionary->get("ToUnicode")) {
    result.set("ToUnicode", *mapping);
  } else {
    auto unicode = make_cmap(doc, spaces, chars, subset, name + "-UCS", vertical, true);
    if (!unicode)
      return unicode.error();
    result.set("ToUnicode", CosObject(unicode.value()));
  }
  return CosObject::make_dict(std::move(result));
}

}  // namespace

Result<FontReplacements> archival_fonts(const Document& source, Document& draft,
                                        std::vector<CheckIssue>& issues) {
  FontReplacements replacements;
  Usage usage(source);
  if (auto status = usage.collect(); !status)
    return status.error();
  if (usage.fonts.empty())
    return replacements;
  const auto system = discover_system_fonts();
  for (const auto& font : usage.fonts) {
    auto report = [&](const std::string& reason) {
      if (issues.size() < source.limits().max_container_elements)
        issues.push_back({CheckIssue::Severity::Error, ErrorCode::NotFound, font.owner,
                          "[pdfa.font] /" + font.base + " - " + reason});
    };
    if (!font.blocker.empty()) {
      report(font.blocker);
      continue;
    }
    auto chars = decode(source, font);
    if (!chars) {
      report(chars.error().message);
      continue;
    }
    std::string text;
    for (const auto& [code, cp] : chars.value()) append_utf8(text, cp);
    const auto coverage =
        font.used.empty() ? SystemFontCoverage::Available : SystemFontCoverage::RequireAll;
    for (const auto* face : candidates(system, font.base)) {
      auto subset = embed_font_for_text(
          draft, {FontKind::System, face->display_name, face->file_path, face->face_index}, text,
          coverage);
      if (!subset) {
        const auto code = subset.error().code;
        if (code == ErrorCode::NotFound || code == ErrorCode::SyntaxError ||
            code == ErrorCode::InvalidHeader || code == ErrorCode::IoError)
          continue;
        return subset.error();
      }
      if (subset.value().unicode_to_code.empty())
        continue;
      auto replacement = replace_font(draft, font, std::move(chars.value()), subset.value());
      if (!replacement)
        return replacement.error();
      replacements.emplace(font.dictionary, std::move(replacement.value()));
      break;
    }
    if (!replacements.contains(font.dictionary))
      report("No matching embeddable installed face covers the required glyphs");
  }
  return replacements;
}

}  // namespace vellum::doc::detail
