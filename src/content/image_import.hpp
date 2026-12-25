#pragma once

#include <utility>

#include "vellum/doc/document.hpp"

namespace vellum::content::detail {

/// Read dimensions for a placement preview without inflating pixel data.
[[nodiscard]] Result<std::pair<unsigned, unsigned>> page_image_size(
    std::span<const std::byte> bytes, const SecurityLimits& limits = {});

[[nodiscard]] Result<cos::CosRef> import_page_image(doc::Document& doc,
                                                    std::span<const std::byte> bytes);

}  // namespace vellum::content::detail
