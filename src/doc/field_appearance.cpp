#include "field_appearance.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <span>
#include <utility>

#include "appearance_encoding.hpp"
#include "cid_widths.hpp"
#include "doc_util.hpp"
#include "page_tree.hpp"
#include "truetype_subset.hpp"
#include "utf8.hpp"
#include "vellum/core/standard14.hpp"
#include "vellum/cos/lexer.hpp"
#include "vellum/cos/serializer.hpp"
#include "vellum/doc/cmap.hpp"

namespace vellum::doc::detail {

using cos::CosDict;
using cos::CosObject;
using cos::format_pdf_real;

std::optional<std::array<double, 3>> appearance_rgb(std::span<const double> components) {
  if (components.size() == 1) {
    return std::array{components[0], components[0], components[0]};
  }
  if (components.size() == 3) {
    return std::array{components[0], components[1], components[2]};
  }
  if (components.size() == 4) {
    const auto channel = [&](double c) { return std::max(0., 1 - c - components[3]); };
    return std::array{channel(components[0]), channel(components[1]), channel(components[2])};
  }
  return std::nullopt;
}

// /DA is a content fragment, not a PDF text string. Only carry recognized
// text settings into a new appearance, never splice untrusted operators.
Result<AppearanceStyle> read_appearance_style(const Document& doc, const CosDict& attrs,
                                              const CosDict& widget) {
  auto da = lookup(doc, widget.contains("DA") ? widget : attrs, "DA");
  auto q = lookup(doc, widget.contains("Q") ? widget : attrs, "Q");
  if (!da || !q) {
    return !da ? da.error() : q.error();
  }
  AppearanceStyle style;
  style.alignment = q.value().as_int().value_or(0);
  const auto* str = da.value().as_string();
  if (!str) {
    return style;
  }
  cos::Lexer lexer(ByteReader::from_string_view(str->bytes), {doc.parse_mode(), doc.limits()});
  std::array<double, 4> args{};
  std::size_t count = 0;
  std::string name;
  for (std::size_t i = 0; i < doc.limits().max_content_ops; ++i) {
    auto result = lexer.next_token();
    if (!result) {
      return result.error();
    }
    auto& token = result.value();
    if (token.kind == cos::TokenKind::Eof) {
      return style;
    }
    if (token.kind == cos::TokenKind::Name) {
      name = std::move(token.text);
      count = 0;
      continue;
    }
    if (token.kind == cos::TokenKind::Integer || token.kind == cos::TokenKind::Real) {
      if (count < args.size()) {
        args[count] = token.kind == cos::TokenKind::Integer ? static_cast<double>(token.int_value)
                                                            : token.real_value;
      }
      ++count;
      continue;
    }
    if (token.kind == cos::TokenKind::Keyword) {
      if (token.text == "Tf" && !name.empty() && count == 1) {
        style.font = std::move(name);
        style.size = std::abs(args[0]);
      } else if ((token.text == "rg" && count == 3) || (token.text == "g" && count == 1) ||
                 (token.text == "k" && count == 4)) {
        style.color.clear();
        for (std::size_t j = 0; j < count; ++j) {
          args[j] = std::clamp(args[j], 0.0, 1.0);
          style.color += format_pdf_real(args[j]) + " ";
        }
        style.color += token.text;
        style.rgb = appearance_rgb(std::span(args).first(count));
      }
    }
    name.clear();
    count = 0;
  }
  return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many /DA tokens"};
}

namespace {

Result<void> read_identity_font(const Document& doc, const CosDict& font, EmbeddedFont& face) {
  // Keep local file paths out of the PDF. The original /ToUnicode and /W
  // carry everything needed to reflow the retained characters after reload.
  auto mapping = lookup(doc, font, "ToUnicode");
  auto descendants = lookup(doc, font, "DescendantFonts");
  if (!mapping || !descendants) {
    return !mapping ? mapping.error() : descendants.error();
  }
  const auto* stream = mapping.value().as_stream();
  const auto* fonts = descendants.value().as_array();
  if (font.get_name("Encoding") != "Identity-H" || !stream || !fonts ||
      fonts->elements.size() != 1) {
    return Error{ErrorCode::NotImplemented, 0,
                 "Choose a font to replace this unsupported text encoding"};
  }
  auto bytes = doc.decode_stream(*stream);
  if (!bytes) {
    return bytes.error();
  }
  auto cmap = CMap::parse(bytes.value(), {doc.parse_mode(), doc.limits()});
  if (!cmap) {
    return cmap.error();
  }
  face.is_composite = true;
  face.unicode_to_code = cmap.value().identity_codes();
  auto descendant = doc.dereference(fonts->elements.front());
  if (!descendant) {
    return descendant.error();
  }
  const auto* cid = descendant.value().as_dict();
  if (!cid) {
    return Error{ErrorCode::SyntaxError, 0, "Expected a CIDFont dictionary"};
  }
  auto descriptor = optional_dict(doc, *cid, "FontDescriptor");
  if (!descriptor) {
    return descriptor.error();
  }
  auto asc = lookup(doc, descriptor.value(), "Ascent");
  auto desc = lookup(doc, descriptor.value(), "Descent");
  if (!asc || !desc) {
    return !asc ? asc.error() : desc.error();
  }
  const auto top = asc.value().as_number(), bottom = desc.value().as_number();
  if (top && bottom && *top > *bottom && std::isfinite(*top - *bottom)) {
    face.ascent_em = *top / 1000;
    face.descent_em = *bottom / 1000;
  }

  auto widths = lookup(doc, *cid, "W");
  auto dw = lookup(doc, *cid, "DW");
  if (!widths || !dw) {
    return !widths ? widths.error() : dw.error();
  }
  struct Range {
    std::uint32_t first, last;
    double advance;
    std::array<double, 2> origin;
  };
  std::vector<Range> ranges;
  if (!widths.value().is_null()) {
    if (auto status = read_cid_widths(doc, widths.value(), false, ranges); !status) {
      return status;
    }
  }
  const double fallback = dw.value().as_number().value_or(1000) / 1000;
  for (const auto& entry : face.unicode_to_code) {
    const auto code = entry.second;
    auto it = std::ranges::lower_bound(ranges, code, {}, &Range::last);
    face.code_width_em[code] = it != ranges.end() && it->first <= code ? it->advance : fallback;
  }
  return {};
}

}  // namespace

Result<EmbeddedFont> read_appearance_font(const Document& doc, const CosObject& resource,
                                          std::string_view name) {
  auto value = doc.dereference(resource);
  if (!value) {
    return value.error();
  }
  const auto* dict = value.value().as_dict();
  if (!dict || !dict->contains("Subtype")) {
    const auto* known = core::standard14_metrics(name);
    return builtin_font(known            ? known->name
                        : name == "Cour" ? "Courier"
                        : name == "TiRo" ? "Times-Roman"
                                         : "Helvetica");
  }
  const auto& font = *dict;
  EmbeddedFont face;
  face.font_resource = resource;
  face.pdf_base_font = font.get_name("BaseFont").value_or(name);
  if (font.get_name("Subtype") == "Type0") {
    if (auto status = read_identity_font(doc, font, face); !status) {
      return status.error();
    }
    return face;
  }
  const auto* standard = core::standard14_metrics(face.pdf_base_font);
  if (auto status = simple_encoding(face, standard, font.get("Encoding"), &doc); !status) {
    return status.error();
  }
  auto widths = lookup(doc, font, "Widths");
  auto first = lookup(doc, font, "FirstChar");
  if (!widths || !first) {
    return !widths ? widths.error() : first.error();
  }
  if (const auto* list = widths.value().as_array()) {
    const auto start = first.value().as_int().value_or(0);
    if (!std::in_range<std::uint8_t>(start) ||
        list->elements.size() > 256 - static_cast<std::size_t>(start)) {
      return Error{ErrorCode::SyntaxError, 0, "Invalid appearance font /Widths"};
    }
    auto index = static_cast<std::uint16_t>(start);
    for (const auto& item : list->elements) {
      auto width = doc.dereference(item);
      if (!width) {
        return width.error();
      }
      face.code_width_em[index++] = width.value().as_number().value_or(500) / 1000;
    }
  }
  return face;
}

namespace {

struct Line {
  std::string_view utf8;
  double width;
};

bool east_asian(std::uint32_t cp) {
  return (cp >= 0x2e80 && cp <= 0x9fff) || (cp >= 0xac00 && cp <= 0xd7af) ||
         (cp >= 0xf900 && cp <= 0xfaff) || (cp >= 0xff01 && cp <= 0xffef) ||
         (cp >= 0x20000 && cp <= 0x323af);
}

Result<std::vector<EmbeddedFont>> widget_fonts(Document& doc, const CosDict& attrs,
                                               std::string_view name, std::string_view text) {
  auto resources = optional_dict(doc, attrs, "DR");
  if (!resources) {
    return resources.error();
  }
  auto fonts = optional_dict(doc, resources.value(), "Font");
  if (!fonts) {
    return fonts.error();
  }
  const auto* entry = fonts.value().get(name);
  const auto resource = entry ? *entry : CosObject{};
  auto resolved = doc.dereference(resource);
  if (!resolved) {
    return resolved.error();
  }
  const auto* dict = resolved.value().as_dict();
  const bool composite = dict && dict->get_name("Subtype") == "Type0";
  const auto base = dict ? dict->get_name("BaseFont").value_or(name) : name;

  std::set<std::uint32_t> required;
  while (!text.empty()) {
    const auto cp = next_scalar(text).value();  // Validated and masked before font selection.
    if (cp != '\n') {
      required.insert(cp);
    }
    if (required.size() >= doc.limits().max_container_elements || required.size() >= 65535) {
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many characters in font subset"};
    }
  }
  std::vector<EmbeddedFont> originals;
  if (!composite) {
    auto font = read_appearance_font(doc, resource, name);
    if (!font) {
      return font.error();
    }
    const auto& face = originals.emplace_back(std::move(font.value()));
    if (std::ranges::all_of(required, [&](auto cp) { return face.unicode_to_code.contains(cp); })) {
      return originals;
    }
  }
  // An arbitrary Type0 /DA need not have an invertible encoding or even
  // /ToUnicode. Bind fresh Identity-H subsets in the appearance's own scope.
  const bool cjk = std::ranges::any_of(required, east_asian);
  auto embedded = embed_system_fonts(doc, base, std::move(required), cjk);
  if (!embedded || !embedded.value().empty()) {
    return embedded;
  }
  // On a host without a usable system font, retain the original mapping
  // whenever possible. /ActualText preserves any still unavailable scalars.
  if (composite) {
    auto original = read_appearance_font(doc, resource, name);
    if (original) {
      originals.push_back(std::move(original.value()));
    } else if (original.error().code != ErrorCode::NotImplemented) {
      return original.error();
    }
  }
  return originals;
}

// Most fields have a single font. Mixed scripts can require a second subset
// on the same line. Measure and paint each scalar with the very same face.
struct TextFaces {
  std::span<const EmbeddedFont> faces;
  std::map<std::uint32_t, std::size_t> alternatives{};

