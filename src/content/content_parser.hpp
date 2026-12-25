#pragma once

#include <string_view>

#include "vellum/content/content_stream.hpp"
#include "vellum/cos/parser.hpp"

namespace vellum::content::detail {

[[nodiscard]] bool is_valid_operator(std::string_view op);

[[nodiscard]] Result<InlineImageData> parse_inline_image(cos::Parser& parser,
                                                         const codec::CodecRegistry& codecs);

// The VM consumes instructions incrementally, sharing the remaining operation
// budget with each nested Form. The rewriter collects the same instructions.
[[nodiscard]] Result<std::optional<ContentOp>> next_op(cos::Parser& parser,
                                                       const codec::CodecRegistry& codecs,
                                                       std::size_t& remaining, std::size_t& offset);

}  // namespace vellum::content::detail
