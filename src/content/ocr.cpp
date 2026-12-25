#include "vellum/content/ocr.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <map>

#include "../doc/doc_util.hpp"
#include "../doc/utf8.hpp"
#include "text_position.hpp"
#include "vellum/cos/serializer.hpp"

namespace vellum::content {
namespace {
using namespace cos;
using Obj = CosObject;

template <typename T>
bool decimal(std::string_view s, T& value) {
  auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), value);
  return ec == std::errc{} && end == s.data() + s.size();
}

Result<void> validate(std::string_view text, const SecurityLimits& limits) {
  if (text.size() > limits.max_string_bytes)
    return Error{ErrorCode::StringLimitExceeded, 0, "OCR word exceeds byte limit"};
  if (text.empty())
    return Error{ErrorCode::SyntaxError, 0, "Empty OCR word"};
  while (!text.empty()) {
    auto cp = doc::detail::next_scalar(text);
    if (!cp)
      return cp.error();
    if (cp.value() < 32 || cp.value() == 127)
      return Error{ErrorCode::SyntaxError, 0, "Control character in OCR word"};
  }
  return {};
}

std::string hex(std::uint32_t value, std::size_t digits) {
  std::string out(digits, '0');
  while (digits) {
    out[--digits] = "0123456789ABCDEF"[value & 15U];
    value >>= 4;
  }
  return out;
}

std::string utf16(std::uint32_t cp) {
  if (cp < 0x10000)
    return hex(cp, 4);
  cp -= 0x10000;
  return hex(0xd800 + (cp >> 10), 4) + hex(0xdc00 + (cp & 1023), 4);
}

Result<CosRef> stream(doc::Document& pdf, std::string_view data) {
  if (data.size() > pdf.limits().max_decompressed_bytes)
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "OCR stream exceeds byte limit"};
  auto bytes = std::as_bytes(std::span(data));
  return doc::detail::store_stream(pdf, {}, {bytes.begin(), bytes.end()});
}

// A self-contained Type 3 font uses one metric-only glyph program. Even readers
// ignoring Tr for Type 3 cannot paint a mark. Each code maps to one scalar for
// selection (including surrogate pairs), independent of installed fonts.
Result<CosRef> font(doc::Document& pdf, std::span<const std::uint32_t> scalars) {
  auto glyph = stream(pdf, "1000 0 0 0 1000 1000 d1\n");
  if (!glyph)
    return glyph.error();
  auto number = Obj::make_int;
  auto scale = Obj::make_real(.001);
  auto zero = number(0);
  CosDict resource, procs, encoding;
  resource.set("Type", Obj::make_name("Font"));
  resource.set("Subtype", Obj::make_name("Type3"));
  resource.set("FontMatrix", Obj::make_array({{scale, zero, zero, scale, zero, zero}}));
  resource.set("FontBBox", Obj::make_array({{zero, zero, number(1000), number(1000)}}));
  resource.set("Resources", Obj::make_dict({}));
  resource.set("FirstChar", number(1));
  resource.set("LastChar", number(static_cast<std::int64_t>(scalars.size())));
  CosArray widths, differences;
  differences.elements.push_back(number(1));
  std::string cmap =
      "/CIDInit /ProcSet findresource begin\n12 dict begin\nbegincmap\n"
      "/CIDSystemInfo << /Registry (Adobe) /Ordering (UCS) /Supplement 0 >> def\n"
      "/CMapName /VellumOCR-UCS def\n/CMapType 2 def\n"
      "1 begincodespacerange\n<00> <FF>\nendcodespacerange\n";
  for (std::size_t i = 0; i < scalars.size(); ++i) {
    auto code = hex(static_cast<std::uint32_t>(i + 1), 2);
    widths.elements.push_back(number(1000));
    differences.elements.push_back(Obj::make_name("g" + code));
    procs.set("g" + code, Obj(glyph.value()));
    if (i % 100 == 0)
      cmap += std::to_string(std::min<std::size_t>(100, scalars.size() - i)) + " beginbfchar\n";
    cmap += "<" + code + "> <" + utf16(scalars[i]) + ">\n";
    if (i % 100 == 99 || i + 1 == scalars.size())
      cmap += "endbfchar\n";
  }
  cmap += "endcmap\nCMapName currentdict /CMap defineresource pop\nend\nend\n";
  auto mapping = stream(pdf, cmap);
  if (!mapping)
    return mapping.error();
  encoding.set("Type", Obj::make_name("Encoding"));
  encoding.set("Differences", Obj::make_array(std::move(differences)));
  resource.set("CharProcs", Obj::make_dict(std::move(procs)));
  resource.set("Widths", Obj::make_array(std::move(widths)));
  resource.set("Encoding", Obj::make_dict(std::move(encoding)));
  resource.set("ToUnicode", Obj(mapping.value()));
  return doc::detail::allocate(pdf, Obj::make_dict(std::move(resource)));
}
}  // namespace

