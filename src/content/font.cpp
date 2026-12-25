#include "vellum/content/font.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <initializer_list>
#include <span>
#include <utility>
#include <variant>

#include "../core/font_name.hpp"
#include "../doc/cid_widths.hpp"
#include "sfnt_directory.hpp"
#include "type1_encoding.hpp"
#include "utf8.hpp"
#include "vellum/content/encoding.hpp"
#include "vellum/content/standard14.hpp"
#include "vellum/doc/document.hpp"

namespace vellum::content {
namespace {

using cos::CosDict;
using cos::CosObject;
using doc::Document;

Error invalid(std::string message) {
  return {ErrorCode::SyntaxError, 0, std::move(message)};
}

Error excessive(std::string message) {
  return {ErrorCode::ContainerLimitExceeded, 0, std::move(message)};
}

Result<CosDict> fields(const Document& doc, const CosDict& dict,
                       std::initializer_list<std::string_view> keys) {
  CosDict result;
  for (const auto key : keys) {
    if (const auto* entry = dict.get(key)) {
      auto value = doc.dereference(*entry);
      if (!value) {
        return value.error();
      }
      result.set(std::string(key), std::move(value.value()));
    }
  }
  return result;
}

std::optional<double> number(const CosDict& dict, std::string_view key) {
  const auto* value = dict.get(key);
  return value ? value->as_number() : std::nullopt;
}

using doc::detail::font_number;

template <std::size_t N>
Result<std::array<double, N>> numbers(const Document& doc, const CosObject& object) {
  const auto* array = object.as_array();
  if (!array || array->elements.size() != N) {
    return invalid("Incorrect length of font array");
  }
  std::array<double, N> values{};
  for (std::size_t i = 0; i < N; ++i) {
    auto value = font_number(doc, array->elements[i]);
    if (!value) {
      return value.error();
    }
    values[i] = value.value();
  }
  return values;
}

// Inputs here have already been converted by the AGL or CMap scalar encoder.
std::optional<std::uint32_t> single_scalar(std::string_view text) {
  if (text.empty() || text.size() > 4) {
    return {};
  }
  const auto lead = static_cast<unsigned char>(text.front());
  const std::size_t length = lead < 0x80 ? 1 : lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
  if (text.size() != length) {
    return {};
  }
  std::uint32_t value = lead & (length == 1 ? 0x7fU : 0x7fU >> length);
  for (const auto byte : text.substr(1)) {
    value = (value << 6) | (static_cast<unsigned char>(byte) & 0x3fU);
  }
  return value;
}

std::uint16_t named_gid(const VectorFont& face, std::string_view name, std::string_view text) {
  if (auto gid = face.name_to_gid(name)) {
    return *gid;
  }
  // Subsets sometimes retain the unsuffixed name or use Adobe's Unicode
  // convention on only one side of the PDF encoding / CharStrings mapping.
  if (const auto dot = name.find('.'); dot != std::string_view::npos && dot > 0) {
    if (auto gid = face.name_to_gid(name.substr(0, dot))) {
      return *gid;
    }
  }
  const auto cp = single_scalar(text);
  if (!cp || name == ".notdef") {
    return 0;
  }
  if (*cp <= 0xff) {
    const auto alias = (*standard_encoding("WinAnsiEncoding"))[*cp];
    if (alias != name && glyph_name_to_utf8(alias) == text) {
      if (auto gid = face.name_to_gid(alias)) {
        return *gid;
      }
    }
  }
  const unsigned digits = *cp <= 0xffff ? 4 : *cp <= 0xfffff ? 5 : 6;
  std::string alias = digits == 4 ? "uni" : "u";
  for (unsigned i = digits; i > 0; --i) {
    alias += "0123456789ABCDEF"[(*cp >> (4 * (i - 1))) & 15];
  }
  if (auto gid = face.name_to_gid(alias)) {
    return *gid;
  }
  if (digits == 4) {
    alias.erase(1, 2);
    return face.name_to_gid(alias).value_or(0);
  }
  return 0;
}

void reverse_map(DecodedGlyph& glyph, const TrueTypeFont* font) {
  if (font && glyph.utf8.empty() && glyph.gid != 0) {
    if (auto cp = font->gid_to_unicode(glyph.gid)) {
      detail::append_utf8(glyph.utf8, *cp);
    }
  }
  if (glyph.utf8.empty()) {
    glyph.utf8 = "\xef\xbf\xbd";
  }
}

}  // namespace

class FontReader {
public:
  explicit FontReader(const Document& doc)
      : doc_(doc), remaining_(doc.limits().max_decompressed_bytes) {
    font_.limits_ = doc.limits();
  }
  Result<PdfFont> read(const CosDict& dict);

private:
  Result<std::vector<std::byte>> stream_bytes(const cos::CosStream& stream);
  Result<CMap> cmap(CosObject object);
  Result<void> embedded(const CosDict& descriptor);
  Result<void> descriptor(const CosDict& dict);
  Result<void> simple(const CosDict& dict, std::string_view subtype);
  Result<void> composite(const CosDict& dict);
  Result<void> widths(const CosObject& object, bool vertical);

