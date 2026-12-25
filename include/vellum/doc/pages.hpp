#pragma once

/**
 * @file vellum/doc/pages.hpp
 * @ingroup vellum_doc
 * @brief Page tree traversal, box geometry, explicit destinations, rotation, cropping, and page insertion.
 */

#include <cstddef>
#include <optional>
#include <string_view>
#include <vector>

#include "vellum/doc/document.hpp"

namespace vellum::doc {

struct PageBox {
  double x0 = 0;
  double y0 = 0;
  double x1 = 0;
  double y1 = 0;

  bool operator==(const PageBox&) const = default;
};

struct PageInfo {
  std::size_t index = 0;
  cos::CosRef ref{};
  PageBox media_box{};
  std::optional<PageBox> crop_box;
  int rotate = 0;
};

/// Local explicit destination (ISO 32000-1 §12.3.2.2). The page is zero-based.
/// Positions are in PDF user space. An absent coordinate preserves that axis.
struct Destination {
  enum class FitMode { Fit, XYZ, FitH, FitV, FitR, FitB, FitBH, FitBV };

  std::size_t page = 0;
  FitMode mode = FitMode::Fit;
  std::optional<double> left{};
  std::optional<double> top{};
  std::optional<double> right{};
  std::optional<double> bottom{};
  std::optional<double> zoom{};  ///< Factor (1.5 = 150%). Zero or absent keeps the current zoom.

  bool operator==(const Destination&) const = default;
};

using FitMode = Destination::FitMode;

struct ResolvedPage {
  PageInfo info;
  // Inherited attributes are explicit but retain their original references.
  cos::CosDict dict;
};

[[nodiscard]] Result<ResolvedPage> resolve_page(const Document& doc, std::size_t page_index);
/// Resolve inherited page attributes for the entire document in a single tree walk.
[[nodiscard]] Result<std::vector<ResolvedPage>> resolve_pages(const Document& doc);
/// Decode /Contents with a newline between adjacent streams and a combined byte limit.
[[nodiscard]] Result<std::vector<std::byte>> page_content_bytes(const Document& doc,
                                                                const cos::CosDict& page);

/// Range notation is one-based. The result and all page indices in the API are
/// zero-based. Exclusions such as ,x2-4 apply to the preceding range.
/// :odd and :even select positions in the combined sequence.
[[nodiscard]] Result<std::vector<std::size_t>> parse_page_range(std::string_view spec,
                                                                std::size_t page_count);

/// Walk /Kids in document order, independent of potentially stale /Count values.
[[nodiscard]] Result<std::size_t> page_count(const Document& doc);
[[nodiscard]] Result<std::vector<PageInfo>> list_pages(const Document& doc);
/// Ordered stream references, including /Contents stored in an indirect array.
[[nodiscard]] Result<std::vector<cos::CosRef>> page_content_refs(const Document& doc,
                                                                 cos::CosRef page);
[[nodiscard]] Result<void> push_inherited_attributes_to_pages(Document& doc);

[[nodiscard]] Result<void> rotate_page(Document& doc, std::size_t page_index, int angle,
                                       bool relative = false);
[[nodiscard]] Result<void> set_page_box(Document& doc, std::size_t page_index,
                                        std::string_view box_name, PageBox box);
[[nodiscard]] Result<void> coalesce_page_contents(Document& doc, std::size_t page_index);
/// Insert an unrotated, empty page before insert_at. Passing the page count appends.
[[nodiscard]] Result<cos::CosRef> insert_blank_page(Document& doc, std::size_t insert_at,
                                                    PageBox media_box);

/// Install a balanced tree, creating the catalog if necessary. Existing leaves
/// retain their inherited attributes. Repeated references get distinct page objects.
[[nodiscard]] Result<void> rebuild_page_tree(Document& doc,
                                             const std::vector<cos::CosRef>& ordered_pages);

}  // namespace vellum::doc
