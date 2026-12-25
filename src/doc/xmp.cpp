#include "xmp.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <utility>
#include <vector>

#include "utf8.hpp"

namespace vellum::doc::detail {
namespace {

constexpr std::string_view kWhitespace = " \r\n\t";

std::string_view trim(std::string_view text) {
  const auto start = text.find_first_not_of(kWhitespace);
  if (start == text.npos) {
    return {};
  }
  return text.substr(start, text.find_last_not_of(kWhitespace) - start + 1);
}

// Only predefined entities and numeric character references are legal here.
// No DTD, external resource access, or recursive entity expansion.
bool append_text(std::string& out, std::string_view text) {
  while (!text.empty()) {
    auto amp = text.find('&');
    out.append(text.substr(0, amp));
    if (amp == text.npos) {
      break;
    }
    text.remove_prefix(amp + 1);
    const auto end = text.find(';');
    if (end == text.npos) {
      return false;
    }
    auto entity = text.substr(0, end);
    text.remove_prefix(end + 1);
    if (entity == "amp") {
      out += '&';
    } else if (entity == "lt") {
      out += '<';
    } else if (entity == "gt") {
      out += '>';
    } else if (entity == "quot") {
      out += '"';
    } else if (entity == "apos") {
      out += '\'';
    } else if (entity.starts_with('#')) {
      const bool hex = entity.starts_with("#x");
      entity.remove_prefix(hex ? 2 : 1);
      std::uint32_t cp = 0;
      const auto* last = entity.data() + entity.size();
      auto parsed = std::from_chars(entity.data(), last, cp, hex ? 16 : 10);
      if (parsed.ec != std::errc{} || parsed.ptr != last || cp > 0x10ffff ||
          (cp < 0x20 && cp != 9 && cp != 10 && cp != 13) || (cp >= 0xd800 && cp <= 0xdfff) ||
          cp == 0xfffe || cp == 0xffff) {
        return false;
      }
      detail::append_utf8(out, cp);
    } else {
      return false;
    }
  }
  return true;
}

struct Field {
  std::string_view name;
  std::optional<std::string> DocumentMetadata::* member;
};

constexpr Field kFields[] = {{"dc:title", &DocumentMetadata::title},
                             {"dc:creator", &DocumentMetadata::author},
                             {"dc:description", &DocumentMetadata::subject},
                             {"pdf:Keywords", &DocumentMetadata::keywords},
                             {"xmp:CreatorTool", &DocumentMetadata::creator},
                             {"pdf:Producer", &DocumentMetadata::producer},
                             {"xmp:CreateDate", &DocumentMetadata::creation_date},
                             {"xmp:ModifyDate", &DocumentMetadata::mod_date},
                             {"pdf:Trapped", &DocumentMetadata::trapped},
                             {"dc:language", &DocumentMetadata::language}};

// Convert in either direction, retaining partial precision and time zone.
// PDF dates have no representation for fractional seconds.
std::optional<std::string> convert_date(std::string_view value, bool to_pdf) {
  value = trim(value);
  if (value.starts_with("D:")) {
    value.remove_prefix(2);
  }
  auto take = [&](char c) {
    if (value.starts_with(c)) {
      value.remove_prefix(1);
      return true;
    }
    return false;
  };
  std::string out = to_pdf ? "D:" : "";
  auto digits = [&](std::size_t count, unsigned min, unsigned max) {
    unsigned number = 0;
    auto part = value.substr(0, count);
    if (part.size() != count) {
      return false;
    }
    const auto end = part.data() + count;
    auto parsed = std::from_chars(part.data(), end, number);
    if (parsed.ptr != end || number < min || number > max) {
      return false;
    }
    value.remove_prefix(count);
    out += part;
    return true;
  };
  if (!digits(4, 0, 9999)) {
    return {};
  }
  constexpr unsigned maxima[] = {12, 31, 23, 59, 59};
  constexpr std::string_view separators = "--T::";
  for (std::size_t i = 0; i < separators.size(); ++i) {
    if (value.empty()) {
      // ISO time requires both hour and minute.
      if (!to_pdf && i == 3) {
        out += ":00";
      }
      return out;
    }
    if (to_pdf) {
      if (i == 4 && value.front() != ':') {
        break;
      }
      if (!take(separators[i])) {
        return {};
      }
    } else {
      if (i >= 3 && (value.front() == '+' || value.front() == '-' || value.front() == 'Z')) {
        if (i == 3) {
          out += ":00";
        }
        break;
      }
      out += separators[i];
    }
    if (!digits(2, i < 2 ? 1U : 0U, maxima[i])) {
      return {};
    }
  }
  if (to_pdf && take('.')) {
    const auto count = value.find_first_not_of("0123456789");
    if (count == 0) {
      return {};
    }
    value.remove_prefix(std::min(count, value.size()));
  }
  if (value == "Z" || value.empty()) {
    out += value;
    return out;
  }
  if (value.front() != '+' && value.front() != '-') {
    return {};
  }
  out += value.front();
  value.remove_prefix(1);
  if (!digits(2, 0, 23)) {
    return {};
  }
  take(to_pdf ? ':' : '\'');
  out += to_pdf ? '\'' : ':';
  if (!digits(2, 0, 59)) {
    return {};
  }
  if (to_pdf) {
    out += '\'';
  } else {
    take('\'');
  }
  if (!value.empty()) {
    return {};
  }
  return out;
}

// Preserve the original XML outside edited values, including packet wrappers,
// namespace aliases, extension schemas, and unselected translations/list items.
struct Span {
  std::size_t begin = 0, end = 0;
  std::string_view self_closing;  // Element name, when replacing '/>'.
};

struct Change {
  Span range;
  std::string_view key;
};

class XmpReader {
public:
  XmpReader(std::string_view xml, const SecurityLimits& limits,
            const XmpProperties* edits = nullptr)
      : input_(xml), limits_(limits), size_(xml.size()), edits_(edits) {}