  const Document& doc_;
  std::size_t remaining_;
  PdfFont font_;
  const Standard14Metrics* standard_ = nullptr;
  std::optional<double> missing_width_;
};

Result<std::vector<std::byte>> FontReader::stream_bytes(const cos::CosStream& stream) {
  auto bytes = doc_.decode_stream(stream);
  if (!bytes) {
    return bytes.error();
  }
  if (bytes.value().size() > remaining_) {
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "Font stream budget exceeded"};
  }
  remaining_ -= bytes.value().size();
  return bytes;
}

Result<CMap> FontReader::cmap(CosObject object) {
  // Follow /UseCMap iteratively, then parse from the base out to the leaf.
  std::vector<CosObject> chain;
  std::shared_ptr<const CMap> base;
  for (;;) {
    if (const auto* name = object.as_name()) {
      auto predefined = CMap::predefined(name->value);
      if (!predefined || chain.empty()) {
        return predefined;
      }
      base = std::make_shared<CMap>(std::move(predefined.value()));
      break;
    }
    const auto* stream = object.as_stream();
    if (!stream) {
      return invalid("Expected CMap name or stream");
    }
    if (std::ranges::any_of(chain,
                            [stream](const auto& item) { return item.as_stream() == stream; })) {
      return Error{ErrorCode::CycleDetected, stream->raw_offset, "Cyclic /UseCMap"};
    }
    if (chain.size() >= doc_.limits().max_nesting_depth ||
        chain.size() > doc_.limits().max_indirect_hops) {
      return Error{ErrorCode::NestingDepthExceeded, stream->raw_offset, "Too many /UseCMap levels"};
    }
    chain.push_back(std::move(object));
    const auto* parent = stream->dict.get("UseCMap");
    if (!parent) {
      break;
    }
    auto resolved = doc_.dereference(*parent);
    if (!resolved) {
      return resolved.error();
    }
    object = std::move(resolved.value());
  }

  while (!chain.empty()) {
    const auto& stream = *chain.back().as_stream();
    auto bytes = stream_bytes(stream);
    if (!bytes) {
      return bytes.error();
    }
    std::vector<Diagnostic> diagnostics;
    auto parsed = CMap::parse(bytes.value(), {doc_.parse_mode(), doc_.limits()}, std::move(base),
                              &diagnostics);
    for (auto& warning : diagnostics) {
      doc_.add_diagnostic(std::move(warning));
    }
    if (!parsed) {
      return parsed.error();
    }
    if (const auto* entry = stream.dict.get("WMode")) {
      auto mode = doc_.dereference(*entry);
      if (!mode) {
        return mode.error();
      }
      const auto value = mode.value().as_int();
      if (!value || (*value != 0 && *value != 1)) {
        return invalid("Invalid CMap stream /WMode");
      }
      parsed.value().set_vertical_mode(*value == 1);
    }
    if (chain.size() == 1) {
      return parsed;
    }
    base = std::make_shared<CMap>(std::move(parsed.value()));
    chain.pop_back();
  }
  return invalid("Missing CMap");
}

