#pragma once

/**
 * @file vellum/doc/assembly.hpp
 * @ingroup vellum_doc
 * @brief Multi-document page range parsing, merging, splitting, and Form XObject overlay/underlay composition.
 */

#include <cstddef>
#include <map>
#include <optional>
#include <vector>

#include "vellum/doc/pages.hpp"

namespace vellum::doc {

namespace detail {
class PageAssembly;
}

/// One copier per source/destination pair. Both documents must outlive the copier.
/// Shared dependencies retain their identity across calls.
class ForeignObjectCopier {
public:
  ForeignObjectCopier(const Document& src, Document& dst) : src_(src), dst_(dst) {}

  [[nodiscard]] Result<cos::CosRef> copy(cos::CosRef src_ref);
  /// Also handles direct containers, e.g. a page's inline /Resources dictionary.
  [[nodiscard]] Result<cos::CosObject> copy_object(const cos::CosObject& object);

private:
  friend class detail::PageAssembly;
  class Batch;
  const Document& src_;
  Document& dst_;
  std::map<cos::CosRef, cos::CosRef> copies_;
  // Set only during assembly, for local destinations that use a page number.
  std::optional<std::map<std::size_t, cos::CosRef>> selected_pages_;
};

struct PageSource {
  const Document* doc = nullptr;
  std::vector<std::size_t> page_indices;  // Zero-based, in output order. Repetitions are allowed.
};

/// Creates an unencrypted document. Local bookmarks point to the first occurrence of a page.
[[nodiscard]] Result<Document> assemble_pages(const std::vector<PageSource>& sources,
                                              const Document* metadata_source = nullptr);
[[nodiscard]] Result<std::vector<Document>> split_pages(const Document& src,
                                                        std::size_t pages_per_group = 1);

struct OverlayOptions {
  bool underlay = false;
  std::vector<std::size_t> to_pages;    // Empty selects all destination pages.
  std::vector<std::size_t> from_pages;  // Empty selects all stamp pages.
  bool repeat_last = true;              // Otherwise stop when the stamps run out.
};

/// Center each stamp within the visible destination box, preserving its aspect ratio.
[[nodiscard]] Result<void> apply_overlay(Document& dst, const Document& stamp_doc,
                                         const OverlayOptions& opts = {});

}  // namespace vellum::doc
