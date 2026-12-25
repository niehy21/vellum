#include <array>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>

#include "vellum/doc/document.hpp"

namespace vellum::doc {
namespace {

constexpr auto kMaxNumber = std::numeric_limits<std::uint32_t>::max();

bool token_start(std::span<const std::byte> data, std::size_t offset) {
  return offset < data.size() &&
         (offset == 0 || !cos::is_pdf_regular(std::to_integer<std::uint8_t>(data[offset - 1])));
}

bool recoverable(ErrorCode code) {
  switch (code) {
    case ErrorCode::CycleDetected:
    case ErrorCode::ContainerLimitExceeded:
    case ErrorCode::NestingDepthExceeded:
    case ErrorCode::StringLimitExceeded:
    case ErrorCode::DecompressionLimitExceeded:
      return false;
    default:
      return true;
  }
}

bool consume_eol(ByteReader& reader) {
  if (reader.peek() == '\r') {
    reader.skip(1);
    if (reader.peek() == '\n') {
      reader.skip(1);
    }
    return true;
  }
  return reader.peek() == '\n' && reader.skip(1);
}

// Exactly 20 bytes. A single-character line ending needs a padding space.
std::optional<XRefEntry> fixed_entry(ByteReader& reader) {
  ByteReader row = reader;
  const auto digits = [&row](int count, auto& value) {
    for (int i = 0; i < count; ++i) {
      const auto byte = row.read_byte();
      if (!byte || *byte < '0' || *byte > '9') {
        return false;
      }
      value = value * 10 + static_cast<unsigned>(*byte - '0');
    }
    return true;
  };
  XRefEntry entry;
  if (!digits(10, entry.field1) || row.read_byte() != ' ' || !digits(5, entry.field2) ||
      row.read_byte() != ' ') {
    return std::nullopt;
  }
  const auto flag = row.read_byte();
  if (flag != 'f' && flag != 'n') {
    return std::nullopt;
  }
  entry.type = flag == 'f' ? XRefEntryType::Free : XRefEntryType::InUse;
  if (row.peek() == ' ') {
    row.skip(1);
  }
  if (!consume_eol(row) || row.position() - reader.position() != 20) {
    return std::nullopt;
  }
  reader = row;
  return entry;
}

Result<std::uint64_t> unsigned_integer(cos::Lexer& lexer) {
  auto token = lexer.next_token();
  if (!token) {
    return token.error();
  }
  if (token.value().kind != cos::TokenKind::Integer || token.value().int_value < 0) {
    return Error{ErrorCode::SyntaxError, token.value().offset,
                 "Expected non-negative XRef integer"};
  }
  return static_cast<std::uint64_t>(token.value().int_value);
}

Result<XRefEntry> relaxed_entry(cos::Lexer& lexer) {
  auto offset = unsigned_integer(lexer);
  if (!offset) {
    return offset.error();
  }
  auto generation = unsigned_integer(lexer);
  if (!generation) {
    return generation.error();
  }
  auto flag = lexer.next_token();
  if (!flag) {
    return flag.error();
  }
  if (!std::in_range<std::uint16_t>(generation.value()) ||
      flag.value().kind != cos::TokenKind::Keyword ||
      (flag.value().text != "n" && flag.value().text != "f")) {
    return Error{ErrorCode::SyntaxError, flag.value().offset, "Invalid XRef generation or flag"};
  }
  const auto type = flag.value().text == "n" ? XRefEntryType::InUse : XRefEntryType::Free;
  lexer.skip_whitespace_and_comments();
  return XRefEntry{type, offset.value(), static_cast<std::uint32_t>(generation.value())};
}

class XRefReader {
public:
  XRefReader(const Document& document, std::span<const std::byte> data, const ParseOptions& options,
             std::vector<Diagnostic>& diagnostics)
      : document_(document), data_(data), options_(options), diagnostics_(diagnostics) {}