  bool read();
  XmpProperties properties;
  std::vector<Change> changes;
  Span insertion;
  bool has_rdf = false;

private:
  struct Element {
    std::string_view name;
    std::map<std::string_view, std::string_view> namespaces;
    std::string_view property;
    std::string text;
    bool default_language = false;
    std::size_t start = 0, body = 0;
    std::optional<Span> list_item;
  };

  std::size_t offset() const { return size_ - input_.size(); }

  bool consume(std::string_view token) {
    if (!input_.starts_with(token)) {
      return false;
    }
    input_.remove_prefix(token.size());
    return true;
  }

  void space() {
    const auto n = input_.find_first_not_of(kWhitespace);
    input_.remove_prefix(std::min(n, input_.size()));
  }

  std::string_view name() {
    const auto n = input_.find_first_of(" \t\r\n=<>/\"'!?&");
    const auto token = input_.substr(0, n);
    input_.remove_prefix(token.size());
    return token;
  }

  std::string_view property(std::string_view qualified) const;
  bool start();
  bool finish(std::size_t end, bool self_closing = false);
  bool record(std::string_view key, std::string text, Span whole, Span value);

  std::string_view input_;
  const SecurityLimits& limits_;
  std::size_t size_;
  const XmpProperties* edits_;
  std::vector<Element> stack_;
  bool has_root_ = false;
  std::size_t items_ = 0;
};

std::string_view XmpReader::property(std::string_view qualified) const {
  static constexpr std::pair<std::string_view, std::string_view> schemas[] = {
      {"pdfaid", "http://www.aiim.org/pdfa/ns/id/"},
      {"dc", "http://purl.org/dc/elements/1.1/"},
      {"pdf", "http://ns.adobe.com/pdf/1.3/"},
      {"xmp", "http://ns.adobe.com/xap/1.0/"},
      {"rdf", "http://www.w3.org/1999/02/22-rdf-syntax-ns#"}};
  static constexpr std::string_view other_fields[] = {"pdfaid:part", "pdfaid:conformance", "rdf:li",
                                                      "rdf:RDF"};
  const auto split = qualified.find(':');
  auto prefix = split == qualified.npos ? std::string_view{} : qualified.substr(0, split);
  const auto local = split == qualified.npos ? qualified : qualified.substr(split + 1);
  for (auto it = stack_.rbegin(); it != stack_.rend(); ++it) {
    const auto binding = it->namespaces.find(prefix);
    if (binding != it->namespaces.end()) {
      prefix = {};
      for (const auto& [key, uri] : schemas) {
        if (binding->second == uri) {
          prefix = key;
          break;
        }
      }
      break;
    }
  }
  auto matches = [&](std::string_view field) {
    const auto colon = field.find(':');
    return field.substr(0, colon) == prefix && field.substr(colon + 1) == local;
  };
  for (auto field : kFields) {
    if (matches(field.name)) {
      return field.name;
    }
  }
  for (auto field : other_fields) {
    if (matches(field)) {
      return field;
    }
  }
  return {};
}

bool XmpReader::record(std::string_view key, std::string text, Span whole, Span value) {
  if (key.empty() || key.starts_with("rdf:")) {
    return true;
  }
  if (edits_ && (!key.starts_with("pdfaid:") || edits_->get(key))) {
    const auto desired = edits_->get(key);
    if (!desired || *desired != text) {
      changes.push_back({desired ? value : whole, key});
    }
  }
  const bool added = properties.values.try_emplace(key, std::move(text)).second;
  return added || !key.starts_with("pdfaid:");
}

bool XmpReader::start() {
  if (stack_.size() >= limits_.max_nesting_depth || ++items_ > limits_.max_container_elements ||
      (has_root_ && stack_.empty())) {
    return false;
  }
  has_root_ = true;
  auto& element = stack_.emplace_back();
  element.start = offset() - 1;
  element.name = name();
  if (element.name.empty()) {
    return false;
  }
  std::map<std::string_view, std::string_view> attributes;
  space();
  while (!input_.empty() && input_.front() != '>' && input_.front() != '/') {
    const auto attr = name();
    space();
    if (attr.empty() || !consume("=") || ++items_ > limits_.max_container_elements) {
      return false;
    }
    space();
    if (input_.empty() || (input_.front() != '"' && input_.front() != '\'')) {
      return false;
    }
    const auto quote = input_.front();
    input_.remove_prefix(1);
    const auto end = input_.find(quote);
    auto value = input_.substr(0, end);
    if (end == input_.npos || value.find('<') != value.npos ||
        !attributes.emplace(attr, value).second) {
      return false;
    }
    if (attr == "xmlns" || attr.starts_with("xmlns:")) {
      element.namespaces.emplace(attr == "xmlns" ? std::string_view{} : attr.substr(6), value);
    } else if (attr == "xml:lang" && value == "x-default") {
      element.default_language = true;
    }
    input_.remove_prefix(end + 1);
    space();
  }
  element.property = property(element.name);
  for (const auto& [attr, raw] : attributes) {
    const auto key = attr.find(':') == attr.npos ? std::string_view{} : property(attr);
    const auto start = offset() - static_cast<std::size_t>(input_.data() - attr.data());
    const auto body = offset() - static_cast<std::size_t>(input_.data() - raw.data());
    const auto end = body + raw.size();
    std::string text;
    if (!append_text(text, raw) ||
        !record(key, std::move(text), {start, end + 1, {}}, {body, end, {}})) {
      return false;
    }
  }
  if (consume("/>")) {
    element.body = offset() - 2;
    return finish(element.body, true);
  }
  element.body = offset() + 1;
  return consume(">");
}

bool XmpReader::finish(std::size_t end, bool self_closing) {
  auto current = std::move(stack_.back());
  stack_.pop_back();
  const Span body{current.body, self_closing ? offset() : end,
                  self_closing ? current.name : std::string_view{}};
  if (current.property == "rdf:RDF" || (stack_.empty() && !has_rdf)) {
    insertion = {end, body.end, body.self_closing};
    has_rdf = current.property == "rdf:RDF";
  }
  if (current.property == "rdf:li") {
    for (auto it = stack_.rbegin(); it != stack_.rend(); ++it) {
      if (it->property.starts_with("dc:")) {
        if (!it->list_item || current.default_language) {
          it->list_item = body;
          it->text = std::move(current.text);
        }
        break;
      }
    }
  }
  return record(current.property, std::move(current.text), {current.start, offset(), {}},
                current.list_item.value_or(body));
}

bool XmpReader::read() {
  if (input_.size() > limits_.max_string_bytes || input_.find('\0') != input_.npos) {
    return false;
  }
  consume("\xef\xbb\xbf");
  while (!input_.empty()) {
    const auto here = offset();
    if (consume("</")) {
      if (stack_.empty() || name() != stack_.back().name) {
        return false;
      }
      space();
      if (!consume(">") || !finish(here)) {
        return false;
      }
    } else if (input_.starts_with("<?") || input_.starts_with("<!--")) {
      const bool comment = consume("<!--");
      const auto end = input_.find(comment ? "-->" : "?>");
      if (end == input_.npos) {
        return false;
      }
      input_.remove_prefix(end + (comment ? 3 : 2));
    } else if (consume("<![CDATA[")) {
      const auto end = input_.find("]]>");
      if (stack_.empty() || end == input_.npos) {
        return false;
      }
      if (!stack_.back().list_item) {
        stack_.back().text.append(input_.substr(0, end));
      }
      input_.remove_prefix(end + 3);
    } else if (consume("<")) {
      if (!start()) {
        return false;
      }
    } else {
      const auto text = input_.substr(0, input_.find('<'));
      std::string ignored;
      if (stack_.empty()
              ? !trim(text).empty()
              : !append_text(stack_.back().list_item ? ignored : stack_.back().text, text)) {
        return false;
      }
      input_.remove_prefix(text.size());
    }
  }
  return has_root_ && stack_.empty();
}

// Bound the encoded output as it grows. Entity escaping and repeated
// properties may otherwise greatly exceed the size of the input packet.
class Packet {
public:
  explicit Packet(const SecurityLimits& limits)
      : remaining_(std::min(limits.max_string_bytes, limits.max_decompressed_bytes)) {}