  std::size_t index(std::uint32_t cp) const {
    const auto it = alternatives.find(cp);
    return it == alternatives.end() ? 0 : it->second;
  }

  // Return the longest prefix using one font. All inputs are validated UTF-8.
  std::pair<std::size_t, std::string_view> take_run(std::string_view& tail) const {
    const auto run = tail;
    if (faces.size() == 1 || tail.empty()) {
      tail = {};
      return {0, run};
    }
    const auto first = index(next_scalar(tail).value());
    while (!tail.empty()) {
      auto peek = tail;
      if (index(next_scalar(peek).value()) != first) {
        break;
      }
      tail = peek;
    }
    return {first, run.substr(0, run.size() - tail.size())};
  }
};

// Split the validated Unicode text before encoding. A CID can have a low
// byte of 0x20 or 0x0a without being a space or newline.
Line next_line(const TextFaces& fonts, std::string_view& text, double limit) {
  std::string_view remaining = text;
  std::size_t count = 0;
  double width = 0;
  std::size_t boundary = 0;
  double boundary_width = 0;
  bool previous_cjk = false;
  while (!remaining.empty() && remaining.front() != '\n') {
    const auto cp = next_scalar(remaining).value();
    const bool cjk = east_asian(cp);
    if (cp == ' ' || cjk || previous_cjk) {
      boundary = count;
      boundary_width = width;
    }
    const auto end = text.size() - remaining.size();
    const double advance = fonts.faces[fonts.index(cp)].width_em(text.substr(count, end - count));
    // Always consume one character, even when wider than the box.
    if (count && width + advance > limit) {
      if (boundary) {
        width = boundary_width;
        count = boundary;
      }
      break;
    }
    width += advance;
    count = end;
    previous_cjk = cjk;
  }
  const auto line = text.substr(0, count);
  text.remove_prefix(count);
  if (!text.empty() && (text.front() == '\n' || text.front() == ' ')) {
    text.remove_prefix(1);
  }
  return {line, width};
}

constexpr std::uint32_t multiline_flag = 1U << 12;
constexpr std::uint32_t password_flag = 1U << 13;

Result<std::string> display_text(std::string_view input, bool multiline, bool password) {
  std::string text;
  while (!input.empty()) {
    auto scalar = next_scalar(input);
    if (!scalar) {
      return scalar.error();
    }
    auto cp = scalar.value();
    if (password) {
      cp = '*';
    } else if (cp == '\r' || cp == '\n') {
      if (cp == '\r' && input.starts_with('\n')) {
        input.remove_prefix(1);
      }
      if (multiline) {
        text += '\n';
        continue;
      }
      cp = ' ';
    } else if (cp == '\t') {
      cp = ' ';
    }
    append_utf8(text, cp);
  }
  return text;
}

Result<void> draw_text(const Document& doc, const AppearanceStyle& settings,
                       std::span<const EmbeddedFont> faces, std::string_view text,
                       std::string_view value, double w, double h, CosDict& resources,
                       std::string& operators, bool multiline, bool password) {
  TextFaces fonts{faces};
  CosDict bindings;
  const auto font_name = [&](std::size_t i) {
    return i ? settings.font + "_" + std::to_string(i) : settings.font;
  };
  double ascent = faces.front().ascent_em, descent = faces.front().descent_em;
  for (std::size_t i = 0; i < faces.size(); ++i) {
    bindings.set(font_name(i), faces[i].font_resource);
    if (i) {
      ascent = std::max(ascent, faces[i].ascent_em);
      descent = std::min(descent, faces[i].descent_em);
      for (const auto& [cp, code] : faces[i].unicode_to_code) fonts.alternatives.emplace(cp, i);
    }
  }
  resources.set("Font", CosObject::make_dict(std::move(bindings)));

  bool replacement = false;
  auto input = text;
  while (!input.empty()) {
    const auto cp = next_scalar(input).value();
    if (cp != '\n' && !faces[fonts.index(cp)].unicode_to_code.contains(cp)) {
      if (settings.text_box && faces.front().is_composite) {
        return Error{ErrorCode::NotImplemented, 0,
                     "Reselect a system font to add characters missing from this subset"};
      }
      replacement = true;
      break;
    }
  }
  if (replacement && !password) {
    // Preserve access to Unicode outside the font's encoding without adding
    // hidden text operators or treating UTF-8 bytes as PDF character codes.
    auto encoded = encode_text(value, doc.limits().max_string_bytes);
    if (!encoded) {
      return encoded.error();
    }
    operators += "/Span << /ActualText " + cos::serialize_object(encoded.value()) + " >> BDC\n";
  }
  double pad = settings.fit_label ? 0 : std::min({2.0, 0.1 * w, 0.1 * h});
  if (settings.text_box) {
    // Give FreeText a comfortable inset without wrapping a label that fits.
    pad = std::min({8., .45 * settings.size, .1 * w, .2 * h});
    if (text.find('\n') == std::string::npos) {
      auto line = text;
      const double width = next_line(fonts, line, std::numeric_limits<double>::infinity()).width;
      const double spare = w - width * settings.size;
      if (spare >= 0) {
        pad = std::min(pad, spare * .49);
      }
    }
  }
  const double usable = w - pad * 2;
  double size = settings.size;
  if (size == 0) {
    size = (h - 2 * pad) / std::max(.01, ascent - descent);
    if (!settings.fit_label)
      size = std::min(12.0, size);
    if (!multiline) {
      auto line = text;
      const auto width = next_line(fonts, line, std::numeric_limits<double>::infinity()).width;
      if (width > 0) {
        size = std::min(size, usable / width);
      }
    }
  }
  operators += "BT " + cos::serialize_name(settings.font) + " " + format_pdf_real(size) + " Tf " +
               settings.color + "\n";
  double y = multiline ? h - pad - ascent * size : (h - (ascent + descent) * size) / 2;
  auto rest = std::string_view(text);
  std::size_t lines = 0, active = 0, runs = 0;
  while (!rest.empty()) {
    if (++lines > doc.limits().max_content_ops / 2) {
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many lines in appearance"};
    }
    const auto line =
        next_line(fonts, rest, multiline ? usable / size : std::numeric_limits<double>::infinity());
    if (settings.text_box && lines == 1 && rest.empty() && h <= 3 * size) {
      y = (h - (ascent + descent) * size) / 2;
    }
    const double width = size * line.width;
    const double x = settings.alignment == 1   ? (w - width) / 2
                     : settings.alignment == 2 ? w - pad - width
                                               : pad;
    operators += "1 0 0 1 " + format_pdf_real(x) + " " + format_pdf_real(y) + " Tm ";
    auto tail = line.utf8;
    do {
      if (++runs > doc.limits().max_content_ops / 2) {
        return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many font runs in appearance"};
      }
      const auto [index, run] = fonts.take_run(tail);
      if (active != index) {
        active = index;
        operators += cos::serialize_name(font_name(index)) + " " + format_pdf_real(size) + " Tf ";
      }
      const auto& face = faces[active];
      operators += cos::serialize_string({face.encode_utf8(run), face.is_composite}) + " Tj\n";
      if (operators.size() > doc.limits().max_decompressed_bytes) {
        return Error{ErrorCode::DecompressionLimitExceeded, 0, "Appearance exceeds stream limit"};
      }
    } while (!tail.empty());
    y -= std::max(1.2, ascent - descent) * size;
  }
  operators += "ET\n";
  if (replacement && !password) {
    operators += "EMC\n";
  }
  return {};
}

}  // namespace

Result<void> draw_annotation_text(const Document& doc, const AppearanceStyle& settings,
                                  std::string_view value, double w, double h, CosDict& resources,
                                  std::string& operators) {
  auto text = display_text(value, !settings.fit_label, false);
  if (!text)
    return text.error();
  std::optional<EmbeddedFont> local;
  auto faces = settings.faces;
  if (faces.empty()) {
    auto loaded = read_appearance_font(doc, {}, settings.font);
    if (!loaded)
      return loaded.error();
    local.emplace(std::move(loaded.value()));
    faces = {&*local, 1};
  }
  return draw_text(doc, settings, faces, text.value(), value, w, h, resources, operators,
                   !settings.fit_label, false);
}

Result<CosObject> form_stream(const Document& doc, double w, double h, CosDict resources,
                              std::string_view operators) {
  if (operators.size() > doc.limits().max_decompressed_bytes ||
      !std::in_range<std::int64_t>(operators.size())) {
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "Appearance exceeds stream limit"};
  }
  CosDict form;
  form.set("Type", CosObject::make_name("XObject"));
  form.set("Subtype", CosObject::make_name("Form"));
  form.set("BBox", box_object({0, 0, w, h}));
  form.set("Resources", CosObject::make_dict(std::move(resources)));
  form.set("Length", CosObject::make_int(static_cast<std::int64_t>(operators.size())));
  const auto bytes = std::as_bytes(std::span(operators));
  return CosObject::make_stream({std::move(form), 0, bytes.size(), {bytes.begin(), bytes.end()}});
}