Result<void> FontReader::embedded(const CosDict& descriptor) {
  const auto* key = descriptor.contains("FontFile")    ? "FontFile"
                    : descriptor.contains("FontFile2") ? "FontFile2"
                                                       : "FontFile3";
  const auto* entry = descriptor.get(key);
  if (!entry) {
    return {};
  }
  auto file = doc_.dereference(*entry);
  if (!file) {
    return file.error();
  }
  const auto* stream = file.value().as_stream();
  if (!stream) {
    return invalid("Expected embedded font stream");
  }
  auto params = fields(doc_, stream->dict, {"Subtype", "Length1", "Length2", "Length3"});
  if (!params) {
    return params.error();
  }
  const auto subtype = params.value().get_name("Subtype");
  const bool type1 = descriptor.contains("FontFile");
  const bool sfnt = descriptor.contains("FontFile2") || subtype == "OpenType";
  if (!type1 && !sfnt && subtype != "Type1C" && subtype != "CIDFontType0C") {
    return {};  // Other FontFile3 formats may still supply PDF metrics.
  }
  auto bytes = stream_bytes(*stream);
  if (!bytes) {
    return bytes.error();
  }
  auto& metrics = font_.metrics_;
  // Parse SFNT metrics and CFF outlines from one immutable allocation. The
  // metrics parser reads a span, while CFF keeps the owner for lazy INDEX views.
  const auto storage = std::make_shared<const std::vector<std::byte>>(std::move(bytes.value()));
  std::span<const std::byte> data = *storage;
  if (sfnt) {
    auto tables = sfnt_directory(data, doc_.limits());
    if (!tables) {
      return tables.error();
    }
    const auto cff = tables.value().find("CFF ");
    // OpenType can contribute a Unicode cmap and hmtx even for CFF outlines.
    auto parsed = TrueTypeFont::parse(data, doc_.limits());
    if (parsed) {
      const auto& tt = parsed.value();
      metrics.ascent_em = static_cast<double>(tt.ascent()) / tt.units_per_em();
      metrics.descent_em = static_cast<double>(tt.descent()) / tt.units_per_em();
      metrics.is_bold |= tt.is_bold();
      metrics.is_italic |= tt.is_italic();
      metrics.truetype = std::make_shared<TrueTypeFont>(std::move(parsed.value()));
    } else if (cff == tables.value().end() ||
               parsed.error().code == ErrorCode::ContainerLimitExceeded) {
      return parsed.error();
    }
    if (cff == tables.value().end()) {
      return {};
    }
    data = cff->second;
  }
  const auto length = [&](std::string_view name) -> std::size_t {
    const auto n = params.value().get_int(name).value_or(0);
    return std::in_range<std::size_t>(n) ? static_cast<std::size_t>(n) : 0;
  };
  auto face = type1 ? VectorFont::parse_type1(data, doc_.limits(), length("Length1"),
                                              length("Length2"), length("Length3"))
                    : VectorFont::parse_cff(storage, data, doc_.limits());
  if (!face) {
    return face.error();
  }
  metrics.vector_font = std::move(face).value();
  metrics.font_matrix = metrics.vector_font->font_matrix();
  return {};
}