  bool append(std::string_view text) {
    if (text.size() > remaining_) {
      return false;
    }
    xml += text;
    remaining_ -= text.size();
    return true;
  }

  bool escaped(std::string_view text) {
    if (text.find("\xef\xbf\xbe") != text.npos || text.find("\xef\xbf\xbf") != text.npos) {
      invalid_character = true;
      return false;
    }
    for (const auto c : text) {
      std::string_view entity;
      switch (c) {
        case '&':
          entity = "&amp;";
          break;
        case '<':
          entity = "&lt;";
          break;
        case '>':
          entity = "&gt;";
          break;
        case '"':
          entity = "&quot;";
          break;
        case '\'':
          entity = "&apos;";
          break;
        case '\r':
          entity = "&#13;";
          break;
        case '\n':
          entity = "&#10;";
          break;
        case '\t':
          entity = "&#9;";
          break;
        default:
          if (static_cast<unsigned char>(c) < 0x20) {
            invalid_character = true;
            return false;
          }
          entity = {&c, 1};
      }
      if (!append(entity)) {
        return false;
      }
    }
    return true;
  }

  bool property(std::string_view name, std::string_view text) {
    if (!append("<") || !append(name) || !append(">")) {
      return false;
    }
    if (name.starts_with("dc:")) {
      const auto container = name == "dc:creator" ? "Seq" : name == "dc:language" ? "Bag" : "Alt";
      const bool alt = name == "dc:title" || name == "dc:description";
      if (!append("<rdf:") || !append(container) || !append("><rdf:li") ||
          (alt && !append(" xml:lang=\"x-default\"")) || !append(">") || !escaped(text) ||
          !append("</rdf:li></rdf:") || !append(container) || !append(">")) {
        return false;
      }
    } else if (!escaped(text)) {
      return false;
    }
    return append("</") && append(name) && append(">");
  }