Result<OcrPageResult> parse_tesseract_tsv(std::string_view tsv, std::size_t page_index,
                                          double scale, const SecurityLimits& limits) {
  if (tsv.size() > limits.max_decompressed_bytes)
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "OCR TSV exceeds byte limit"};
  if (!(scale > 0) || !std::isfinite(scale))
    return Error{ErrorCode::SyntaxError, 0, "Invalid OCR scale"};
  OcrPageResult result{page_index, {}};
  if (tsv.starts_with("\xef\xbb\xbf"))
    tsv.remove_prefix(3);
  std::size_t row = 0;
  while (!tsv.empty()) {
    auto nl = tsv.find('\n');
    auto line = tsv.substr(0, nl);
    tsv.remove_prefix(nl == tsv.npos ? tsv.size() : nl + 1);
    if (line.ends_with('\r'))
      line.remove_suffix(1);
    if (line.empty())
      continue;
    ++row;
    Error bad{ErrorCode::SyntaxError, row, "Invalid Tesseract TSV row"};
    if (row == 1) {
      if (line !=
          "level\tpage_num\tblock_num\tpar_num\tline_num\tword_"
          "num\tleft\ttop\twidth\theight\tconf\ttext")
        return bad;
      continue;
    }
    std::array<std::uint32_t, 10> fields{};
    for (auto& value : fields) {
      auto tab = line.find('\t');
      if (tab == line.npos || !decimal(line.substr(0, tab), value))
        return bad;
      line.remove_prefix(tab + 1);
    }
    auto tab = line.find('\t');
    double confidence = 0;
    if (tab == line.npos || !decimal(line.substr(0, tab), confidence) ||
        !std::isfinite(confidence) || confidence < -1 || confidence > 100 || fields[0] < 1 ||
        fields[0] > 5 || fields[1] != 1)
      return bad;
    line.remove_prefix(tab + 1);
    if (fields[0] != 5 || line.empty())
      continue;
    auto valid = validate(line, limits);
    if (!valid)
      return valid.error();
    double x = fields[6] * scale, y = fields[7] * scale;
    Rect rect{x, y, x + fields[8] * scale, y + fields[9] * scale};
    if (rect.empty() || !std::isfinite(rect.x1) || !std::isfinite(rect.y1))
      return bad;
    if (result.words.size() >= limits.max_container_elements)
      return Error{ErrorCode::ContainerLimitExceeded, row, "Too many OCR words"};
    result.words.push_back({std::string(line), rect, confidence});
  }
  if (!row)
    return Error{ErrorCode::SyntaxError, 0, "Missing Tesseract TSV header"};
  return result;
}

