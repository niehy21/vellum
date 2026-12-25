#include "vellum/cos/parser.hpp"

#include <algorithm>
#include <limits>
#include <map>
#include <string>
#include <utility>

namespace vellum::cos {

void Parser::emit_diagnostic(std::size_t offset, std::string message) {
  lexer_.emit_diagnostic(offset, std::move(message));
}

Result<Token> Parser::peek_token(std::size_t index) {
  while (lookahead_.size() <= index) {
    const std::size_t saved_pos = lexer_.reader().position();
    auto tok_res = lexer_.next_token();
    if (!tok_res) {
      (void)lexer_.reader().seek(saved_pos);
      return tok_res.error();
    }
    lookahead_.push_back(std::move(tok_res.value()));
  }
  return lookahead_[index];
}

Result<Token> Parser::consume_token() {
  if (!lookahead_.empty()) {
    Token tok = std::move(lookahead_.front());
    lookahead_.pop_front();
    return tok;
  }
  return lexer_.next_token();
}

Result<CosObject> Parser::parse_object() {
  return parse_object_impl(0, true);
}

Result<CosObject> Parser::parse_direct_object(Token first) {
  lookahead_.push_front(std::move(first));
  return parse_object_impl(0, false);
}

Result<CosObject> Parser::parse_single_object() {
  auto object = parse_object();
  if (!object) {
    return object.error();
  }
  // Integer/reference lookahead may already have buffered the next token.
  auto end = consume_token();
  if (!end) {
    return end.error();
  }
  if (end.value().kind != TokenKind::Eof) {
    return Error{ErrorCode::SyntaxError, end.value().offset, "Unexpected data after COS object"};
  }
  return object;
}

Result<CosObject> Parser::parse_object_impl(std::size_t depth, bool allow_refs) {
  if (depth > options_.limits.max_nesting_depth) {
    return Error{ErrorCode::NestingDepthExceeded, lexer_.reader().position(),
                 "COS object nesting depth exceeded SecurityLimits::max_nesting_depth"};
  }

  auto tok_res = consume_token();
  if (!tok_res) {
    return tok_res.error();
  }
  Token tok = std::move(tok_res.value());

  switch (tok.kind) {
    case TokenKind::Eof:
      return Error{ErrorCode::UnexpectedEof, tok.offset, "Unexpected EOF while parsing COS object"};
    case TokenKind::Integer: {
      // Check two-token lookahead for indirect reference pattern: `N G R`.
      constexpr auto kMaxObjNum =
          static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max());
      constexpr auto kMaxGenNum =
          static_cast<std::int64_t>(std::numeric_limits<std::uint16_t>::max());

      if (allow_refs && tok.int_value >= 0 && tok.int_value <= kMaxObjNum) {
        auto gen_res = peek_token(0);
        if (gen_res && gen_res.value().kind == TokenKind::Integer &&
            gen_res.value().int_value >= 0 && gen_res.value().int_value <= kMaxGenNum) {
          auto r_res = peek_token(1);
          if (r_res && r_res.value().kind == TokenKind::Keyword && r_res.value().text == "R") {
            const auto gen_val = static_cast<std::uint16_t>(gen_res.value().int_value);
            (void)consume_token();  // G
            (void)consume_token();  // R
            return CosObject::make_ref(static_cast<std::uint32_t>(tok.int_value), gen_val);
          }
        }
      }
      return CosObject::make_int(tok.int_value);
    }
    case TokenKind::Real:
      return CosObject::make_real(tok.real_value);
    case TokenKind::Name:
      return CosObject::make_name(std::move(tok.text));
    case TokenKind::LiteralString:
    case TokenKind::HexString:
      return CosObject(CosString{std::move(tok.text), tok.kind == TokenKind::HexString,
                                 in_indirect_object_ ? tok.offset : std::string::npos});
    case TokenKind::ArrayBegin:
      return parse_array(depth + 1, tok.offset, allow_refs);
    case TokenKind::DictBegin:
      return parse_dict(depth + 1, tok.offset, allow_refs);
    case TokenKind::Keyword:
      if (tok.text == "null") {
        return CosObject::make_null();
      }
      if (tok.text == "true") {
        return CosObject::make_bool(true);
      }
      if (tok.text == "false") {
        return CosObject::make_bool(false);
      }
      return Error{ErrorCode::SyntaxError, tok.offset, "Unexpected keyword '" + tok.text + "'"};
    case TokenKind::ArrayEnd:
      return Error{ErrorCode::SyntaxError, tok.offset, "Unexpected ']' outside array"};
    case TokenKind::DictEnd:
      return Error{ErrorCode::SyntaxError, tok.offset, "Unexpected '>>' outside dictionary"};
  }

  return Error{ErrorCode::SyntaxError, tok.offset, "Unrecognized token"};
}

