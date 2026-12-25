#pragma once

/**
 * @file vellum/content/redactor.hpp
 * @ingroup vellum_content
 * @brief Permanent geometric content redactor intersecting text, paths, images, and annotations.
 */

#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <string>

#include "vellum/content/geometry.hpp"
#include "vellum/doc/document.hpp"

namespace vellum::content {

struct RedactionRegion {
  std::size_t page_index = 0;
  Rect area{};  // Visual PageText coordinates unless area_in_pdf_coords is set.
  bool area_in_pdf_coords = false;
  std::optional<std::array<double, 3>> fill_rgb = std::array<double, 3>{0.0, 0.0, 0.0};
  std::optional<std::string> overlay_text{};
};

struct RedactionSummary {
  std::size_t removed_glyphs = 0;
  std::size_t removed_paths = 0;
  std::size_t removed_images = 0;
  std::size_t removed_annotations = 0;
  std::size_t applied_regions = 0;
};

/// Changes are atomic. Save with Writer::write and garbage collection enabled
/// to discard superseded objects. Incremental saves retain the input bytes.
class Redactor {
public:
  [[nodiscard]] static Result<RedactionSummary> redact(doc::Document& doc,
                                                       std::span<const RedactionRegion> regions);
  [[nodiscard]] static Result<RedactionSummary> apply_redaction_annotations(doc::Document& doc);
};

}  // namespace vellum::content

namespace vellum {
namespace content_engine = content;
}