Result<void> FontReader::descriptor(const CosDict& dict) {
  const auto* entry = dict.get("FontDescriptor");
  if (!entry) {
    return {};
  }
  if (!entry->as_dict()) {
    return invalid("Expected /FontDescriptor dictionary");
  }
  auto resolved = fields(doc_, *entry->as_dict(),
                         {"Flags", "Ascent", "Descent", "FontBBox", "CapHeight", "XHeight",
                          "MissingWidth", "FontWeight", "ItalicAngle"});
  if (!resolved) {
    return resolved.error();
  }
  const auto& desc = resolved.value();
  auto& metrics = font_.metrics_;
  if (auto result = embedded(*entry->as_dict()); !result) {
    const auto& error = result.error();
    if (doc_.parse_mode() == ParseMode::Strict ||
        error.code == ErrorCode::DecompressionLimitExceeded ||
        error.code == ErrorCode::ContainerLimitExceeded ||
        error.code == ErrorCode::StringLimitExceeded ||
        error.code == ErrorCode::NestingDepthExceeded || error.code == ErrorCode::CycleDetected) {
      return error;
    }
    doc_.add_diagnostic({error.offset, "Ignoring invalid embedded font: " + error.message});
  }

  for (const auto key :
       {"Ascent", "Descent", "CapHeight", "XHeight", "MissingWidth", "FontWeight", "ItalicAngle"}) {
    if (const auto* item = desc.get(key)) {
      const auto value = item->as_number();
      if (!value || !std::isfinite(*value)) {
        return invalid("Invalid numeric font descriptor entry");
      }
    }
  }
  // A PDF descriptor can override hhea, but some producers write zeroes
  // even for a face with a usable program or a perfectly good FontBBox.
  const double tt_top = metrics.truetype ? metrics.ascent_em : 0;
  const double tt_bottom = metrics.truetype ? metrics.descent_em : 0;
  const auto ascent = number(desc, "Ascent");
  const auto descent = number(desc, "Descent");
  double top = ascent.value_or(0) / 1000;
  double bottom = descent.value_or(0) / 1000;
  if (top > 0 && bottom >= top) {
    bottom = -bottom;
  }
  if (!ascent || !descent || top <= 0 || top - bottom < .05) {
    double box_top = 0, box_bottom = 0;
    if (const auto* box = desc.get("FontBBox")) {
      auto bounds = numbers<4>(doc_, *box);
      if (bounds) {
        const auto& values = bounds.value();
        const double height = values[3] - values[1];
        if (height > 0 && height <= 5000) {
          box_top = values[3] / 1000;
          box_bottom = values[1] / 1000;
        }
      } else if (bounds.error().code != ErrorCode::SyntaxError) {
        return bounds.error();
      }
    }
    const double cap = number(desc, "CapHeight").value_or(0) / 1000;
    const double x = number(desc, "XHeight").value_or(0) / 1000;
    if (ascent && top <= 0 && bottom < 0 && top > bottom) {
      // Keep a usable descender when only the ascender is broken.
      top = tt_top > 0 ? tt_top : box_top > 0 ? box_top : cap > 0 ? cap : .8;
    } else if (tt_top > tt_bottom) {
      top = tt_top;
      bottom = tt_bottom;
    } else if (box_top > box_bottom) {
      top = box_top;
      bottom = box_bottom;
    } else {
      top = cap > 0 ? cap : x > 0 ? x * 1.4 : .8;
      bottom = -.2;
    }
  }
  metrics.ascent_em = top;
  metrics.descent_em = bottom;
  missing_width_ = number(desc, "MissingWidth");
  const auto flags = desc.get_int("Flags").value_or(0);
  metrics.is_monospace |= (flags & 1) != 0;
  metrics.is_serif |= (flags & 2) != 0;
  metrics.is_bold |= (flags & 0x40000) != 0 || number(desc, "FontWeight").value_or(0) >= 700;
  metrics.is_italic |= (flags & 64) != 0 || number(desc, "ItalicAngle").value_or(0) != 0;
  return {};
}

