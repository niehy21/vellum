#pragma once

#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>

#include "vellum/doc/pages.hpp"

namespace vellum::doc::detail {

// Scoped to one document traversal. Load name and page indexes lazily.
struct DestinationCache {
  using Index = std::map<std::string, cos::CosObject, std::less<>>;
  std::optional<Index> names;
  std::optional<Index> legacy;
  std::map<cos::CosRef, std::size_t> indices;

  [[nodiscard]] Result<std::optional<Destination>> read(const Document& doc,
                                                        const cos::CosDict& item,
                                                        std::span<const PageInfo> pages = {});
};

// Resolve /Dest or a local GoTo action to its explicit destination array.
// A missing, external, or unknown destination yields the PDF null object.
[[nodiscard]] Result<cos::CosObject> outline_destination(const Document& doc,
                                                         const cos::CosDict& item,
                                                         DestinationCache* cache = nullptr);

[[nodiscard]] Result<cos::CosObject> destination_array(const Destination& destination,
                                                       std::span<const PageInfo> pages);

}  // namespace vellum::doc::detail