namespace {

std::string button_mark(double w, double h, bool radio) {
  const auto side = std::min(w, h);
  std::string mark = format_pdf_real(side) + " 0 0 " + format_pdf_real(side) + " " +
                     format_pdf_real((w - side) / 2) + " " + format_pdf_real((h - side) / 2) +
                     " cm\n";
  if (radio) {
    // Four cubic quarter circles in a centered unit square.
    mark +=
        "0 g .8 .5 m .8 .6657 .6657 .8 .5 .8 c .3343 .8 .2 .6657 .2 .5 c "
        ".2 .3343 .3343 .2 .5 .2 c .6657 .2 .8 .3343 .8 .5 c f\n";
  } else {
    mark += "0 G .11 w 1 J 1 j .16 .5 m .4 .22 l .84 .8 l S\n";
  }
  return mark;
}

Result<CosObject> store_form(Document& doc, double w, double h, CosDict resources,
                             std::string operators) {
  auto form = form_stream(doc, w, h, std::move(resources), operators);
  if (!form) {
    return form.error();
  }
  auto ref = allocate(doc, std::move(form.value()));
  if (!ref) {
    return ref.error();
  }
  return CosObject(ref.value());
}

}  // namespace

Result<PageBox> appearance_box(const Document& doc, const cos::CosDict& dict,
                               std::string_view key) {
  auto object = lookup(doc, dict, key);
  if (!object) {
    return object.error();
  }
  return read_box(doc, object.value());
}