Result<void> FontReader::simple(const CosDict& dict, std::string_view subtype) {
  auto& metrics = font_.metrics_;
  const bool type3 = subtype == "Type3";
  if (type3) {
    if (const auto* matrix = dict.get("FontMatrix")) {
      auto values = numbers<6>(doc_, *matrix);
      if (!values) {
        return values.error();
      }
      const auto& [a, b, c, d, e, f] = values.value();
      metrics.font_matrix = {a, b, c, d, e, f};
    }
    if (const auto* box = dict.get("FontBBox")) {
      auto values = numbers<4>(doc_, *box);
      if (!values) {
        return values.error();
      }
      const auto& [x0, y0, x1, y1] = values.value();
      const auto bounds = metrics.font_matrix.transform_rect({x0, y0, x1, y1});
      if (!std::isfinite(bounds.y1) || !std::isfinite(bounds.y0)) {
        return invalid("Invalid transformed Type 3 bounds");
      }
      if (bounds.height() > 0) {
        metrics.ascent_em = bounds.y1;
        metrics.descent_em = bounds.y0;
        font_.type3_boxes_.resize(256, Rect{0, y0, 0, y1});
      }
    }
  }
  if (auto status = descriptor(dict); !status) {
    return status.error();
  }

  std::string_view builtin = "StandardEncoding";
  if (standard_ && standard_->name == "Symbol") {
    builtin = "SymbolEncoding";
  } else if (standard_ && standard_->name == "ZapfDingbats") {
    builtin = "ZapfDingbatsEncoding";
  }
  const auto* entry = dict.get("Encoding");
  const auto* tt = metrics.truetype.get();
  const auto* face = metrics.vector_font.get();
  const bool embedded_encoding =
      (tt || face) && (!entry || entry->is_null() ||
                       (entry->as_dict() && !entry->as_dict()->contains("BaseEncoding")));
  auto encoding = resolve_encoding(entry ? *entry : CosObject{}, builtin, &doc_);
  if (!encoding) {
    return encoding.error();
  }

  std::array<std::optional<double>, 256> advances{};
  const auto* widths_object = dict.get("Widths");
  if (widths_object) {
    const auto* list = widths_object->as_array();
    const auto first = dict.get_int("FirstChar");
    const auto last = dict.get_int("LastChar");
    if (!list || !first || !last || *first < 0 || *last < *first || *last > 255 ||
        list->elements.size() != static_cast<std::size_t>(*last - *first + 1)) {
      return invalid("Inconsistent /FirstChar, /LastChar and /Widths");
    }
    if (list->elements.size() > doc_.limits().max_container_elements) {
      return excessive("Excessive /Widths");
    }
    auto index = static_cast<std::size_t>(*first);
    for (const auto& item : list->elements) {
      auto value = font_number(doc_, item);
      if (!value) {
        return value.error();
      }
      advances[index++] = value.value();
    }
  }

  // Precompute the 256 slots. PDF widths and glyph selection are independent
  // of the extraction text, which can be a multi-scalar /ToUnicode result.
  const auto& table = encoding.value();
  // Only Type 3 uses its font matrix for PDF /Widths. A Type 1 /FontMatrix
  // transforms the outline, while the PDF widths remain in thousandths of an em.
  const double width_scale = type3 ? metrics.font_matrix.a : .001;
  font_.simple_.resize(256);
  for (std::uint32_t code = 0; code < 256; ++code) {
    auto& glyph = font_.simple_[code];
    glyph.char_code = glyph.cid = code;
    glyph.is_space = code == 32;
    if (font_.to_unicode_) {
      glyph.utf8 = font_.to_unicode_->lookup_unicode(code, 1);
    }
    const auto byte = static_cast<std::uint8_t>(code);
    std::string_view name = table.names[code];
    std::string encoded;
    if (!embedded_encoding || table.differences[code]) {
      encoded = table.utf8(byte);
    } else if (face) {
      name = face->builtin_encoding(byte);
      encoded = glyph_name_to_utf8(name);
    }
    if (face) {
      if (encoded.empty() && glyph.utf8.empty()) {
        encoded = type1_math_utf8(name);
      }
      glyph.gid = named_gid(*face, name, encoded.empty() ? glyph.utf8 : encoded);
    }
    if (tt && !glyph.gid) {
      if (auto cp = single_scalar(encoded)) {
        glyph.gid = tt->unicode_to_gid(*cp);
      }
      if (!glyph.gid) {
        if (const auto cp = tt->byte_to_unicode(byte)) {
          glyph.gid = tt->unicode_to_gid(*cp);
          if (encoded.empty()) {
            detail::append_utf8(encoded, *cp);
          }
        }
      }
      if (!glyph.gid) {
        if (auto cp = single_scalar(glyph.utf8)) {
          glyph.gid = tt->unicode_to_gid(*cp);
        }
      }
    } else if (!face) {
      glyph.gid = code;
    }
    if (glyph.utf8.empty()) {
      glyph.utf8 = std::move(encoded);
    }
    reverse_map(glyph, tt);

    if (!font_.type3_boxes_.empty()) {
      font_.type3_boxes_[code].x1 = advances[code].value_or(missing_width_.value_or(0));
    }
    if (advances[code]) {
      glyph.width_em = *advances[code] * width_scale;
    } else if (widths_object) {
      glyph.width_em = missing_width_.value_or(0) * width_scale;
    } else if (tt && (glyph.gid || !missing_width_)) {
      glyph.width_em = tt->advance_width_1000(glyph.gid) / 1000;
    } else if (standard_) {
      const auto width = standard_->width(name.substr(0, name.find('.')));
      glyph.width_em = (width ? width : missing_width_.value_or(0)) / 1000.0;
    } else {
      glyph.width_em = missing_width_.value_or(0) * width_scale;
    }
    if (!std::isfinite(glyph.width_em)) {
      return invalid("Invalid transformed font width");
    }
  }
  font_.to_unicode_.reset();
  metrics.space_width_em = font_.simple_[32].width_em;
  return {};
}

Result<void> FontReader::widths(const CosObject& object, bool vertical) {
  return doc::detail::read_cid_widths(doc_, object, vertical,
                                      vertical ? font_.vertical_ : font_.horizontal_);
}

