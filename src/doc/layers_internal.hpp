#pragma once

#include <map>
#include <optional>
#include <set>

#include "vellum/doc/layers.hpp"

namespace vellum::doc::detail {

using LayerStates = std::map<cos::CosRef, bool>;

/// One evaluation context for a page and its Forms, appearances, masks and
/// pattern cells. Do not retain in resource caches across visibility changes.
class OptionalContent {
public:
  OptionalContent(const Document& doc, const LayerStates& overrides)
      : doc_(doc), overrides_(overrides), remaining_(doc.limits().max_object_count) {}

  [[nodiscard]] Result<bool> visible(const cos::CosObject& membership);

private:
  Result<bool> evaluate(const cos::CosObject& value, std::size_t hops);
  Result<bool> membership(const cos::CosDict& dict, std::size_t hops);
  Result<bool> expression(const cos::CosArray& array, std::size_t hops);

  const Document& doc_;
  const LayerStates& overrides_;
  std::size_t remaining_;
  std::optional<LayerStates> states_;
  std::set<const void*> active_;
  LayerStates cache_;
};

}  // namespace vellum::doc::detail
