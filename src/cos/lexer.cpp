#include "vellum/cos/lexer.hpp"

#include <charconv>
#include <optional>
#include <string_view>

namespace vellum::cos {

namespace {

constexpr std::optional<std::uint8_t> hex_nibble(std::uint8_t b) noexcept {
  if (b >= '0' && b <= '9') {
    return static_cast<std::uint8_t>(b - '0');
  }
  if (b >= 'a' && b <= 'f') {
    return static_cast<std::uint8_t>(10 + (b - 'a'));
  }
  if (b >= 'A' && b <= 'F') {
    return static_cast<std::uint8_t>(10 + (b - 'A'));
  }
  return std::nullopt;
}

constexpr bool is_ascii_digit(std::uint8_t b) noexcept {
  return b >= '0' && b <= '9';
}

constexpr bool is_octal_digit(std::uint8_t b) noexcept {
  return b >= '0' && b <= '7';
}

enum class NumberKind {
  NotANumber,
  Integer,
  Real,
};

NumberKind classify_pdf_number(std::string_view raw) noexcept {
  if (raw.empty()) {
    return NumberKind::NotANumber;
  }
  std::size_t idx = 0;
  if (raw[idx] == '+' || raw[idx] == '-') {
    ++idx;
  }
  if (idx >= raw.size()) {
    return NumberKind::NotANumber;
  }

  bool saw_digit = false;
  bool saw_dot = false;
  for (; idx < raw.size(); ++idx) {
    const auto b = static_cast<std::uint8_t>(raw[idx]);
    if (is_ascii_digit(b)) {
      saw_digit = true;
    } else if (b == '.' && !saw_dot) {
      saw_dot = true;
    } else {
      return NumberKind::NotANumber;
    }
  }
  if (!saw_digit) {
    return NumberKind::NotANumber;
  }
  return saw_dot ? NumberKind::Real : NumberKind::Integer;
}

// classify_pdf_number has already excluded exponents and non-numeric spellings.
std::optional<double> parse_pdf_real(std::string_view raw) noexcept {
  if (raw.starts_with('+')) {
    raw.remove_prefix(1);
  }
  double value = 0;
  const char* end = raw.data() + raw.size();
  const auto [ptr, ec] = std::from_chars(raw.data(), end, value, std::chars_format::fixed);
  if (ec == std::errc{} && ptr == end) {
    return value;
  }
  // Preserve signed zero for decimal fractions smaller than the smallest subnormal.
  if (ec == std::errc::result_out_of_range && raw.find_first_not_of("-0") == raw.find('.')) {
    return raw.starts_with('-') ? -0.0 : 0.0;
  }
  return std::nullopt;
}

}  // namespace

void Lexer::emit_diagnostic(std::size_t offset, std::string message) {
  if (diagnostics_ && diagnostics_->size() < options_.limits.max_container_elements) {
    diagnostics_->push_back(Diagnostic{offset, std::move(message)});
  }
}

void Lexer::skip_whitespace_and_comments() noexcept {
  while (const auto byte_opt = reader_.peek()) {
    const std::uint8_t b = *byte_opt;
    if (is_pdf_whitespace(b)) {
      (void)reader_.read_byte();
      continue;
    }
    if (b == '%') {
      (void)reader_.read_byte();
      while (const auto c_opt = reader_.peek()) {
        if (*c_opt == '\r' || *c_opt == '\n') {
          break;
        }
        (void)reader_.read_byte();
      }
      continue;
    }
    break;
  }
}

Result<Token> Lexer::next_token() {
  skip_whitespace_and_comments();

  const std::size_t start_offset = reader_.position();
  const auto byte_opt = reader_.peek();
  if (!byte_opt) {
    return Token{TokenKind::Eof, start_offset, {}, 0, 0.0};
  }

  const std::uint8_t b = *byte_opt;
  switch (b) {
    case '[':
      (void)reader_.read_byte();
      return Token{TokenKind::ArrayBegin, start_offset, "[", 0, 0.0};
    case ']':
      (void)reader_.read_byte();
      return Token{TokenKind::ArrayEnd, start_offset, "]", 0, 0.0};
    case '<': {
      if (reader_.peek_at(1) == static_cast<std::uint8_t>('<')) {
        (void)reader_.skip(2);
        return Token{TokenKind::DictBegin, start_offset, "<<", 0, 0.0};
      }
      return lex_hex_string(start_offset);
    }
    case '>': {
      if (reader_.peek_at(1) == static_cast<std::uint8_t>('>')) {
        (void)reader_.skip(2);
        return Token{TokenKind::DictEnd, start_offset, ">>", 0, 0.0};
      }
      (void)reader_.read_byte();
      return Error{ErrorCode::LexError, start_offset, "Unexpected single '>' delimiter"};
    }
    case '(':
      return lex_literal_string(start_offset);
    case ')':
      (void)reader_.read_byte();
      return Error{ErrorCode::LexError, start_offset, "Unexpected unmatched ')' delimiter"};
    case '/':
      return lex_name(start_offset);
    case '{':
    case '}': {
      // PostScript function delimiters; return as Keyword for higher-level consumers.
      (void)reader_.read_byte();
      return Token{TokenKind::Keyword, start_offset, std::string(1, static_cast<char>(b)), 0, 0.0};
    }
    default:
      return lex_regular(start_offset);
  }
}

Result<Token> Lexer::lex_literal_string(std::size_t start_offset) {
  (void)reader_.read_byte();  // consume '('
  std::string out;
  std::size_t paren_depth = 1;

  while (const auto byte_opt = reader_.read_byte()) {
    const std::uint8_t b = *byte_opt;
    if (b == '(') {
      if (out.size() >= options_.limits.max_string_bytes) {
        return Error{ErrorCode::StringLimitExceeded, reader_.position(),
                     "Literal string exceeds max_string_bytes"};
      }
      ++paren_depth;
      out.push_back('(');
      continue;
    }
    if (b == ')') {
      --paren_depth;
      if (paren_depth == 0) {
        return Token{TokenKind::LiteralString, start_offset, std::move(out), 0, 0.0};
      }
      if (out.size() >= options_.limits.max_string_bytes) {
        return Error{ErrorCode::StringLimitExceeded, reader_.position(),
                     "Literal string exceeds max_string_bytes"};
      }
      out.push_back(')');
      continue;
    }
    if (b == '\r') {
      if (reader_.peek() == static_cast<std::uint8_t>('\n')) {
        (void)reader_.read_byte();
      }
      if (out.size() >= options_.limits.max_string_bytes) {
        return Error{ErrorCode::StringLimitExceeded, reader_.position(),
                     "Literal string exceeds max_string_bytes"};
      }
      out.push_back('\n');
      continue;
    }
    if (b == '\\') {
      const auto esc_opt = reader_.read_byte();
      if (!esc_opt) {
        return Error{ErrorCode::UnexpectedEof, reader_.position(),
                     "Unexpected EOF inside literal string escape"};
      }
      const std::uint8_t esc = *esc_opt;
      if (esc == '\r') {
        if (reader_.peek() == static_cast<std::uint8_t>('\n')) {
          (void)reader_.read_byte();
        }
        continue;  // line continuation
      }
      if (esc == '\n') {
        continue;  // line continuation
      }

      if (out.size() >= options_.limits.max_string_bytes) {
        return Error{ErrorCode::StringLimitExceeded, reader_.position(),
                     "Literal string exceeds max_string_bytes"};
      }

      switch (esc) {
        case 'n':
          out.push_back('\n');
          break;
        case 'r':
          out.push_back('\r');
          break;
        case 't':
          out.push_back('\t');
          break;
        case 'b':
          out.push_back('\b');
          break;
        case 'f':
          out.push_back('\f');
          break;
        case '(':
        case ')':
        case '\\':
          out.push_back(static_cast<char>(esc));
          break;
        default:
          if (is_octal_digit(esc)) {
            unsigned int octal_val = static_cast<unsigned int>(esc - '0');
            for (int k = 0; k < 2; ++k) {
              const auto next_opt = reader_.peek();
              if (!next_opt || !is_octal_digit(*next_opt)) {
                break;
              }
              (void)reader_.read_byte();
              octal_val = (octal_val << 3U) | static_cast<unsigned int>(*next_opt - '0');
            }
            out.push_back(static_cast<char>(octal_val & 0xFFU));
          } else {
            // ISO 32000-2 §7.3.4.2: reverse solidus before other chars is ignored.
            out.push_back(static_cast<char>(esc));
          }
          break;
      }
      continue;
    }

    if (out.size() >= options_.limits.max_string_bytes) {
      return Error{ErrorCode::StringLimitExceeded, reader_.position(),
                   "Literal string exceeds max_string_bytes"};
    }
    out.push_back(static_cast<char>(b));
  }

  return Error{ErrorCode::UnexpectedEof, start_offset, "Unterminated literal string"};
}

Result<Token> Lexer::lex_hex_string(std::size_t start_offset) {
  (void)reader_.read_byte();  // consume '<'
  std::string out;
  bool has_high = false;
  std::uint8_t high_nibble = 0;

  while (const auto byte_opt = reader_.read_byte()) {
    const std::uint8_t b = *byte_opt;
    if (b == '>') {
      if (has_high) {
        if (out.size() >= options_.limits.max_string_bytes) {
          return Error{ErrorCode::StringLimitExceeded, reader_.position(),
                       "Hex string exceeds max_string_bytes"};
        }
        out.push_back(static_cast<char>(static_cast<std::uint8_t>(high_nibble << 4U)));
      }
      return Token{TokenKind::HexString, start_offset, std::move(out), 0, 0.0};
    }
    if (is_pdf_whitespace(b)) {
      continue;
    }
    const auto nib = hex_nibble(b);
    if (!nib) {
      if (options_.mode == ParseMode::Strict) {
        return Error{ErrorCode::LexError, reader_.position() - 1,
                     "Invalid character inside hex string"};
      }
      emit_diagnostic(reader_.position() - 1, "Ignored invalid character inside hex string");
      continue;
    }
    if (!has_high) {
      high_nibble = *nib;
      has_high = true;
    } else {
      if (out.size() >= options_.limits.max_string_bytes) {
        return Error{ErrorCode::StringLimitExceeded, reader_.position(),
                     "Hex string exceeds max_string_bytes"};
      }
      const auto decoded = static_cast<std::uint8_t>((high_nibble << 4U) | *nib);
      out.push_back(static_cast<char>(decoded));
      has_high = false;
    }
  }

  return Error{ErrorCode::UnexpectedEof, start_offset, "Unterminated hex string"};
}

Result<Token> Lexer::lex_name(std::size_t start_offset) {
  (void)reader_.read_byte();  // consume '/'
  std::string out;

  while (const auto byte_opt = reader_.peek()) {
    const std::uint8_t b = *byte_opt;
    if (!is_pdf_regular(b)) {
      break;
    }
    (void)reader_.read_byte();

    if (out.size() >= options_.limits.max_string_bytes) {
      return Error{ErrorCode::StringLimitExceeded, reader_.position(),
                   "Name token exceeds max_string_bytes"};
    }

    if (b == '#') {
      const auto h1_opt = reader_.peek_at(0);
      const auto h2_opt = reader_.peek_at(1);
      const auto n1 = h1_opt ? hex_nibble(*h1_opt) : std::nullopt;
      const auto n2 = h2_opt ? hex_nibble(*h2_opt) : std::nullopt;
      if (n1 && n2) {
        (void)reader_.skip(2);
        const auto decoded = static_cast<std::uint8_t>((*n1 << 4U) | *n2);
        if (decoded == 0x00) {
          if (options_.mode == ParseMode::Strict) {
            return Error{ErrorCode::LexError, reader_.position() - 3,
                         "Null byte (#00) is forbidden in PDF Name"};
          }
          emit_diagnostic(reader_.position() - 3, "Accepted null byte (#00) in PDF Name");
        }
        out.push_back(static_cast<char>(decoded));
      } else {
        if (options_.mode == ParseMode::Strict) {
          return Error{ErrorCode::LexError, reader_.position() - 1,
                       "Invalid '#' hex escape inside PDF Name"};
        }
        emit_diagnostic(reader_.position() - 1, "Malformed '#' escape in Name; kept literally");
        out.push_back('#');
      }
    } else {
      out.push_back(static_cast<char>(b));
    }
  }

  return Token{TokenKind::Name, start_offset, std::move(out), 0, 0.0};
}

Result<Token> Lexer::lex_regular(std::size_t start_offset) {
  std::string raw;
  while (const auto byte_opt = reader_.peek()) {
    const std::uint8_t b = *byte_opt;
    if (!is_pdf_regular(b)) {
      break;
    }
    if (raw.size() >= options_.limits.max_string_bytes) {
      return Error{ErrorCode::StringLimitExceeded, reader_.position(),
                   "Regular token exceeds max_string_bytes"};
    }
    (void)reader_.read_byte();
    raw.push_back(static_cast<char>(b));
  }

  const NumberKind num_kind = classify_pdf_number(raw);
  if (num_kind == NumberKind::Integer) {
    // std::from_chars does not accept a leading '+' sign.
    const char* begin = raw.data() + ((raw[0] == '+') ? 1 : 0);
    const char* end = raw.data() + raw.size();
    std::int64_t val = 0;
    const auto [ptr, ec] = std::from_chars(begin, end, val);
    if (ec == std::errc{} && ptr == end) {
      return Token{TokenKind::Integer, start_offset, std::move(raw), val, 0.0};
    }
    if (options_.mode == ParseMode::Strict) {
      return Error{ErrorCode::LexError, start_offset, "Integer literal overflow"};
    }
    emit_diagnostic(start_offset, "Integer literal overflow; falling back to Real");
    if (const auto real_val = parse_pdf_real(raw)) {
      return Token{TokenKind::Real, start_offset, std::move(raw), 0, *real_val};
    }
    return Error{ErrorCode::LexError, start_offset, "Numeric literal overflow"};
  }

  if (num_kind == NumberKind::Real) {
    if (const auto real_val = parse_pdf_real(raw)) {
      return Token{TokenKind::Real, start_offset, std::move(raw), 0, *real_val};
    }
    return Error{ErrorCode::LexError, start_offset, "Invalid or overflowing real literal"};
  }

  return Token{TokenKind::Keyword, start_offset, std::move(raw), 0, 0.0};
}

}  // namespace vellum::cos