  Result<XRefTable> read(std::size_t start);
  Result<XRefTable> recover();

private:
  Result<cos::CosDict> classic(std::size_t start);
  Result<cos::CosDict> binary(std::size_t start);
  Result<void> stream_entries(const cos::CosStream& stream, XRefTable& table);
  Result<void> merge_trailer(const cos::CosDict& dict, std::size_t start);
  Result<void> record(XRefTable& table, std::uint32_t number, XRefEntry entry, std::size_t offset);
  Result<cos::CosObject> scan_body(ByteReader& cursor, std::size_t start, bool indirect);
  Result<void> recover_stream(const cos::CosStream& stream);

  const Document& document_;
  std::span<const std::byte> data_;
  const ParseOptions& options_;
  std::vector<Diagnostic>& diagnostics_;
  XRefTable table_;
  std::unordered_map<std::string, std::size_t> trailer_keys_;
  bool exhausted_stream_search_ = false;
};

Result<void> XRefReader::record(XRefTable& table, std::uint32_t number, XRefEntry entry,
                                std::size_t offset) {
  if (entry.type != XRefEntryType::Compressed && !std::in_range<std::uint16_t>(entry.field2)) {
    return Error{ErrorCode::SyntaxError, offset, "XRef generation exceeds 65535"};
  }
  // Normal traversal is newest first. Recovery scans from the start of the file.
  const auto [it, inserted] = table.entries.try_emplace(number, entry);
  if (table.entries.size() > options_.limits.max_object_count) {
    return Error{ErrorCode::ContainerLimitExceeded, offset, "Too many distinct XRef entries"};
  }
  if (!inserted && table.used_recovery_scan) {
    it->second = entry;
  }
  return {};
}

Result<void> XRefReader::merge_trailer(const cos::CosDict& dict, std::size_t start) {
  const bool primary = !table_.used_recovery_scan && table_.xref_offsets.size() == 1;
  const bool stream = dict.get_name("Type") == "XRef";
  auto& entries = table_.trailer.entries;
  for (const auto& field : dict.entries) {
    // Only the latest primary section describes the current XRef layout.
    const auto& key = field.key;
    if (!primary && (key == "Prev" || key == "XRefStm" ||
                     (stream && (key == "Type" || key == "W" || key == "Index" || key == "Length" ||
                                 key == "Filter" || key == "DecodeParms")))) {
      continue;
    }
    if (key == "Size") {
      const auto size = field.value.as_int();
      if (!size || *size < 0) {
        if (table_.used_recovery_scan) {
          diagnostics_.push_back({start, "Ignored invalid trailer /Size during recovery"});
          continue;
        }
        return Error{ErrorCode::SyntaxError, start, "Invalid trailer /Size"};
      }
      if (std::cmp_greater(*size, options_.limits.max_object_count)) {
        return Error{ErrorCode::ContainerLimitExceeded, start,
                     "Trailer /Size exceeds object limit"};
      }
    }
    const auto [it, inserted] = trailer_keys_.try_emplace(field.key, entries.size());
    if (inserted) {
      if (entries.size() >= options_.limits.max_container_elements) {
        return Error{ErrorCode::ContainerLimitExceeded, start, "Too many merged trailer keys"};
      }
      entries.push_back(field);
    } else if (table_.used_recovery_scan) {
      entries[it->second].value = field.value;
    }
  }
  return {};
}

Result<cos::CosDict> XRefReader::classic(std::size_t start) {
  cos::Lexer lexer(ByteReader(data_, start + 4), options_, &diagnostics_);
  auto& reader = lexer.reader();
  if (!reader.peek() || !cos::is_pdf_whitespace(*reader.peek())) {
    return Error{ErrorCode::SyntaxError, start, "Expected 'xref' keyword"};
  }
  bool warned = false;
  std::size_t remaining = options_.limits.max_object_count;
  for (;;) {
    auto token = lexer.next_token();
    if (!token) {
      return token.error();
    }
    if (token.value().kind == cos::TokenKind::Keyword && token.value().text == "trailer") {
      break;
    }
    if (token.value().kind != cos::TokenKind::Integer ||
        !std::in_range<std::uint32_t>(token.value().int_value)) {
      return Error{ErrorCode::SyntaxError, token.value().offset,
                   "Expected XRef subsection or trailer"};
    }
    const auto first = static_cast<std::uint32_t>(token.value().int_value);
    auto count = unsigned_integer(lexer);
    if (!count) {
      return count.error();
    }
    if (count.value() > remaining || count.value() > std::uint64_t{kMaxNumber} + 1 - first) {
      return Error{ErrorCode::ContainerLimitExceeded, token.value().offset,
                   "XRef subsection too large"};
    }
    remaining -= static_cast<std::size_t>(count.value());
    if (!consume_eol(reader) && options_.mode == ParseMode::Strict) {
      return Error{ErrorCode::SyntaxError, reader.position(),
                   "Expected EOL after XRef subsection header"};
    }

    for (std::uint64_t i = 0; i < count.value(); ++i) {
      const auto pos = reader.position();
      auto entry = fixed_entry(reader);
      if (!entry) {
        if (options_.mode == ParseMode::Strict) {
          return Error{ErrorCode::SyntaxError, pos, "Expected a 20-byte XRef entry"};
        }
        auto relaxed = relaxed_entry(lexer);
        if (!relaxed) {
          return relaxed.error();
        }
        if (!warned) {
          diagnostics_.push_back({pos, "Accepted non-standard XRef entry spacing or widths"});
          warned = true;
        }
        entry = relaxed.value();
      }
      auto saved = record(table_, static_cast<std::uint32_t>(first + i), *entry, pos);
      if (!saved) {
        return saved.error();
      }
    }
  }
  cos::Parser parser(reader, options_, &diagnostics_);
  auto trailer = parser.parse_object();
  if (!trailer) {
    return trailer.error();
  }
  if (const auto* dict = trailer.value().as_dict()) {
    return *dict;
  }
  return Error{ErrorCode::SyntaxError, reader.position(), "Expected trailer dictionary"};
}

Result<void> XRefReader::stream_entries(const cos::CosStream& stream, XRefTable& table) {
  const auto& dict = stream.dict;
  const auto pos = stream.raw_offset;
  const auto size = dict.get_int("Size");
  if (!size || *size < 0) {
    return Error{ErrorCode::SyntaxError, pos, "Missing or invalid XRef /Size"};
  }
  if (std::cmp_greater(*size, options_.limits.max_object_count) ||
      std::cmp_greater(*size, std::uint64_t{kMaxNumber} + 1)) {
    return Error{ErrorCode::ContainerLimitExceeded, pos, "XRef /Size exceeds object limit"};
  }
  const auto* w = dict.get("W");
  const auto* widths = w ? w->as_array() : nullptr;
  std::array<unsigned, 3> fields{};
  if (!widths || widths->elements.size() != fields.size()) {
    return Error{ErrorCode::SyntaxError, pos, "XRef /W requires three widths"};
  }
  for (std::size_t i = 0; i < fields.size(); ++i) {
    const auto n = widths->elements[i].as_int();
    if (!n || *n < 0 || *n > 8) {
      return Error{ErrorCode::SyntaxError, pos, "XRef field width outside 0..8"};
    }
    fields[i] = static_cast<unsigned>(*n);
  }
  const auto stride = fields[0] + fields[1] + fields[2];
  if (stride == 0) {
    return Error{ErrorCode::SyntaxError, pos, "Empty XRef row"};
  }

  std::size_t total = 0;
  std::vector<std::pair<std::size_t, std::size_t>> ranges;
  if (const auto* index = dict.get("Index")) {
    const auto* array = index->as_array();
    if (!array || array->elements.size() % 2 != 0) {
      return Error{ErrorCode::SyntaxError, pos, "Expected pairs in XRef /Index"};
    }
    std::int64_t end = 0;
    for (std::size_t i = 0; i < array->elements.size(); i += 2) {
      const auto first = array->elements[i].as_int();
      const auto count = array->elements[i + 1].as_int();
      if (!first || !count || *first < 0 || *count < 0) {
        return Error{ErrorCode::SyntaxError, pos, "Invalid XRef /Index pair"};
      }
      if (std::cmp_greater(*count, options_.limits.max_object_count - total)) {
        return Error{ErrorCode::ContainerLimitExceeded, pos, "XRef /Index exceeds object limit"};
      }
      if (*first < end || *first > *size || *count > *size - *first) {
        return Error{ErrorCode::SyntaxError, pos, "Overlapping or out-of-range XRef /Index"};
      }
      end = *first + *count;
      total += static_cast<std::size_t>(*count);
      ranges.emplace_back(static_cast<std::size_t>(*first), static_cast<std::size_t>(*count));
    }
  } else {
    total = static_cast<std::size_t>(*size);
    ranges.emplace_back(0, total);
  }

  auto decoded = document_.decode_stream(stream);
  if (!decoded) {
    return decoded.error();
  }
  ByteReader rows(decoded.value());
  if (rows.size() / stride != total || rows.size() % stride != 0) {
    return Error{ErrorCode::SyntaxError, pos, "Decoded XRef length disagrees with /W and /Index"};
  }
  // The exact division check above bounds every field read, without multiplying
  // attacker-controlled row counts by the stride.
  const auto read_field = [&rows](unsigned width) {
    std::uint64_t n = 0;
    for (unsigned i = 0; i < width; ++i) {
      n = (n << 8U) | *rows.read_byte();
    }
    return n;
  };
  for (const auto& [first, count] : ranges) {
    for (std::size_t i = 0; i < count; ++i) {
      const auto type = fields[0] == 0 ? 1 : read_field(fields[0]);
      const auto a = read_field(fields[1]);
      const auto b = read_field(fields[2]);
      XRefEntry entry;
      // Unknown types act as null and must still hide entries from older revisions.
      if (type <= 2) {
        if (b > kMaxNumber || (type == 2 && a > kMaxNumber)) {
          return Error{ErrorCode::SyntaxError, pos, "XRef field out of range"};
        }
        entry = {static_cast<XRefEntryType>(type), a, static_cast<std::uint32_t>(b)};
      }
      auto saved = record(table, static_cast<std::uint32_t>(first + i), entry, pos);
      if (!saved) {
        return saved.error();
      }
    }
  }
  return {};
}

Result<cos::CosDict> XRefReader::binary(std::size_t start) {
  cos::Parser parser(ByteReader(data_, start), options_, &diagnostics_);
  auto object = parser.parse_indirect_object();
  if (!object) {
    return object.error();
  }
  const auto* stream = object.value().value.as_stream();
  if (object.value().byte_offset != start || !stream || stream->dict.get_name("Type") != "XRef") {
    return Error{ErrorCode::SyntaxError, start, "Expected XRef table or /Type /XRef stream"};
  }
  auto result = stream_entries(*stream, table_);
  if (!result) {
    return result.error();
  }
  table_.has_xref_streams = true;
  return stream->dict;
}

Result<XRefTable> XRefReader::read(std::size_t start) {
  std::unordered_set<std::size_t> visited;
  const auto visit = [&](std::size_t offset) -> Result<void> {
    if (!token_start(data_, offset)) {
      return Error{ErrorCode::SyntaxError, offset, "XRef offset inside a token"};
    }
    if (!visited.insert(offset).second) {
      return Error{ErrorCode::CycleDetected, offset, "Circular XRef section reference"};
    }
    table_.xref_offsets.push_back(offset);
    return {};
  };
  for (;;) {
    auto seen = visit(start);
    if (!seen) {
      return seen.error();
    }
    const bool is_classic = ByteReader(data_, start).starts_with("xref");
    auto section = is_classic ? classic(start) : binary(start);
    if (!section) {
      return section.error();
    }
    auto merged = merge_trailer(section.value(), start);
    if (!merged) {
      return merged.error();
    }

    // Read the hybrid supplement after classic entries but before older revisions.
    // Only the primary trailer controls traversal to the previous revision.
    if (is_classic && section.value().contains("XRefStm")) {
      const auto offset = section.value().get_int("XRefStm");
      if (!offset || *offset < 0 || std::cmp_greater_equal(*offset, data_.size())) {
        return Error{ErrorCode::SyntaxError, start, "Invalid /XRefStm offset"};
      }
      const auto supplement = static_cast<std::size_t>(*offset);
      seen = visit(supplement);
      if (!seen) {
        return seen.error();
      }
      auto hybrid = binary(supplement);
      if (!hybrid) {
        return hybrid.error();
      }
      merged = merge_trailer(hybrid.value(), supplement);
      if (!merged) {
        return merged.error();
      }
    }
    if (!section.value().contains("Prev")) {
      break;
    }
    const auto prev = section.value().get_int("Prev");
    if (!prev || *prev < 0 || std::cmp_greater_equal(*prev, data_.size())) {
      return Error{ErrorCode::SyntaxError, start, "Invalid /Prev offset"};
    }
    start = static_cast<std::size_t>(*prev);
  }

  // A shifted entry can be syntactically perfect. In lenient mode check just the
  // live headers so the scan can repair offsets before returning a document.
  if (options_.mode == ParseMode::Lenient) {
    for (const auto& [number, entry] : table_.entries) {
      if (entry.type != XRefEntryType::InUse) {
        continue;
      }
      if (entry.field1 >= data_.size()) {
        return Error{ErrorCode::SyntaxError, start, "Object offset outside file"};
      }
      const auto pos = static_cast<std::size_t>(entry.field1);
      cos::Lexer lexer(ByteReader(data_, pos), options_);
      auto obj = lexer.next_token();
      auto gen = lexer.next_token();
      auto keyword = lexer.next_token();
      if (!token_start(data_, pos) || !obj || !gen || !keyword || obj.value().offset != pos ||
          obj.value().kind != cos::TokenKind::Integer || obj.value().int_value != number ||
          gen.value().kind != cos::TokenKind::Integer || gen.value().int_value != entry.field2 ||
          keyword.value().kind != cos::TokenKind::Keyword || keyword.value().text != "obj") {
        return Error{ErrorCode::SyntaxError, pos, "XRef offset does not match object header"};
      }
    }
  }
  return std::move(table_);
}

// Recover compressed members only from a completely readable stream. Physical
// object definitions from the scan supply file offsets, even if all offsets in
// the original stream have shifted by a common prefix.
Result<void> XRefReader::recover_stream(const cos::CosStream& stream) {
  XRefTable decoded;
  auto parsed = stream_entries(stream, decoded);
  if (!parsed) {
    if (!recoverable(parsed.error().code)) {
      return parsed.error();
    }
    diagnostics_.push_back({stream.raw_offset, "Using only the damaged XRef stream dictionary"});
    return {};
  }
  for (const auto& [number, entry] : decoded.entries) {
    if (entry.type == XRefEntryType::Compressed) {
      auto added = record(table_, number, entry, stream.raw_offset);
      if (!added) {
        return added.error();
      }
    }
  }
  return {};
}

// An indirect or damaged /Length may be unavailable during discovery. Require
// both terminators before resuming the scan, avoiding partial matches in data.
bool skip_unknown_stream(ByteReader& cursor) {
  constexpr std::string_view kEndStream = "endstream";
  constexpr std::string_view kEndObject = "endobj";
  ByteReader search = cursor;
  while (!search.at_eof()) {
    if (search.starts_with(kEndStream) && token_start(search.data(), search.position())) {
      search.skip(kEndStream.size());
      if (const auto next = search.peek(); next && cos::is_pdf_regular(*next)) {
        continue;
      }
      cos::Lexer tail(search);
      tail.skip_whitespace_and_comments();
      auto& after = tail.reader();
      const auto next = after.peek_at(kEndObject.size());
      if (after.starts_with(kEndObject) && (!next || !cos::is_pdf_regular(*next))) {
        after.skip(kEndObject.size());
        cursor = after;
        return true;
      }
    } else {
      search.skip(1);
    }
  }
  return false;
}

Result<cos::CosObject> XRefReader::scan_body(ByteReader& cursor, std::size_t start, bool indirect) {
  if (indirect) {
    // The normal parser skips complete strings, comments and binary payloads
    // using their declared lengths, so embedded object markers stay invisible.
    cos::Parser parser(ByteReader(data_, start), options_);
    auto object = parser.parse_indirect_object();
    if (object) {
      cursor = parser.lexer().reader();
      return std::move(object.value().value);
    }
    if (!recoverable(object.error().code) || !cursor.starts_with("<<")) {
      return object.error();
    }
  }

  // Recover a trailer or just the dictionary of a damaged stream.
  cos::Parser parser(cursor, options_);
  auto body = parser.parse_object();
  if (body && body.value().is_dict()) {
    parser.lexer().skip_whitespace_and_comments();
    cursor = parser.lexer().reader();
    if (indirect && cursor.starts_with("stream") && !exhausted_stream_search_) {
      // If no marker remains, avoid rescanning the same tail for each damaged object.
      exhausted_stream_search_ = !skip_unknown_stream(cursor);
    }
  }
  return body;
}

Result<XRefTable> XRefReader::recover() {
  table_.used_recovery_scan = true;
  cos::Lexer lexer(ByteReader(data_, document_.summary().header.offset), options_);
  auto& cursor = lexer.reader();
  cos::Token first, second;
  for (;;) {
    lexer.skip_whitespace_and_comments();
    if (cursor.at_eof()) {
      break;
    }
    // Outside an object, skip stray delimiters individually. A broken string
    // in a damaged table must not swallow subsequent objects or the trailer.
    if (cos::is_pdf_delimiter(*cursor.peek())) {
      cursor.skip(1);
      first = second = {};
      continue;
    }
    auto next = lexer.next_token();
    if (!next) {
      if (!recoverable(next.error().code)) {
        return next.error();
      }
      first = second = {};
      continue;
    }
    auto& token = next.value();
    if (token.kind == cos::TokenKind::Integer) {
      first = std::move(second);
      second = std::move(token);
      continue;
    }
    const bool header = token.kind == cos::TokenKind::Keyword && token.text == "obj" &&
                        first.kind == cos::TokenKind::Integer && first.int_value > 0 &&
                        std::in_range<std::uint32_t>(first.int_value) &&
                        second.kind == cos::TokenKind::Integer &&
                        std::in_range<std::uint16_t>(second.int_value);
    if (header) {
      auto added =
          record(table_, static_cast<std::uint32_t>(first.int_value),
                 {XRefEntryType::InUse, first.offset, static_cast<std::uint32_t>(second.int_value)},
                 first.offset);
      if (!added) {
        return added.error();
      }
    }
    const auto start = header ? first.offset : token.offset;
    first = second = {};
    if (!header && token.text != "trailer") {
      continue;
    }
    lexer.skip_whitespace_and_comments();
    if (!header && !cursor.starts_with("<<")) {
      continue;
    }
    auto body = scan_body(cursor, start, header);
    if (!body) {
      if (!recoverable(body.error().code)) {
        return body.error();
      }
      continue;
    }
    const auto* stream = body.value().as_stream();
    const auto* dict = stream ? &stream->dict : body.value().as_dict();
    if (!dict || (header && dict->get_name("Type") != "XRef")) {
      continue;
    }
    table_.has_xref_streams |= header;
    auto merged = merge_trailer(*dict, start);
    if (!merged) {
      return merged.error();
    }
    if (stream) {
      auto recovered = recover_stream(*stream);
      if (!recovered) {
        return recovered.error();
      }
    }
  }
  if (table_.entries.empty()) {
    return Error{ErrorCode::NotFound, 0, "No objects found during XRef recovery"};
  }
  return std::move(table_);
}

}  // namespace

Result<void> Document::load_xref() {
  auto start = cos::Parser::find_startxref(data_, options_.mode);
  if (start) {
    summary_.startxref_offset = start.value();
  }
  auto result = start ? XRefReader(*this, data_, options_, diagnostics_).read(start.value())
                      : Result<XRefTable>(start.error());
  if (!result && options_.mode == ParseMode::Lenient && recoverable(result.error().code)) {
    diagnostics_.push_back(
        {result.error().offset, "Rebuilding XRef by scanning objects: " + result.error().message});
    result = XRefReader(*this, data_, options_, diagnostics_).recover();
  }
  if (!result) {
    return result.error();
  }
  xref_ = std::move(result.value());
  return {};
}

}  // namespace vellum::doc