Result<cos::CosObject> make_appearance(Document& doc, const FormFieldInfo& field,
                                       const cos::CosDict& attributes, const cos::CosDict& widget,
                                       std::string_view display, std::string_view on_state,
                                       WidgetFonts& fonts) {
  auto rect = appearance_box(doc, widget, "Rect");
  if (!rect) {
    return rect.error();
  }
  const double w = rect.value().x1 - rect.value().x0;
  const double h = rect.value().y1 - rect.value().y0;
  if (!std::isfinite(w) || !std::isfinite(h)) {
    return Error{ErrorCode::SyntaxError, 0, "Invalid widget size"};
  }
  if (field.type == FieldType::Checkbox || field.type == FieldType::Radio) {
    auto off = store_form(doc, w, h, {}, "q Q\n");
    auto on = store_form(doc, w, h, {},
                         "q\n" + button_mark(w, h, field.type == FieldType::Radio) + "Q\n");
    if (!off || !on) {
      return !off ? off.error() : on.error();
    }
    CosDict states;
    states.set("Off", std::move(off.value()));
    states.set(std::string(on_state), std::move(on.value()));
    return CosObject::make_dict(std::move(states));
  }
  CosDict resources;
  std::string operators = "q\n/Tx BMC\n";
  auto style = read_appearance_style(doc, attributes, widget);
  if (!style) {
    return style.error();
  }
  const bool multiline = field.type == FieldType::Text && (field.flags & multiline_flag);
  const bool password = field.type == FieldType::Text && (field.flags & password_flag);
  auto text = display_text(display, multiline, password);
  if (!text)
    return text.error();
  if (text.value().find_first_not_of('\n') == std::string::npos) {
    return store_form(doc, w, h, {}, "q\n/Tx BMC\nEMC\nQ\n");
  }
  auto& faces = fonts[style.value().font];
  if (faces.empty()) {
    auto loaded = widget_fonts(doc, attributes, style.value().font, text.value());
    if (!loaded)
      return loaded.error();
    faces = std::move(loaded.value());
    if (faces.empty()) {
      return CosObject{};  // No installed font and no reversible Type0 mapping.
    }
  }
  auto status = draw_text(doc, style.value(), faces, text.value(), display, w, h, resources,
                          operators, multiline, password);
  if (!status) {
    return status.error();
  }
  operators += "EMC\nQ\n";
  return store_form(doc, w, h, std::move(resources), std::move(operators));
}

}  // namespace vellum::doc::detail
