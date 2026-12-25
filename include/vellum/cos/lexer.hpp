#pragma once

/**
 * @file vellum/cos/lexer.hpp
 * @ingroup vellum_cos
 * @brief ISO 32000 COS lexical scanner supporting Strict and Lenient recovery modes.
 */

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "vellum/core/byte_reader.hpp"
#include "vellum/core/result.hpp"

namespace vellum::cos {

/// ISO 32000-2 §7.2.2 white-space bytes: NUL, HT, LF, FF, CR, SP.
constexpr bool is_pdf_whitespace(std::uint8_t b) noexcept {
  return b == 0x00 || b == 0x09 || b == 0x0A || b == 0x0C || b == 0x0D || b == 0x20;
}

/// ISO 32000-2 §7.2.2 delimiter bytes: ( ) < > [ ] { } / %
constexpr bool is_pdf_delimiter(std::uint8_t b) noexcept {
  switch (b) {
    case '(':
    case ')':
    case '<':
    case '>':
    case '[':
    case ']':
    case '{':
    case '}':
    case '/':
    case '%':
      return true;
    default:
      return false;
  }
}

constexpr bool is_pdf_regular(std::uint8_t b) noexcept {
  return !is_pdf_whitespace(b) && !is_pdf_delimiter(b);
}

enum class TokenKind {
  Eof,
  Integer,
  Real,
  Name,
  LiteralString,
  HexString,
  ArrayBegin,
  ArrayEnd,
  DictBegin,
  DictEnd,
  Keyword,
};

constexpr std::string_view token_kind_name(TokenKind kind) noexcept {
  switch (kind) {
    case TokenKind::Eof:
      return "Eof";
    case TokenKind::Integer:
      return "Integer";
    case TokenKind::Real:
      return "Real";
    case TokenKind::Name:
      return "Name";
    case TokenKind::LiteralString:
      return "LiteralString";
    case TokenKind::HexString:
      return "HexString";
    case TokenKind::ArrayBegin:
      return "ArrayBegin";
    case TokenKind::ArrayEnd:
      return "ArrayEnd";
    case TokenKind::DictBegin:
      return "DictBegin";
    case TokenKind::DictEnd:
      return "DictEnd";
    case TokenKind::Keyword:
      return "Keyword";
  }
  return "Unknown";
}

struct Token {
  TokenKind kind = TokenKind::Eof;
  std::size_t offset = 0;
  std::string text;
  std::int64_t int_value = 0;
  double real_value = 0.0;
};

class Lexer {
 public:
  explicit Lexer(ByteReader reader,
                 ParseOptions options = {},
                 std::vector<Diagnostic>* diagnostics = nullptr) noexcept
      : reader_(reader), options_(options), diagnostics_(diagnostics) {}

  [[nodiscard]] Result<Token> next_token();

  void skip_whitespace_and_comments() noexcept;
  void emit_diagnostic(std::size_t offset, std::string message);

  [[nodiscard]] ByteReader& reader() noexcept { return reader_; }
  [[nodiscard]] const ByteReader& reader() const noexcept { return reader_; }
  [[nodiscard]] const ParseOptions& options() const noexcept { return options_; }

 private:
  [[nodiscard]] Result<Token> lex_literal_string(std::size_t start_offset);
  [[nodiscard]] Result<Token> lex_hex_string(std::size_t start_offset);
  [[nodiscard]] Result<Token> lex_name(std::size_t start_offset);
  [[nodiscard]] Result<Token> lex_regular(std::size_t start_offset);
  ByteReader reader_;
  ParseOptions options_;
  std::vector<Diagnostic>* diagnostics_ = nullptr;
};

}  // namespace vellum::cos