Result<CosObject> Parser::parse_array(std::size_t depth, std::size_t start_offset, bool allow_refs) {
  if (depth > options_.limits.max_nesting_depth) {
    return Error{ErrorCode::NestingDepthExceeded, start_offset,
                 "Array nesting depth exceeded SecurityLimits::max_nesting_depth"};
  }

  CosArray arr;
  for (;;) {
    auto next_res = peek_token(0);
    if (!next_res) {
      return next_res.error();
    }
    if (next_res.value().kind == TokenKind::ArrayEnd) {
      (void)consume_token();
      return CosObject::make_array(std::move(arr));
    }
    if (next_res.value().kind == TokenKind::Eof) {
      return Error{ErrorCode::UnexpectedEof, start_offset, "Unterminated COS array"};
    }
    if (arr.elements.size() >= options_.limits.max_container_elements) {
      return Error{ErrorCode::ContainerLimitExceeded, next_res.value().offset,
                   "Array element count exceeded max_container_elements"};
    }

    auto elem_res = parse_object_impl(depth, allow_refs);
    if (!elem_res) {
      return elem_res.error();
    }
    arr.elements.push_back(std::move(elem_res.value()));
  }
}

Result<CosObject> Parser::parse_dict(std::size_t depth, std::size_t start_offset, bool allow_refs) {
  if (depth > options_.limits.max_nesting_depth) {
    return Error{ErrorCode::NestingDepthExceeded, start_offset,
                 "Dictionary nesting depth exceeded SecurityLimits::max_nesting_depth"};
  }

  CosDict dict;
  // Count input pairs, including duplicates. Index the raw keys so even a prior null
  // value participates in duplicate detection without rescanning the dictionary.
  std::size_t pairs = 0;
  std::map<std::string, std::size_t> indices;
  for (;;) {
    auto key_res = consume_token();
    if (!key_res) {
      return key_res.error();
    }
    Token key_tok = std::move(key_res.value());
    if (key_tok.kind == TokenKind::DictEnd) {
      return CosObject::make_dict(std::move(dict));
    }
    if (key_tok.kind == TokenKind::Eof) {
      return Error{ErrorCode::UnexpectedEof, start_offset, "Unterminated COS dictionary"};
    }
    if (key_tok.kind != TokenKind::Name) {
      return Error{ErrorCode::SyntaxError, key_tok.offset,
                   "Expected PDF Name as dictionary key"};
    }
    if (pairs >= options_.limits.max_container_elements) {
      return Error{ErrorCode::ContainerLimitExceeded, key_tok.offset,
                   "Dictionary entry count exceeded max_container_elements"};
    }
    ++pairs;

    auto val_res = parse_object_impl(depth, allow_refs);
    if (!val_res) {
      return val_res.error();
    }

    const auto [it, inserted] = indices.try_emplace(key_tok.text, dict.entries.size());
    if (!inserted) {
      if (options_.mode == ParseMode::Strict) {
        return Error{ErrorCode::SyntaxError, key_tok.offset,
                     "Duplicate dictionary key '/" + key_tok.text + "' in Strict mode"};
      }
      emit_diagnostic(key_tok.offset,
                      "Duplicate dictionary key '/" + key_tok.text + "'; last value wins");
      dict.entries[it->second].value = std::move(val_res.value());
    } else {
      dict.entries.push_back({std::move(key_tok.text), std::move(val_res.value())});
    }
  }
}

