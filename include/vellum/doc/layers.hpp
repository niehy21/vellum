#pragma once

/**
 * @file vellum/doc/layers.hpp
 * @ingroup vellum_doc
 * @brief ISO 32000-1 §8.11 Optional Content Group (OCG) layer tree inspection.
 */

#include <cstddef>
#include <string>
#include <vector>

#include "vellum/doc/document.hpp"

namespace vellum::doc {

struct LayerInfo {
  cos::CosRef ref{};
  std::string name;  ///< UTF-8.
  bool visible = true;
  bool locked = false;
  std::size_t depth = 0;
  bool is_label = false;  ///< Non-interactive /Order heading with no reference.
};

/// Default configuration in depth-first display order. Groups omitted from
/// /Order are appended at the root in /OCGs order. A parent in the UI does
/// not implicitly change a child's visibility in the content stream.
[[nodiscard]] Result<std::vector<LayerInfo>> list_layers(const Document& doc);

}  // namespace vellum::doc
