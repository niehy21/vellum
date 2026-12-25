#include "vellum/doc/pdfa.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "doc_util.hpp"
#include "vellum/cos/lexer.hpp"
#include "vellum/doc/attachments.hpp"
#include "vellum/doc/pages.hpp"
#include "xmp.hpp"

namespace vellum::doc {
namespace {

using cos::CosDict;
using cos::CosObject;
using cos::CosRef;
using Owner = std::optional<CosRef>;

Owner reference(const CosDict& dict, std::string_view key) {
  const auto* value = dict.get(key);
  return value ? value->as_ref() : std::nullopt;
}

bool binary_comment(std::span<const std::byte> bytes) {
  ByteReader reader(bytes);
  while (auto byte = reader.read_byte()) {
    if (*byte == '\r' || *byte == '\n') {
      if (*byte == '\r' && reader.peek() == '\n') {
        reader.skip(1);
      }
      break;
    }
  }
  if (reader.read_byte() != '%') {
    return false;
  }
  unsigned high_bytes = 0;
  while (auto byte = reader.read_byte()) {
    if (*byte == '\r' || *byte == '\n') {
      break;
    }
    if (*byte >= 128 && ++high_bytes == 4) {
      return true;
    }
  }
  return false;
}

constexpr std::string_view kWhitespace = " \r\n\t";

std::string_view trim(std::string_view text) {
  const auto start = text.find_first_not_of(kWhitespace);
  if (start == text.npos) {
    return {};
  }
  return text.substr(start, text.find_last_not_of(kWhitespace) - start + 1);
}

// Preserve precision and timezone while translating common PDF and XMP
// date spellings, e.g. D:20240223090500+08'00' and 2024-02-23T09:05:00+08:00.
std::string normalized_date(std::string_view value) {
  value = trim(value);
  if (value.starts_with("D:")) {
    value.remove_prefix(2);
  }
  std::string result;
  for (std::size_t i = 0; i < value.size(); ++i) {
    const auto c = value[i];
    if (c == ':' || c == '\'' || c == 'T' || (c == '-' && i < 10)) {
      continue;
    }
    result += c;
  }
  if (result.ends_with("+0000") || result.ends_with("-0000")) {
    result.replace(result.size() - 5, 5, "Z");
  }
  return result;
}

bool device_space(std::string_view value) {
  return value == "DeviceRGB" || value == "DeviceCMYK" || value == "DeviceGray";
}

class Validation {
public:
  Validation(const Document& doc, PdfALevel level) : doc_(doc), level_(level) {}

  PdfAReport run();

private:
  bool part_one() const { return level_ == PdfALevel::PdfA_1b; }
  void issue(Owner owner, std::string message, ErrorCode code = ErrorCode::SyntaxError);
  CosObject field(const CosDict& dict, std::string_view key);
  std::string name(const CosDict& dict, std::string_view key);
  void metadata(const CosDict& catalog);
  void scan(Owner owner, const CosObject& object, std::size_t depth);
  void features(Owner owner, const CosDict& dict, bool stream);
  void resources(Owner owner, const CosDict& parent);
  void font(Owner owner, const CosObject& entry, bool descendant = false);
  void colors(Owner owner, const CosObject& object, std::size_t depth = 0);
  bool output_intent(const CosDict& catalog);
  void content(Owner owner, const Result<std::vector<std::byte>>& bytes);
  bool inline_image(Owner owner, cos::Parser& parser);