Result<void> inject_ocr_text_layer(doc::Document& pdf, std::size_t page_index,
                                   std::span<const OcrWord> words) {
  auto resolved = doc::resolve_page(pdf, page_index);
  if (!resolved)
    return resolved.error();
  if (words.empty())
    return {};
  const auto& limits = pdf.limits();
  const auto& info = resolved.value().info;
  auto crop = info.crop_box.value_or(info.media_box);
  auto visual = detail::visual_transform(crop, info.rotate);
  auto bounds = visual.transform_rect({crop.x0, crop.y0, crop.x1, crop.y1});
  const auto inverse = visual.invert();
  if (!inverse)
    return detail::invalid_geometry();
  auto dict = resolved.value().dict;
  auto resources = doc::detail::optional_dict(pdf, dict, "Resources");
  if (!resources)
    return resources.error();
  auto fonts = doc::detail::optional_dict(pdf, resources.value(), "Font");
  if (!fonts)
    return fonts.error();
  auto existing = doc::page_content_refs(pdf, info.ref);
  if (!existing)
    return existing.error();

  std::vector<std::uint32_t> scalars;
  std::map<std::uint32_t, std::size_t> ids;
  std::size_t chars = 0;
  for (const auto& word : words) {
    auto b = word.bbox;
    if (b.empty() || !(b.x0 >= 0 && b.y0 >= 0 && b.x1 <= bounds.x1 && b.y1 <= bounds.y1))
      return Error{ErrorCode::SyntaxError, 0, "OCR word outside page bounds"};
    if (auto valid = validate(word.text, limits); !valid)
      return valid;
    auto text = std::string_view(word.text);
    while (!text.empty()) {
      auto cp = doc::detail::next_scalar(text).value();
      if (++chars > limits.max_container_elements)
        return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many OCR characters"};
      if (ids.emplace(cp, scalars.size()).second)
        scalars.push_back(cp);
    }
  }
  doc::Document draft = pdf;
  std::vector<std::string> names;
  std::size_t serial = 0;
  for (std::size_t i = 0; i < scalars.size(); i += 255) {
    auto batch = std::span(scalars).subspan(i, std::min<std::size_t>(255, scalars.size() - i));
    if (batch.size() + 1 > limits.max_container_elements ||
        fonts.value().entries.size() >= limits.max_container_elements)
      return Error{ErrorCode::ContainerLimitExceeded, 0, "OCR font limit exceeded"};
    auto resource = font(draft, batch);
    if (!resource)
      return resource.error();
    std::string name;
    do {
      name = "VOCR" + std::to_string(++serial);
    } while (fonts.value().contains(name));
    fonts.value().set(name, Obj(resource.value()));
    names.push_back(name);
  }

  // Prepend in a saved state so a scan's CTM, clip and text state cannot affect the layer.
  std::string data = "q\n/VellumOCR BMC\nBT\n3 Tr\n";
  std::size_t ops = 7;
  for (const auto& word : words) {
    std::vector<std::size_t> codes;
    auto text = std::string_view(word.text);
    while (!text.empty()) codes.push_back(ids.at(doc::detail::next_scalar(text).value()));
    const auto b = word.bbox;
    const auto m = Matrix3x2::multiply(
        {b.width() / static_cast<double>(codes.size()), 0, 0, -b.height(), b.x0, b.y1}, *inverse);
    for (double v : {m.a, m.b, m.c, m.d, m.e, m.f}) data += cos::format_pdf_real(v) + " ";
    data += "Tm\n";
    ++ops;
    std::size_t i = 0;
    while (i < codes.size()) {
      const auto index = codes[i] / 255;
      data += "/" + names[index] + " 1 Tf <";
      auto start = i;
      do {
        data += hex(static_cast<std::uint32_t>(codes[i++] % 255 + 1), 2);
      } while (i < codes.size() && codes[i] / 255 == index && i - start < 32767);
      data += "> Tj\n";
      ops += 2;
    }
    if (data.size() > limits.max_decompressed_bytes || ops > limits.max_content_ops)
      return Error{ErrorCode::ContainerLimitExceeded, 0, "OCR page limit exceeded"};
  }
  data += "ET\nEMC\nQ\n";
  auto layer = stream(draft, data);
  if (!layer)
    return layer.error();
  CosArray contents{{Obj(layer.value())}};
  for (auto ref : existing.value()) contents.elements.emplace_back(ref);
  if (contents.elements.size() > limits.max_container_elements)
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many page content streams"};
  resources.value().set("Font", Obj::make_dict(std::move(fonts.value())));
  dict.set("Resources", Obj::make_dict(std::move(resources.value())));
  dict.set("Contents", Obj::make_array(std::move(contents)));
  if (auto r = draft.replace_object(info.ref, Obj::make_dict(std::move(dict))); !r)
    return r;
  // Check aggregate page and Form budgets, including all original operators,
  // decoded stream sizes and glyphs, before committing the new resources.
  auto checked = TextExtractor{}.extract_page(draft, page_index);
  if (!checked)
    return checked.error();
  pdf = std::move(draft);
  return {};
}
}  // namespace vellum::content
