#pragma once

/**
 * @file vellum/cos/parser.hpp
 * @ingroup vellum_cos
 * @brief Recursive-descent COS object and indirect-object parser with nesting and size guards.
 */

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <span>
#include <vector>

#include "vellum/core/byte_reader.hpp"
#include "vellum/core/result.hpp"
#include "vellum/cos/lexer.hpp"
#include "vellum/cos/object.hpp"

namespace vellum::cos {

struct PdfHeader {
  int major = 0;
  int minor = 0;
  std::size_t offset = 0;
};

/// Optional callback used to resolve indirect `/Length` references when parsing stream objects.
using StreamLengthResolver = std::function<Result<std::int64_t>(CosRef)>;

class Parser {
 public:
  explicit Parser(ByteReader reader,
                  ParseOptions options = {},
                  std::vector<Diagnostic>* diagnostics = nullptr) noexcept
      : lexer_(reader, options, diagnostics), options_(options) {}

  /// Parses the next direct COS object (or indirect reference `N G R`).
  [[nodiscard]] Result<CosObject> parse_object();

  /// Parse a direct value starting with an already consumed token. For grammars
  /// such as content streams that forbid references, even inside containers.
  /// Does not read past the value, so the caller may resume using lexer().
  [[nodiscard]] Result<CosObject> parse_direct_object(Token first);

  /// Like parse_object(), but require that the bounded input contains only this object.
  [[nodiscard]] Result<CosObject> parse_single_object();

  /// Parses an indirect object definition `N G obj <value> [stream ... endstream] endobj`.
  [[nodiscard]] Result<IndirectObject> parse_indirect_object(
      const StreamLengthResolver& length_resolver = {});

  [[nodiscard]] Lexer& lexer() noexcept { return lexer_; }
  [[nodiscard]] const Lexer& lexer() const noexcept { return lexer_; }

  /// Parses `%PDF-X.Y` file header.
  [[nodiscard]] static Result<PdfHeader> parse_header(std::span<const std::byte> data,
                                                      ParseMode mode = ParseMode::Lenient);

  /// Scans backwards for `startxref` and returns the declared cross-reference byte offset.
  [[nodiscard]] static Result<std::size_t> find_startxref(std::span<const std::byte> data,
                                                          ParseMode mode = ParseMode::Lenient);

 private:
  [[nodiscard]] Result<Token> peek_token(std::size_t index);
  [[nodiscard]] Result<Token> consume_token();

  [[nodiscard]] Result<CosObject> parse_object_impl(std::size_t depth, bool allow_refs);
  [[nodiscard]] Result<CosObject> parse_array(std::size_t depth, std::size_t start_offset,
                                              bool allow_refs);
  [[nodiscard]] Result<CosObject> parse_dict(std::size_t depth, std::size_t start_offset,
                                             bool allow_refs);
  [[nodiscard]] Result<CosStream> parse_stream(CosDict dict,
                                               std::size_t stream_kw_offset,
                                               const StreamLengthResolver& length_resolver);
  void emit_diagnostic(std::size_t offset, std::string message);

  Lexer lexer_;
  ParseOptions options_;
  std::deque<Token> lookahead_;
  bool in_indirect_object_ = false;
};

}  // namespace vellum::cos