Result<CosStream> Parser::parse_stream(CosDict dict,
                                       std::size_t stream_kw_offset,
                                       const StreamLengthResolver& length_resolver) {
  ByteReader& reader = lexer_.reader();

  // ISO 32000-2 §7.3.8.1: `stream` keyword must be followed by CRLF or LF (never lone CR in Strict).
  // Some writers leave spaces before the EOL. Do not eat payload bytes if no EOL follows.
  if (options_.mode == ParseMode::Lenient) {
    const auto start = reader.position();
    while (reader.peek() == ' ' || reader.peek() == '\t') {
      (void)reader.read_byte();
    }
    if (reader.peek() != '\r' && reader.peek() != '\n') {
      (void)reader.seek(start);
    } else if (reader.position() != start) {
      emit_diagnostic(start, "Skipped whitespace before stream EOL");
    }
  }
  const auto eol1 = reader.peek();
  if (!eol1) {
    return Error{ErrorCode::UnexpectedEof, stream_kw_offset,
                 "Unexpected EOF immediately after 'stream' keyword"};
  }
  if (*eol1 == '\r') {
    (void)reader.read_byte();
    if (reader.peek() == static_cast<std::uint8_t>('\n')) {
      (void)reader.read_byte();
    } else if (options_.mode == ParseMode::Strict) {
      return Error{ErrorCode::SyntaxError, reader.position(),
                   "Lone CR after 'stream' keyword is forbidden in Strict mode"};
    } else {
      emit_diagnostic(reader.position(), "Lone CR after 'stream' keyword accepted in Lenient mode");
    }
  } else if (*eol1 == '\n') {
    (void)reader.read_byte();
  } else {
    if (options_.mode == ParseMode::Strict) {
      return Error{ErrorCode::SyntaxError, reader.position(),
                   "Missing EOL immediately after 'stream' keyword"};
    }
    emit_diagnostic(reader.position(), "Missing EOL after 'stream' keyword");
  }

  const CosObject* length_obj = dict.get("Length");
  if (length_obj == nullptr) {
    return Error{ErrorCode::InvalidStreamLength, stream_kw_offset,
                 "Stream dictionary is missing required /Length entry"};
  }

  std::int64_t declared_length = -1;
  if (const auto direct_len = length_obj->as_int()) {
    declared_length = *direct_len;
  } else if (const auto len_ref = length_obj->as_ref()) {
    if (!length_resolver) {
      return Error{ErrorCode::InvalidStreamLength, stream_kw_offset,
                   "Indirect /Length requires a StreamLengthResolver callback"};
    }
    auto resolved = length_resolver(*len_ref);
    if (!resolved) {
      return resolved.error();
    }
    declared_length = resolved.value();
  } else {
    return Error{ErrorCode::InvalidStreamLength, stream_kw_offset,
                 "Stream /Length must be an integer or indirect reference"};
  }

  if (declared_length < 0) {
    return Error{ErrorCode::InvalidStreamLength, stream_kw_offset,
                 "Stream /Length cannot be negative"};
  }

  const std::size_t raw_offset = reader.position();
  if (std::cmp_greater(declared_length, reader.remaining())) {
    return Error{ErrorCode::InvalidStreamLength, raw_offset,
                 "Stream /Length exceeds remaining buffer size"};
  }

  const auto stream_len = static_cast<std::size_t>(declared_length);
  (void)reader.skip(stream_len);

  // Only one optional EOL may separate the declared data from endstream.
  // Normal tokenization would silently discard extra spaces, comments or blank lines.
  if (reader.peek() == '\r') {
    (void)reader.read_byte();
    if (reader.peek() == '\n') {
      (void)reader.read_byte();
    }
  } else if (reader.peek() == '\n') {
    (void)reader.read_byte();
  }
  if (const auto next = reader.peek(); next && (is_pdf_whitespace(*next) || *next == '%')) {
    if (options_.mode == ParseMode::Strict) {
      return Error{ErrorCode::InvalidStreamLength, reader.position(),
                   "Unexpected bytes between stream payload and endstream"};
    }
    emit_diagnostic(reader.position(), "Skipped extra whitespace or comments before endstream");
  }

  auto endstream_res = consume_token();
  if (!endstream_res) {
    return endstream_res.error();
  }
  if (endstream_res.value().kind != TokenKind::Keyword ||
      endstream_res.value().text != "endstream") {
    return Error{ErrorCode::SyntaxError, endstream_res.value().offset,
                 "Expected 'endstream' keyword after stream payload"};
  }

  CosStream stream;
  stream.dict = std::move(dict);
  stream.raw_offset = raw_offset;
  stream.raw_length = stream_len;
  return stream;
}