  const Document& doc_;
  PdfALevel level_;
  PdfAReport report_;
  bool device_color_ = false;
  bool found_xref_ = false;
  std::set<const CosDict*> fonts_;
  std::set<const CosDict*> font_resources_;
  std::set<const CosDict*> state_resources_;
  std::set<const void*> color_containers_;
};

void Validation::issue(Owner owner, std::string message, ErrorCode code) {
  report_.compliant = false;
  auto& issues = report_.issues;
  if (issues.size() < doc_.limits().max_container_elements) {
    issues.push_back({CheckIssue::Severity::Error, code, owner, std::move(message)});
  } else if (issues.size() == doc_.limits().max_container_elements) {
    issues.push_back({CheckIssue::Severity::Error,
                      ErrorCode::ContainerLimitExceeded,
                      {},
                      "[pdfa.limit] Too many issues to report"});
  }
}

CosObject Validation::field(const CosDict& dict, std::string_view key) {
  auto value = detail::lookup(doc_, dict, key);
  if (!value) {
    issue(reference(dict, key), "[pdfa.reference] Cannot resolve /" + std::string(key),
          value.error().code);
    return {};
  }
  return std::move(value.value());
}

std::string Validation::name(const CosDict& dict, std::string_view key) {
  auto object = field(dict, key);
  return object.is_name() ? object.as_name()->value : std::string{};
}

void Validation::metadata(const CosDict& catalog) {
  const auto ref = reference(catalog, "Metadata");
  const auto entry = field(catalog, "Metadata");
  const auto* stream = entry.as_stream();
  if (!stream || (stream->dict.contains("Type") && name(stream->dict, "Type") != "Metadata") ||
      (stream->dict.contains("Subtype") && name(stream->dict, "Subtype") != "XML")) {
    issue(ref, "[pdfa.metadata] A catalog /Metadata XMP stream is required", ErrorCode::NotFound);
    return;
  }
  const auto xml = doc_.decode_stream(*stream);
  if (!xml || xml.value().empty()) {
    issue(ref, "[pdfa.metadata] A readable catalog /Metadata XMP stream is required",
          xml ? ErrorCode::NotFound : xml.error().code);
    return;
  }
  const std::string_view packet(reinterpret_cast<const char*>(xml.value().data()),
                                xml.value().size());
  const auto xmp = detail::parse_xmp(packet, doc_.limits());
  if (!xmp) {
    issue(ref, "[pdfa.metadata] Malformed, oversized or ambiguous XMP packet");
    return;
  }
  if (trim(xmp->get("pdfaid:part").value_or("")) != (part_one() ? "1" : "2")) {
    issue(ref, "[pdfa.part] Missing or incorrect pdfaid:part for the requested PDF/A level");
  }
  const auto conformance = trim(xmp->get("pdfaid:conformance").value_or(""));
  if (conformance != "A" && conformance != "B" && (part_one() || conformance != "U")) {
    issue(ref, "[pdfa.conformance] Missing or invalid pdfaid:conformance");
  }
  const auto info_ref = reference(doc_.trailer(), "Info");
  const auto info = detail::read_info(doc_);
  if (!info) {
    issue(info_ref, "[pdfa.info] Invalid document /Info dictionary", info.error().code);
    return;
  }
  auto compare = [&](std::string_view key, const std::optional<std::string>& value,
                     std::string_view property, bool date = false) {
    if (!value) {
      return;
    }
    const auto property_value = xmp->get(property);
    if (!property_value || (date ? normalized_date(*value) != normalized_date(*property_value)
                                 : *value != *property_value)) {
      issue(info_ref,
            "[pdfa.info] /Info /" + std::string(key) + " must match XMP " + std::string(property));
    }
  };
  const auto& fields = info.value();
  compare("Title", fields.title, "dc:title");
  compare("Author", fields.author, "dc:creator");
  compare("Subject", fields.subject, "dc:description");
  compare("Keywords", fields.keywords, "pdf:Keywords");
  compare("Creator", fields.creator, "xmp:CreatorTool");
  compare("Producer", fields.producer, "pdf:Producer");
  compare("CreationDate", fields.creation_date, "xmp:CreateDate", true);
  compare("ModDate", fields.mod_date, "xmp:ModifyDate", true);
}

void Validation::features(Owner owner, const CosDict& dict, bool stream) {
  const auto action = name(dict, "S");
  const auto subtype = name(dict, "Subtype");
  if (dict.contains("JavaScript") || dict.contains("JS") || action == "JavaScript") {
    issue(owner, "[pdfa.action] JavaScript is forbidden");
  }
  if (action == "Launch" || action == "Sound" || action == "Movie" || action == "ResetForm" ||
      action == "ImportData" || action == "Hide") {
    issue(owner, "[pdfa.action] Forbidden action /" + action);
  }
  if (subtype == "Sound" || subtype == "Movie") {
    issue(owner, "[pdfa.action] Forbidden annotation /" + subtype);
  }
  if (stream && dict.contains("F")) {
    issue(owner, "[pdfa.external-stream] Streams must not use external /F data");
  }
  for (auto key : {"ColorSpace", "CS", "Alternate"}) {
    if (const auto* color = dict.get(key)) {
      colors(owner, *color);
    }
  }
  // Form and pattern streams have their own resources. The page pass below
  // checks inherited dictionaries independently of the /Pages tree layout.
  if (stream || subtype == "Type3") {
    resources(owner, dict);
  }
  if (!part_one()) {
    return;
  }
  const auto type = name(dict, "Type");
  if (type == "ObjStm") {
    issue(owner, "[pdfa.objstm] PDF/A-1 forbids object streams");
  } else if (type == "XRef") {
    found_xref_ = true;
    issue(owner, "[pdfa.xref] PDF/A-1 forbids cross-reference streams");
  }

  auto any_name = [&](std::string_view key, auto predicate) {
    const auto object = field(dict, key);
    if (const auto* array = object.as_array()) {
      return std::ranges::any_of(array->elements, [&](const auto& value) {
        const auto item = doc_.dereference(value);
        return item && item.value().is_name() && predicate(item.value().as_name()->value);
      });
    }
    return object.is_name() && predicate(object.as_name()->value);
  };
  if (stream && any_name("Filter", [](std::string_view filter) {
        return filter == "LZWDecode" || filter == "LZW";
      })) {
    issue(owner, "[pdfa.lzw] PDF/A-1 forbids /LZWDecode");
  }

  const auto mask = field(dict, "SMask");
  if (field(dict, "CA").as_number().value_or(1) < 1 ||
      field(dict, "ca").as_number().value_or(1) < 1 ||
      any_name("BM",
               [](std::string_view mode) { return mode != "Normal" && mode != "Compatible"; }) ||
      (!mask.is_null() && (!mask.is_name() || mask.as_name()->value != "None")) ||
      action == "Transparency") {
    issue(owner, "[pdfa.transparency] PDF/A-1 forbids transparency");
  }
}

// Visit direct children only. Every indirect object is visited once from
// the effective xref, including compressed objects and unreferenced streams.
void Validation::scan(Owner owner, const CosObject& object, std::size_t depth) {
  if (depth > doc_.limits().max_nesting_depth) {
    return;  // Already diagnosed by Checker.
  }
  if (const auto* array = object.as_array()) {
    for (const auto& child : array->elements) {
      scan(owner, child, depth + 1);
    }
    return;
  }
  const auto* stream = object.as_stream();
  const auto* dict = stream ? &stream->dict : object.as_dict();
  if (!dict) {
    return;
  }
  features(owner, *dict, stream != nullptr);
  if (stream && (name(*dict, "Subtype") == "Form" || dict->get_int("PatternType") == 1)) {
    content(owner, doc_.decode_stream(*stream));
  }
  for (const auto& entry : dict->entries) {
    scan(owner, entry.value, depth + 1);
  }
}

void Validation::resources(Owner owner, const CosDict& parent) {
  const auto resources = field(parent, "Resources");
  const auto* dict = resources.as_dict();
  if (!dict) {
    if (!resources.is_null()) {
      issue(owner, "[pdfa.resources] Invalid /Resources dictionary");
    }
    return;
  }
  const auto group = field(*dict, "Font");
  const auto* fonts = group.as_dict();
  if (!fonts) {
    if (!group.is_null()) {
      issue(owner, "[pdfa.font] Invalid /Font resource dictionary");
    }
  } else if (font_resources_.insert(fonts).second) {
    for (const auto& entry : fonts->entries) {
      font(owner, entry.value);
    }
  }
  // An ExtGState /Font pair can refer to a font absent from the /Font resources.
  const auto states = field(*dict, "ExtGState");
  const auto* graphics = states.as_dict();
  if (graphics && state_resources_.insert(graphics).second) {
    for (const auto& entry : graphics->entries) {
      const auto state = doc_.dereference(entry.value);
      if (state && state.value().is_dict()) {
        const auto pair = field(*state.value().as_dict(), "Font");
        const auto* array = pair.as_array();
        if (array && !array->elements.empty()) {
          font(owner, array->elements.front());
        }
      }
    }
  }
}

void Validation::font(Owner owner, const CosObject& entry, bool descendant) {
  if (entry.is_ref()) {
    owner = entry.as_ref();
  }
  const auto object = doc_.dereference(entry);
  const auto* dict = object ? object.value().as_dict() : nullptr;
  if (!dict) {
    issue(owner, "[pdfa.font] Invalid font dictionary");
    return;
  }
  if (!descendant && !fonts_.insert(dict).second) {
    return;
  }
  const auto subtype = name(*dict, "Subtype");
  if (subtype == "Type3" && !descendant) {
    return;
  }
  if (subtype == "Type0" && !descendant) {
    const auto children = field(*dict, "DescendantFonts");
    const auto* array = children.as_array();
    if (!array || array->elements.empty()) {
      issue(owner, "[pdfa.font] Type 0 font has no /DescendantFonts");
      return;
    }
    for (const auto& child : array->elements) {
      font(owner, child, true);
    }
    return;
  }
  const auto descriptor = field(*dict, "FontDescriptor");
  if (const auto* desc = descriptor.as_dict()) {
    for (auto key : {"FontFile", "FontFile2", "FontFile3"}) {
      if (field(*desc, key).is_stream()) {
        return;
      }
    }
  }
  issue(owner, "[pdfa.font] Non-Type3 font requires an embedded font program stream");
}

void Validation::colors(Owner owner, const CosObject& object, std::size_t depth) {
  if (device_color_) {
    return;
  }
  if (depth > doc_.limits().max_nesting_depth) {
    issue(owner, "[pdfa.limit] Color space nesting limit exceeded",
          ErrorCode::NestingDepthExceeded);
    return;
  }
  auto resolved = doc_.dereference(object);
  if (!resolved) {
    issue(owner, "[pdfa.color] Cannot resolve color space", resolved.error().code);
    return;
  }
  const auto& color = resolved.value();
  if (const auto* space = color.as_name()) {
    device_color_ = device_space(space->value);
  } else if (const auto* dict = color.as_dict(); dict && color_containers_.insert(dict).second) {
    for (const auto& entry : dict->entries) {
      colors(owner, entry.value, depth + 1);
    }
  } else if (const auto* array = color.as_array();
             array && !array->elements.empty() && color_containers_.insert(array).second) {
    const auto family = doc_.dereference(array->elements.front());
    if (!family || !family.value().is_name()) {
      return;
    }
    const auto& type = family.value().as_name()->value;
    device_color_ = device_space(type);
    const std::size_t index = type == "Indexed" || type == "Pattern"      ? 1U
                              : type == "DeviceN" || type == "Separation" ? 2U
                                                                          : 0U;
    if (index && index < array->elements.size()) {
      colors(owner, array->elements[index], depth + 1);
    }
  }
}

bool Validation::output_intent(const CosDict& catalog) {
  const auto intents = field(catalog, "OutputIntents");
  if (const auto* array = intents.as_array()) {
    for (const auto& item : array->elements) {
      const auto intent = doc_.dereference(item);
      const auto* dict = intent ? intent.value().as_dict() : nullptr;
      if (dict && name(*dict, "S") == "GTS_PDFA1" &&
          field(*dict, "DestOutputProfile").is_stream()) {
        return true;
      }
    }
  }
  return false;
}

// A layer-2 validator cannot depend on the content interpreter. Tokenize
// operands with the COS lexer so comments, strings and binary image samples
// cannot be mistaken for colour operators.
bool Validation::inline_image(Owner owner, cos::Parser& parser) {
  auto& lexer = parser.lexer();
  for (std::size_t pairs = 0;; ++pairs) {
    auto key = lexer.next_token();
    if (!key) {
      return false;
    }
    if (key.value().kind == cos::TokenKind::Keyword && key.value().text == "ID") {
      break;
    }
    auto first = lexer.next_token();
    if (!first || key.value().kind != cos::TokenKind::Name ||
        pairs >= doc_.limits().max_container_elements) {
      return false;
    }
    const auto value = parser.parse_direct_object(std::move(first.value()));
    if (!value) {
      return false;
    }
    auto inspect = [&](const CosObject& item) {
      const auto* token = item.as_name();
      if (!token) {
        return;
      }
      const auto& name = token->value;
      const auto& field_name = key.value().text;
      if ((field_name == "CS" || field_name == "ColorSpace") &&
          (device_space(name) || name == "RGB" || name == "G" || name == "CMYK")) {
        device_color_ = true;
      }
      if (part_one() && (field_name == "F" || field_name == "Filter") &&
          (name == "LZW" || name == "LZWDecode")) {
        issue(owner, "[pdfa.lzw] PDF/A-1 forbids inline /LZWDecode");
      }
    };
    if (auto* array = value.value().as_array()) {
      for (const auto& item : array->elements) {
        inspect(item);
      }
    } else {
      inspect(value.value());
    }
  }
  auto& reader = lexer.reader();
  while (auto byte = reader.read_byte()) {
    if (cos::is_pdf_whitespace(*byte) && reader.starts_with("EI") &&
        (!reader.peek_at(2) || !cos::is_pdf_regular(*reader.peek_at(2)))) {
      reader.skip(2);
      return true;
    }
  }
  return false;
}

void Validation::content(Owner owner, const Result<std::vector<std::byte>>& bytes) {
  if (!bytes) {
    issue(owner, "[pdfa.content] Cannot decode drawing instructions", bytes.error().code);
    return;
  }
  cos::Parser parser(ByteReader(bytes.value()), {ParseMode::Strict, doc_.limits()});
  std::size_t operations = 0;
  bool device_name = false;
  for (;;) {
    auto next = parser.lexer().next_token();
    if (!next) {
      issue(owner, "[pdfa.content] Invalid drawing instructions", next.error().code);
      return;
    }
    auto& token = next.value();
    if (token.kind == cos::TokenKind::Eof) {
      return;
    }
    if (token.kind != cos::TokenKind::Keyword) {
      device_name = token.kind == cos::TokenKind::Name && device_space(token.text);
      if ((token.kind == cos::TokenKind::DictBegin || token.kind == cos::TokenKind::ArrayBegin) &&
          !parser.parse_direct_object(std::move(token))) {
        issue(owner, "[pdfa.content] Malformed drawing instruction operand");
        return;
      }
      continue;
    }
    if (++operations > doc_.limits().max_content_ops) {
      issue(owner, "[pdfa.limit] Content operation limit exceeded",
            ErrorCode::ContainerLimitExceeded);
      return;
    }
    const auto& op = token.text;
    if (op == "g" || op == "G" || op == "rg" || op == "RG" || op == "k" || op == "K" ||
        (device_name && (op == "CS" || op == "cs"))) {
      device_color_ = true;
    } else if (op == "BI" && !inline_image(owner, parser)) {
      issue(owner, "[pdfa.content] Invalid inline image");
      return;
    }
    device_name = false;
  }
}

PdfAReport Validation::run() {
  auto structure = Checker::check(doc_);
  report_ = {level_, structure.ok(), std::move(structure.issues)};
  if (structure.stats.used_recovery_scan) {
    issue({}, "[pdfa.structure] Reconstructed cross-reference data");
  }
  if (!binary_comment(doc_.original_bytes())) {
    issue({}, "[pdfa.header] Missing four high-bit bytes in the binary header comment",
          ErrorCode::InvalidHeader);
  }
  if (doc_.is_encrypted() || doc_.trailer().contains("Encrypt")) {
    issue(reference(doc_.trailer(), "Encrypt"), "[pdfa.encryption] PDF/A forbids /Encrypt",
          ErrorCode::UnsupportedEncryption);
  }
  auto catalog = detail::catalog(doc_);
  if (!catalog) {
    return std::move(report_);  // Checker diagnosed the missing or invalid catalog.
  }
  metadata(catalog.value());
  for (const auto number : doc_.object_numbers()) {
    const auto& entry = doc_.xref().entries.at(number);
    const auto generation = entry.type == XRefEntryType::Compressed ? 0U : entry.field2;
    const CosRef ref{number, static_cast<std::uint16_t>(generation)};
    auto object = doc_.resolve_object(ref);
    if (object) {
      scan(ref, object.value(), 0);
    }
  }
  if (part_one() && !found_xref_ && doc_.xref().has_xref_streams) {
    issue({}, "[pdfa.xref] PDF/A-1 forbids cross-reference streams");
  }
  const auto pages = resolve_pages(doc_);
  if (!pages) {
    issue({}, "[pdfa.structure] Cannot resolve page resources", pages.error().code);
  } else {
    for (const auto& page : pages.value()) {
      resources(page.info.ref, page.dict);
      content(page.info.ref, page_content_bytes(doc_, page.dict));
    }
  }
  if (device_color_ && !output_intent(catalog.value())) {
    issue(reference(doc_.trailer(), "Root"),
          "[pdfa.output-intent] Device color requires a /GTS_PDFA1 output intent with a "
          "/DestOutputProfile stream");
  }
  return std::move(report_);
}

}  // namespace

PdfAReport PdfAChecker::check(const Document& doc, PdfALevel level) {
  return Validation(doc, level).run();
}

}  // namespace vellum::doc