Result<void> FontReader::composite(const CosDict& dict) {
  const auto* entry = dict.get("Encoding");
  const auto* descendants = dict.get("DescendantFonts");
  if (!entry || !descendants || !descendants->as_array() ||
      descendants->as_array()->elements.size() != 1) {
    return invalid("Expected Type 0 /Encoding and one /DescendantFonts entry");
  }
  auto encoding = cmap(*entry);
  if (!encoding) {
    return encoding.error();
  }
  font_.encoding_ = std::move(encoding.value());
  font_.identity_h_ = dict.get_name("Encoding") == "Identity-H";
  auto& metrics = font_.metrics_;
  metrics.vertical_mode = font_.encoding_->vertical_mode();
  auto child = doc_.dereference(descendants->as_array()->elements.front());
  if (!child) {
    return child.error();
  }
  if (!child.value().as_dict()) {
    return invalid("Expected CIDFont dictionary");
  }
  auto resolved =
      fields(doc_, *child.value().as_dict(),
             {"Subtype", "BaseFont", "FontDescriptor", "DW", "DW2", "W", "W2", "CIDToGIDMap"});
  if (!resolved) {
    return resolved.error();
  }
  const auto& cid = resolved.value();
  const auto subtype = cid.get_name("Subtype");
  if (subtype != "CIDFontType0" && subtype != "CIDFontType2") {
    return invalid("Invalid CIDFont subtype");
  }
  if (metrics.base_font.empty()) {
    metrics.base_font = cid.get_name("BaseFont").value_or("");
  }
  if (auto status = descriptor(cid); !status) {
    return status;
  }
  if (const auto* dw = cid.get("DW")) {
    const auto width = dw->as_number();
    if (!width || !std::isfinite(*width)) {
      return invalid("Invalid CIDFont /DW");
    }
    font_.default_width_ = *width / 1000;
  }
  if (const auto* dw2 = cid.get("DW2")) {
    auto values = numbers<2>(doc_, *dw2);
    if (!values) {
      return values.error();
    }
    font_.default_origin_y_ = values.value()[0] / 1000;
    font_.default_vy_ = values.value()[1] / 1000;
  }
  for (const bool vertical : {false, true}) {
    if (const auto* array = cid.get(vertical ? "W2" : "W")) {
      if (auto status = widths(*array, vertical); !status) {
        return status;
      }
    }
  }
  if (const auto* map = cid.get("CIDToGIDMap")) {
    if (const auto* stream = map->as_stream()) {
      auto bytes = stream_bytes(*stream);
      if (!bytes) {
        return bytes.error();
      }
      if (bytes.value().size() % 2 != 0 || bytes.value().size() > 2 * 65536) {
        return invalid("Invalid /CIDToGIDMap length");
      }
      font_.cid_to_gid_ = std::move(bytes.value());
    } else if (cid.get_name("CIDToGIDMap") != "Identity") {
      return invalid("Expected /Identity or /CIDToGIDMap stream");
    } else {
      font_.identity_gid_ = true;
    }
  }
  const auto space =
      font_.encoding_->lookup_cid(32, 1).value_or(font_.encoding_->lookup_cid(32, 2).value_or(32));
  if (metrics.vertical_mode) {
    const auto* range = PdfFont::find(font_.vertical_, space);
    metrics.space_width_em = std::abs(range ? range->advance : font_.default_vy_);
  } else {
    metrics.space_width_em = font_.cid_width(space);
  }
  return {};
}

