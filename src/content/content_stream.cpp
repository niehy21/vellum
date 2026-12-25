#include "vellum/content/content_stream.hpp"

#include <algorithm>
#include <string_view>
#include <utility>

#include "content_parser.hpp"
#include "vellum/cos/serializer.hpp"
#include "vellum/doc/pages.hpp"

namespace vellum::content {
namespace detail {

bool is_valid_operator(std::string_view op) {
  // Keep extension operators for inspection and rewriting, but reject object
  // syntax, stray image delimiters, references and non-ASCII binary garbage.
  constexpr std::string_view reserved[] = {"true",      "false",  "null",      "R",       "obj",
                                           "endobj",    "stream", "endstream", "trailer", "xref",
                                           "startxref", "ID",     "EI"};
  return !op.empty() && std::ranges::none_of(reserved, [op](auto word) { return op == word; }) &&
         std::ranges::all_of(op, [](char c) {
           const auto b = static_cast<std::uint8_t>(c);
           return b >= 0x21 && b <= 0x7e && !cos::is_pdf_delimiter(b);
         });
}

Result<std::optional<ContentOp>> next_op(cos::Parser& parser, const codec::CodecRegistry& codecs,
                                         std::size_t& remaining, std::size_t& offset) {
  auto& lexer = parser.lexer();
  ContentOp result;
  for (;;) {
    auto token = lexer.next_token();
    if (!token) {
      return token.error();
    }
    auto& first = token.value();
    offset = first.offset;
    if (result.operands.empty()) {
      result.begin_offset = first.offset;
    }
    if (first.kind == cos::TokenKind::Eof) {
      if (!result.operands.empty()) {
        return Error{ErrorCode::UnexpectedEof, offset, "Content operands without an operator"};
      }
      return std::optional<ContentOp>{};
    }
    if (!remaining) {
      return Error{ErrorCode::ContainerLimitExceeded, offset, "Content operation limit exceeded"};
    }
    if (first.kind == cos::TokenKind::Keyword && first.text != "true" && first.text != "false" &&
        first.text != "null") {
      if (!is_valid_operator(first.text)) {
        return Error{ErrorCode::SyntaxError, offset, "Invalid content stream operator"};
      }
      result.op = std::move(first.text);
      if (result.op == "BI") {
        if (!result.operands.empty()) {
          return Error{ErrorCode::SyntaxError, offset, "Unexpected operands before BI"};
        }
        auto image = parse_inline_image(parser, codecs);
        if (!image) {
          return image.error();
        }
        result.inline_image = std::move(image.value());
      }
      --remaining;
      result.end_offset = lexer.reader().position();
      return std::optional<ContentOp>{std::move(result)};
    }
    if (result.operands.size() >= lexer.options().limits.max_container_elements) {
      return Error{ErrorCode::ContainerLimitExceeded, offset,
                   "Content operand stack limit exceeded"};
    }
    auto operand = parser.parse_direct_object(std::move(first));
    if (!operand) {
      return operand.error();
    }
    result.operands.push_back(std::move(operand.value()));
  }
}

}  // namespace detail

Result<std::vector<ContentOp>> parse_content_stream(std::span<const std::byte> data,
                                                    ParseOptions opts,
                                                    const codec::CodecRegistry* codecs,
                                                    std::vector<Diagnostic>* diagnostics) {
  if (data.size() > opts.limits.max_decompressed_bytes) {
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "Content stream exceeds byte limit"};
  }
  std::optional<codec::CodecRegistry> defaults;
  if (!codecs) {
    codecs = &defaults.emplace(codec::CodecRegistry::create_default());
  }
  cos::Parser parser(ByteReader(data), opts, diagnostics);
  std::size_t remaining = opts.limits.max_content_ops;
  std::size_t offset = 0;
  std::vector<ContentOp> ops;
  for (;;) {
    auto next = detail::next_op(parser, *codecs, remaining, offset);
    if (!next) {
      return next.error();
    }
    if (!next.value()) {
      return ops;
    }
    ops.push_back(std::move(*next.value()));
  }
}

Result<std::vector<ContentOp>> parse_page_content_stream(const doc::Document& doc,
                                                         cos::CosRef page_ref) {
  auto page = doc.resolve_object(page_ref);
  if (!page) {
    return page.error();
  }
  const auto* dict = page.value().as_dict();
  if (!dict) {
    return Error{ErrorCode::SyntaxError, 0, "Expected a page dictionary"};
  }
  auto data = doc::page_content_bytes(doc, *dict);
  if (!data) {
    return data.error();
  }
  std::vector<Diagnostic> diagnostics;
  auto ops = parse_content_stream(data.value(), {doc.parse_mode(), doc.limits()}, &doc.codecs(),
                                  &diagnostics);
  for (auto& warning : diagnostics) {
    doc.add_diagnostic(std::move(warning));
  }
  return ops;
}

std::string serialize_content_ops(std::span<const ContentOp> ops) {
  constexpr cos::SerializeOptions options{.preserve_string_syntax = true};
  std::string out;
  for (const auto& instruction : ops) {
    for (const auto& operand : instruction.operands) {
      out += cos::serialize_object(operand, options);
      out += ' ';
    }
    out += instruction.op;
    out += '\n';
    if (const auto& image = instruction.inline_image) {
      for (const auto& [key, value] : image->dict.entries) {
        out += cos::serialize_name(key);
        out += ' ';
        out += cos::serialize_object(value, options);
        out += '\n';
      }
      out += "ID\n";
      if (!image->raw_data.empty()) {
        out.append(reinterpret_cast<const char*>(image->raw_data.data()), image->raw_data.size());
      }
      out += "\nEI\n";
    }
  }
  return out;
}

}  // namespace vellum::content
