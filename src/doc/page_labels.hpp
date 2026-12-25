#pragma once

#include <optional>
#include <span>

#include "vellum/doc/document.hpp"

namespace vellum::doc::detail {

// Each index identifies the old page at that output position. Unrelated
// insertions (nullopt) get the default decimal label of the new position.
[[nodiscard]] Result<cos::CosObject> remap_page_labels(
    const Document& src, const cos::CosObject& tree,
    std::span<const std::optional<std::size_t>> indices);

}  // namespace vellum::doc::detail