  // A separate description keeps new namespace bindings local to new fields.
  bool description(const XmpReader& reader, const XmpProperties& edits) {
    if ((!reader.has_rdf &&
         !append("<rdf:RDF xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">")) ||
        !append("<rdf:Description xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\" "
                "rdf:about=\"\" xmlns:dc=\"http://purl.org/dc/elements/1.1/\" "
                "xmlns:pdf=\"http://ns.adobe.com/pdf/1.3/\" "
                "xmlns:xmp=\"http://ns.adobe.com/xap/1.0/\"") ||
        (edits.get("pdfaid:part") &&
         !append(" xmlns:pdfaid=\"http://www.aiim.org/pdfa/ns/id/\"")) ||
        !append(">")) {
      return false;
    }
    for (const auto& [name, text] : edits.values) {
      if (!reader.properties.get(name) && !property(name, text)) {
        return false;
      }
    }
    return append("</rdf:Description>") && (reader.has_rdf || append("</rdf:RDF>"));
  }

  std::string xml;
  bool invalid_character = false;

private:
  std::size_t remaining_;
};

bool is_date(std::string_view key) {
  return key == "xmp:CreateDate" || key == "xmp:ModifyDate";
}

}  // namespace

std::optional<std::string_view> XmpProperties::get(std::string_view key) const {
  const auto it = values.find(key);
  if (it == values.end()) {
    return {};
  }
  return it->second;
}

void XmpProperties::fill_missing(DocumentMetadata& metadata) const {
  for (auto [key, member] : kFields) {
    auto value = get(key);
    if (!value || metadata.*member) {
      continue;
    }
    if (is_date(key)) {
      metadata.*member = convert_date(*value, true);
    } else if (key == "pdf:Trapped") {
      auto name = trim(*value);
      if (name == "True" || name == "False" || name == "Unknown") {
        metadata.trapped = name;
      }
    } else {
      metadata.*member = *value;
    }
  }
}

std::optional<XmpProperties> parse_xmp(std::string_view xml, const SecurityLimits& limits) {
  XmpReader reader(xml, limits);
  if (!reader.read()) {
    return {};
  }
  return std::move(reader.properties);
}

Result<std::string> sync_xmp_packet(std::string_view xml, const DocumentMetadata& metadata,
                                    const SecurityLimits& limits, bool identify_pdfa2b) {
  const bool create = trim(xml).empty();
  if (create) {
    xml = "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\"></x:xmpmeta>";
  }
  XmpProperties edits;
  if (identify_pdfa2b) {
    edits.values.emplace("pdfaid:part", "2");
    edits.values.emplace("pdfaid:conformance", "B");
  }
  for (auto [key, member] : kFields) {
    if (const auto& value = metadata.*member) {
      if (is_date(key)) {
        auto date = convert_date(*value, false);
        if (!date) {
          return Error{ErrorCode::SyntaxError, 0, "Invalid PDF metadata date"};
        }
        edits.values.emplace(key, std::move(*date));
      } else {
        edits.values.emplace(key, *value);
      }
    }
  }

  XmpReader reader(xml, limits, &edits);
  if (!reader.read()) {
    return Error{ErrorCode::SyntaxError, 0, "Cannot synchronize malformed XMP"};
  }
  if (create || std::ranges::any_of(edits.values, [&](const auto& entry) {
        return !reader.properties.get(entry.first);
      })) {
    reader.changes.push_back({reader.insertion, {}});
  }
  // Apply non-overlapping replacements in source order.
  std::ranges::sort(reader.changes, {}, [](const auto& change) { return change.range.begin; });

  Packet packet(limits);
  auto error = [&]() -> Error {
    if (packet.invalid_character) {
      return {ErrorCode::SyntaxError, 0, "Invalid XML character in metadata"};
    }
    return {ErrorCode::DecompressionLimitExceeded, 0, "XMP exceeds stream limit"};
  };
  std::size_t cursor = 0;
  for (auto [span, key] : reader.changes) {
    if (span.begin < cursor) {
      return Error{ErrorCode::SyntaxError, 0, "Overlapping XMP properties"};
    }
    if (!packet.append(xml.substr(cursor, span.begin - cursor)) ||
        (!span.self_closing.empty() && !packet.append(">"))) {
      return error();
    }
    if (key.empty()) {
      if (!packet.description(reader, edits)) {
        return error();
      }
    } else if (auto value = edits.get(key); value && !packet.escaped(*value)) {
      return error();
    }
    if (!span.self_closing.empty() &&
        (!packet.append("</") || !packet.append(span.self_closing) || !packet.append(">"))) {
      return error();
    }
    cursor = span.end;
  }
  if (!packet.append(xml.substr(cursor))) {
    return error();
  }
  if (!parse_xmp(packet.xml, limits)) {
    return Error{ErrorCode::SyntaxError, 0, "Invalid or oversized XMP packet"};
  }
  return std::move(packet.xml);
}

}  // namespace vellum::doc::detail