Result<PdfFont> FontReader::read(const CosDict& dict) {
  auto resolved =
      fields(doc_, dict,
             {"Subtype", "BaseFont", "ToUnicode", "Encoding", "FontDescriptor", "Widths",
              "FirstChar", "LastChar", "DescendantFonts", "FontMatrix", "FontBBox"});
  if (!resolved) {
    return resolved.error();
  }
  const auto& root = resolved.value();
  const auto subtype = root.get_name("Subtype").value_or("");
  if (subtype != "Type0" && subtype != "Type1" && subtype != "MMType1" && subtype != "TrueType" &&
      subtype != "Type3") {
    return invalid("Unsupported or missing font /Subtype");
  }
  auto& metrics = font_.metrics_;
  metrics.base_font = root.get_name("BaseFont").value_or("");
  font_.type3_ = subtype == "Type3";
  if (subtype != "Type0" && subtype != "Type3") {
    standard_ = standard14_metrics(metrics.base_font);
    if (standard_) {
      metrics.ascent_em = standard_->ascent / 1000.0;
      metrics.descent_em = standard_->descent / 1000.0;
      metrics.is_bold = standard_->is_bold;
      metrics.is_italic = standard_->is_italic;
      metrics.is_monospace = (standard_->flags & 1) != 0;
      metrics.is_serif = (standard_->flags & 2) != 0;
    }
  }
  if (const auto* entry = root.get("ToUnicode")) {
    auto mapping = cmap(*entry);
    if (!mapping) {
      const auto& error = mapping.error();
      if (doc_.parse_mode() == ParseMode::Strict ||
          (error.code != ErrorCode::SyntaxError && error.code != ErrorCode::NotFound &&
           error.code != ErrorCode::UnexpectedEof && error.code != ErrorCode::LexError)) {
        return error;
      }
      doc_.add_diagnostic({error.offset, "Ignoring invalid /ToUnicode: " + error.message});
    } else {
      font_.to_unicode_ = std::move(mapping.value());
    }
  }
  auto status = subtype == "Type0" ? composite(root) : simple(root, subtype);
  if (!status) {
    return status.error();
  }
  // A Type 0 font may inherit its name from the descendant CIDFont.
  const auto name = core::normalized_font_name(metrics.base_font);
  const auto has = [&](std::string_view part) { return name.find(part) != name.npos; };
  metrics.is_bold |= has("bold");
  metrics.is_italic |= has("italic") || has("oblique");
  metrics.is_monospace |= has("mono") || has("courier") || has("consolas") ||
                          (metrics.truetype && metrics.truetype->is_fixed_pitch());
  metrics.is_serif |= (has("serif") && !has("sans")) || has("times") || has("georgia") ||
                      has("cambria") || has("mincho") || has("simsun") || has("song");
  font_.stream_bytes_ = doc_.limits().max_decompressed_bytes - remaining_;
  return std::move(font_);
}

Result<PdfFont> PdfFont::parse(const Document& document, const CosDict& font) {
  return FontReader(document).read(font);
}

const PdfFont::WidthRange* PdfFont::find(const Widths& ranges, std::uint32_t cid) noexcept {
  const auto it = std::ranges::lower_bound(ranges, cid, {}, &WidthRange::last);
  return it != ranges.end() && it->first <= cid ? &*it : nullptr;
}

double PdfFont::cid_width(std::uint32_t cid) const noexcept {
  const auto* range = find(horizontal_, cid);
  return range ? range->advance : default_width_;
}

Point PdfFont::vertical_origin_em(std::uint32_t cid) const noexcept {
  const auto* range = find(vertical_, cid);
  return range ? range->origin : Point{cid_width(cid) / 2, default_origin_y_};
}

DecodedGlyph PdfFont::composite_glyph(CMapCode code) const {
  DecodedGlyph glyph;
  glyph.byte_length = code.length;
  glyph.char_code = code.value;
  glyph.is_space = code.length == 1 && code.value == 32;
  if (code.valid) {
    glyph.cid = encoding_->lookup_cid(code.value, code.length).value_or(0);
    if (to_unicode_) {
      glyph.utf8 = to_unicode_->lookup_unicode(code.value, code.length);
    }
    if (glyph.utf8.empty()) {
      glyph.utf8 = encoding_->lookup_unicode(code.value, code.length);
    }
    if (cid_to_gid_) {
      const auto& bytes = *cid_to_gid_;
      if (glyph.cid < bytes.size() / 2) {
        const auto pos = static_cast<std::size_t>(glyph.cid) * 2;
        glyph.gid =
            std::to_integer<unsigned>(bytes[pos]) * 256 + std::to_integer<unsigned>(bytes[pos + 1]);
      }
    } else if (metrics_.vector_font && !identity_gid_) {
      glyph.gid = metrics_.vector_font->cid_to_gid(glyph.cid);
    } else {
      glyph.gid = glyph.cid;
    }
  }
  reverse_map(glyph, metrics_.truetype.get());
  glyph.width_em = cid_width(glyph.cid);
  if (metrics_.vertical_mode) {
    const auto* range = find(vertical_, glyph.cid);
    glyph.vy_em = range ? range->advance : default_vy_;
  }
  return glyph;
}

