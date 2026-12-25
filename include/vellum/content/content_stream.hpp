#pragma once

/**
 * @file vellum/content/content_stream.hpp
 * @ingroup vellum_content
 * @brief PDF content stream parser, operator AST, inline images, and serializer.
 */

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "vellum/doc/document.hpp"

namespace vellum::content {

struct InlineImageData {
  cos::CosDict dict;                // Expanded keys, color spaces and filters.
  std::vector<std::byte> raw_data;  // Encoded bytes, excluding ID/EI separators.
};

struct ContentOp {
  std::string op;
  std::vector<cos::CosObject> operands;
  std::optional<InlineImageData> inline_image;  // A complete image is one BI instruction.
  // Half-open byte span in the decoded stream, including operands. Synthetic
  // operators have an empty span. Serialization ignores these offsets.
  std::size_t begin_offset = 0;
  std::size_t end_offset = 0;
};

[[nodiscard]] Result<std::vector<ContentOp>> parse_content_stream(
    std::span<const std::byte> data, ParseOptions opts = {},
    const codec::CodecRegistry* codecs = nullptr, std::vector<Diagnostic>* diagnostics = nullptr);

[[nodiscard]] Result<std::vector<ContentOp>> parse_page_content_stream(const doc::Document& doc,
                                                                       cos::CosRef page_ref);

/// Canonical whitespace and COS spelling. The returned bytes may contain NULs.
[[nodiscard]] std::string serialize_content_ops(std::span<const ContentOp> ops);

}  // namespace vellum::content