Result<IndirectObject> Parser::parse_indirect_object(const StreamLengthResolver& length_resolver) {
  auto obj_num_res = consume_token();
  if (!obj_num_res) {
    return obj_num_res.error();
  }
  const Token obj_num_tok = std::move(obj_num_res.value());
  constexpr auto kMaxObjNum =
      static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max());
  if (obj_num_tok.kind != TokenKind::Integer || obj_num_tok.int_value <= 0 ||
      obj_num_tok.int_value > kMaxObjNum) {
    return Error{ErrorCode::SyntaxError, obj_num_tok.offset,
                 "Expected positive integer object number"};
  }

  auto gen_num_res = consume_token();
  if (!gen_num_res) {
    return gen_num_res.error();
  }
  const Token gen_num_tok = std::move(gen_num_res.value());
  constexpr auto kMaxGenNum =
      static_cast<std::int64_t>(std::numeric_limits<std::uint16_t>::max());
  if (gen_num_tok.kind != TokenKind::Integer || gen_num_tok.int_value < 0 ||
      gen_num_tok.int_value > kMaxGenNum) {
    return Error{ErrorCode::SyntaxError, gen_num_tok.offset,
                 "Expected valid generation number (0..65535)"};
  }

  auto obj_kw_res = consume_token();
  if (!obj_kw_res) {
    return obj_kw_res.error();
  }
  if (obj_kw_res.value().kind != TokenKind::Keyword || obj_kw_res.value().text != "obj") {
    return Error{ErrorCode::SyntaxError, obj_kw_res.value().offset, "Expected 'obj' keyword"};
  }

  in_indirect_object_ = true;
  auto body_res = parse_object();
  in_indirect_object_ = false;
  if (!body_res) {
    return body_res.error();
  }
  CosObject body = std::move(body_res.value());

  // Check if dictionary is followed by `stream`.
  if (body.is_dict()) {
    auto next_res = peek_token(0);
    if (!next_res) {
      return next_res.error();
    }
    if (next_res.value().kind == TokenKind::Keyword && next_res.value().text == "stream") {
      const Token stream_tok = consume_token().value();
      CosDict dict_copy = *body.as_dict();
      auto stream_res = parse_stream(std::move(dict_copy), stream_tok.offset, length_resolver);
      if (!stream_res) {
        return stream_res.error();
      }
      body = CosObject::make_stream(std::move(stream_res.value()));
    }
  }

  auto endobj_res = consume_token();
  if (!endobj_res) {
    return endobj_res.error();
  }
  if (endobj_res.value().kind != TokenKind::Keyword || endobj_res.value().text != "endobj") {
    return Error{ErrorCode::SyntaxError, endobj_res.value().offset, "Expected 'endobj' keyword"};
  }

  IndirectObject ind;
  ind.ref = CosRef{static_cast<std::uint32_t>(obj_num_tok.int_value),
                   static_cast<std::uint16_t>(gen_num_tok.int_value)};
  ind.value = std::move(body);
  ind.byte_offset = obj_num_tok.offset;
  return ind;
}

Result<PdfHeader> Parser::parse_header(std::span<const std::byte> data, ParseMode mode) {
  constexpr std::string_view kPrefix = "%PDF-";
  const std::size_t max_scan =
      (mode == ParseMode::Strict) ? 0 : std::min<std::size_t>(data.size(), 1024);

  ByteReader reader(data);
  for (std::size_t offset = 0; offset <= max_scan; ++offset) {
    if (!reader.seek(offset)) {
      break;
    }
    if (!reader.starts_with(kPrefix)) {
      continue;
    }
    const auto major_b = reader.peek_at(kPrefix.size());
    const auto dot_b = reader.peek_at(kPrefix.size() + 1);
    const auto minor_b = reader.peek_at(kPrefix.size() + 2);
    const auto after_version = reader.peek_at(kPrefix.size() + 3);
    if (mode == ParseMode::Strict && after_version && *after_version != '\r' &&
        *after_version != '\n') {
      continue;
    }
    if (major_b && dot_b && minor_b && *major_b >= '0' && *major_b <= '9' && *dot_b == '.' &&
        *minor_b >= '0' && *minor_b <= '9') {
      return PdfHeader{static_cast<int>(*major_b - '0'), static_cast<int>(*minor_b - '0'), offset};
    }
  }

  return Error{ErrorCode::InvalidHeader, 0, "Valid '%PDF-X.Y' header not found"};
}

Result<std::size_t> Parser::find_startxref(std::span<const std::byte> data, ParseMode mode) {
  constexpr std::string_view kKeyword = "startxref";
  ByteReader reader(data);

  const auto begin = mode == ParseMode::Strict && data.size() > 1024 ? data.size() - 1024 : 0;
  auto tail = data.subspan(begin);
  for (;;) {
    const auto pos = ByteReader(tail).find_last(kKeyword);
    if (!pos) {
      return Error{ErrorCode::NotFound, 0, "'startxref' marker not found near end of file"};
    }
    // A trailing comment or a longer word containing "startxref" is not a trailer.
    const auto start = begin + *pos;
    auto line = start;
    while (line > 0 && (data[line - 1] == std::byte{' '} || data[line - 1] == std::byte{'\t'})) {
      --line;
    }
    (void)reader.seek(start + kKeyword.size());
    if ((line == 0 || data[line - 1] == std::byte{'\r'} || data[line - 1] == std::byte{'\n'}) &&
        (reader.at_eof() || is_pdf_whitespace(*reader.peek()))) {
      break;
    }
    tail = tail.first(*pos);
  }

  Lexer lex(reader, ParseOptions{mode, {}});
  auto offset_tok = lex.next_token();
  if (!offset_tok) {
    return offset_tok.error();
  }
  if (offset_tok.value().kind != TokenKind::Integer || offset_tok.value().int_value < 0) {
    return Error{ErrorCode::SyntaxError, offset_tok.value().offset,
                 "Expected non-negative integer offset after 'startxref'"};
  }

  if (std::cmp_greater_equal(offset_tok.value().int_value, data.size())) {
    return Error{ErrorCode::SyntaxError, offset_tok.value().offset,
                 "startxref offset points outside file bounds"};
  }
  return static_cast<std::size_t>(offset_tok.value().int_value);
}

}  // namespace vellum::cos