Result<std::vector<DecodedGlyph>> PdfFont::decode_string_checked(std::string_view raw) const {
  if (raw.size() > limits_.max_string_bytes) {
    return Error{ErrorCode::StringLimitExceeded, 0, "Font input exceeds string limit"};
  }
  std::vector<DecodedGlyph> result;
  std::size_t remaining = limits_.max_decompressed_bytes;
  while (!raw.empty()) {
    if (result.size() >= limits_.max_container_elements) {
      return excessive("Too many decoded glyphs");
    }
    DecodedGlyph glyph;
    if (encoding_) {
      const auto code = encoding_->read_code(raw);
      glyph = composite_glyph(code);
      raw.remove_prefix(code.length);
    } else {
      glyph = simple_[static_cast<unsigned char>(raw.front())];
      raw.remove_prefix(1);
    }
    if (glyph.utf8.size() > remaining) {
      return Error{ErrorCode::DecompressionLimitExceeded, 0,
                   "Decoded font text exceeds byte limit"};
    }
    remaining -= glyph.utf8.size();
    result.push_back(std::move(glyph));
  }
  return result;
}

std::vector<DecodedGlyph> PdfFont::decode_string(std::string_view raw) const {
  auto decoded = decode_string_checked(raw);
  return decoded ? std::move(decoded.value()) : std::vector<DecodedGlyph>{};
}

void FontCache::clear() noexcept {
  indirect_.clear();
  direct_.clear();
  bytes_ = 0;
}

bool FontCache::admit(const PdfFont& font) {
  const auto tables =
      sizeof(font) + font.metrics_.base_font.size() +
      font.simple_.capacity() * sizeof(DecodedGlyph) + font.type3_boxes_.capacity() * sizeof(Rect) +
      (font.horizontal_.capacity() + font.vertical_.capacity()) * sizeof(PdfFont::WidthRange);
  if (tables > budget_ || font.stream_bytes_ > budget_ - tables) {
    return false;
  }
  const auto charge = tables + font.stream_bytes_;
  // Start a new batch on pressure, so a newly encountered font can be reused
  // throughout the page even when the preceding pages filled the cache.
  if (size() >= 1024 || charge > budget_ - bytes_) {
    clear();
  }
  bytes_ += charge;
  return true;
}

Result<FontCache::Font> FontCache::get(cos::CosRef ref) {
  if (auto it = indirect_.find(ref); it != indirect_.end()) {
    return it->second;
  }
  auto value = document_.dereference(CosObject(ref));
  if (!value) {
    return value.error();
  }
  const auto* dict = value.value().as_dict();
  if (!dict) {
    return invalid("Expected indirect font dictionary");
  }
  auto parsed = PdfFont::parse(document_, *dict);
  if (!parsed) {
    return parsed.error();
  }
  Font font = std::make_shared<PdfFont>(std::move(parsed.value()));
  if (admit(*font)) {
    indirect_.emplace(ref, font);
  }
  return font;
}

Result<FontCache::Font> FontCache::get(const CosDict& resources, std::string_view key) {
  const auto* fonts = resources.get("Font");
  if (!fonts) {
    return Error{ErrorCode::NotFound, 0, "Missing /Font resources"};
  }
  auto resolved = document_.dereference(*fonts);
  if (!resolved) {
    return resolved.error();
  }
  const auto* dict = resolved.value().as_dict();
  const auto* entry = dict ? dict->get(key) : nullptr;
  if (!entry) {
    return Error{ErrorCode::NotFound, 0, "Unknown font resource"};
  }
  return get_object(*entry);
}

Result<FontCache::Font> FontCache::get_object(const CosObject& entry) {
  if (auto ref = entry.as_ref()) {
    return get(*ref);
  }
  // Retain ownership so a transient Form dictionary's address cannot be
  // recycled and cause a false hit when the same resource key is reused.
  const auto* direct = std::get_if<std::shared_ptr<CosDict>>(&entry.storage());
  if (!direct || !*direct) {
    return invalid("Expected direct font dictionary");
  }
  if (auto it = direct_.find(*direct); it != direct_.end()) {
    return it->second;
  }
  auto parsed = PdfFont::parse(document_, **direct);
  if (!parsed) {
    return parsed.error();
  }
  Font font = std::make_shared<PdfFont>(std::move(parsed.value()));
  if (admit(*font)) {
    direct_.emplace(*direct, font);
  }
  return font;
}

}  // namespace vellum::content
