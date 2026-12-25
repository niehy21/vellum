#include "vellum/doc/layers.hpp"

#include <algorithm>
#include <set>
#include <string_view>
#include <utility>

#include "doc_util.hpp"
#include "layers_internal.hpp"

namespace vellum::doc {
namespace {

using cos::CosArray;
using cos::CosDict;
using cos::CosObject;
using cos::CosRef;
using detail::lookup;

Error invalid(std::string message) {
  return {ErrorCode::SyntaxError, 0, std::move(message)};
}

Error too_many() {
  return {ErrorCode::ContainerLimitExceeded, 0, "Optional content element limit exceeded"};
}

Error too_deep() {
  return {ErrorCode::NestingDepthExceeded, 0, "Optional content nesting limit exceeded"};
}

// Bound the native call stack even for applications that disable parser limits.
bool within_depth(const SecurityLimits& limits, std::size_t depth, std::size_t hops) {
  return depth < std::min<std::size_t>(128, limits.max_nesting_depth) &&
         hops <= limits.max_indirect_hops;
}

struct Configuration {
  CosObject groups;
  CosObject defaults;
  detail::LayerStates states;
};

template <typename Visit>
Result<void> group_refs(const Document& doc, const CosObject& object, Visit visit) {
  if (object.is_null()) {
    return {};
  }
  const auto* array = object.as_array();
  if (!array) {
    return invalid("Expected an array of optional content groups");
  }
  if (array->elements.size() >
      std::min(doc.limits().max_container_elements, doc.limits().max_object_count)) {
    return too_many();
  }
  for (const auto& item : array->elements) {
    // ISO 32000-1 §8.11.2.1 requires an indirect reference for every OCG.
    if (const auto ref = item.as_ref()) {
      visit(*ref);
    } else if (doc.parse_mode() == ParseMode::Strict) {
      return invalid("Expected an indirect optional content group");
    }
  }
  return {};
}

Result<Configuration> configuration(const Document& doc) {
  Configuration config;
  auto root = lookup(doc, doc.trailer(), "Root");
  if (!root) {
    return root.error();
  }
  if (!root.value().is_dict()) {
    return config;
  }
  auto properties = lookup(doc, *root.value().as_dict(), "OCProperties");
  if (!properties) {
    return properties.error();
  }
  const auto* dict = properties.value().as_dict();
  if (!dict) {
    return config;
  }
  auto groups = lookup(doc, *dict, "OCGs");
  auto defaults = lookup(doc, *dict, "D");
  if (!groups || !defaults) {
    return !groups ? groups.error() : defaults.error();
  }
  config.groups = std::move(groups.value());
  config.defaults = std::move(defaults.value());
  const CosDict empty;
  const auto& d = config.defaults.is_dict() ? *config.defaults.as_dict() : empty;
  auto base = lookup(doc, d, "BaseState");
  if (!base) {
    return base.error();
  }
  // At initial open there is no preceding configuration. ON is the PDF
  // default, including a missing /BaseState or /Unchanged on first use.
  const auto* name = base.value().as_name();
  const bool on = !name || name->value != "OFF";
  auto read = group_refs(doc, config.groups, [&](CosRef ref) { config.states.emplace(ref, on); });
  if (!read) {
    return read.error();
  }
  for (const std::string_view key : {"ON", "OFF"}) {
    auto exceptions = lookup(doc, d, key);
    if (!exceptions) {
      return exceptions.error();
    }
    auto apply = group_refs(doc, exceptions.value(), [&](CosRef ref) {
      if (auto it = config.states.find(ref); it != config.states.end()) {
        it->second = key == "ON";
      }
    });
    if (!apply) {
      return apply.error();
    }
  }
  return config;
}

class LayerTree {
public:
  LayerTree(const Document& doc, const Configuration& config) : doc_(doc), config_(config) {}

  Result<std::vector<LayerInfo>> read() {
    if (const auto* d = config_.defaults.as_dict()) {
      auto locked = lookup(doc_, *d, "Locked");
      if (!locked) {
        return locked.error();
      }
      auto read_locked = group_refs(doc_, locked.value(), [&](CosRef ref) {
        if (config_.states.contains(ref)) {
          locked_.insert(ref);
        }
      });
      if (!read_locked) {
        return read_locked.error();
      }
      if (const auto* order = d->get("Order")) {
        auto value = doc_.dereference(*order);
        if (!value) {
          return value.error();
        }
        if (const auto* array = value.value().as_array()) {
          if (auto status = walk(*array, 0, false, order->is_ref()); !status) {
            return status.error();
          }
        }
      }
    }
    if (const auto* groups = config_.groups.as_array()) {
      for (const auto& item : groups->elements) {
        if (auto ref = item.as_ref(); ref && !listed_.contains(*ref)) {
          if (auto status = group(*ref, 0); !status) {
            return status.error();
          }
        }
      }
    }
    return std::move(rows_);
  }

private:
  Result<void> append(LayerInfo row) {
    if (rows_.size() >= doc_.limits().max_container_elements) {
      return too_many();
    }
    if (row.name.size() > bytes_) {
      return Error{ErrorCode::DecompressionLimitExceeded, 0, "Layer names exceed byte limit"};
    }
    bytes_ -= row.name.size();
    rows_.push_back(std::move(row));
    return {};
  }

  Result<void> group(CosRef ref, std::size_t depth) {
    auto object = doc_.dereference(CosObject(ref));
    if (!object) {
      return object.error();
    }
    const auto* dict = object.value().as_dict();
    if (!dict) {
      return invalid("Expected an optional content group dictionary");
    }
    auto name = detail::text_field(doc_, *dict, "Name");
    if (!name) {
      return name.error();
    }
    listed_.insert(ref);
    return append({ref, std::move(name.value()).value_or(""), config_.states.at(ref),
                   locked_.contains(ref), depth});
  }

  Result<void> walk(const CosArray& array, std::size_t depth, bool after_group, std::size_t hops) {
    if (!within_depth(doc_.limits(), active_.size(), hops)) {
      return too_deep();
    }
    if (!active_.insert(&array).second) {
      return Error{ErrorCode::CycleDetected, 0, "Cycle in optional content /Order"};
    }
    if (array.elements.size() > remaining_) {
      return too_many();
    }
    remaining_ -= array.elements.size();
    // A leading text label heads its own subtree. An unlabeled array after
    // an OCG lists that group's children. Adjacent arrays are siblings.
    bool previous_group = false;
    for (const auto& item : array.elements) {
      const bool first = &item == &array.elements.front();
      if (auto ref = item.as_ref(); ref && config_.states.contains(*ref)) {
        if (first && after_group) {
          ++depth;
        }
        if (auto status = group(*ref, depth); !status) {
          return status;
        }
        previous_group = true;
        continue;
      }
      auto value = doc_.dereference(item);
      if (!value) {
        return value.error();
      }
      if (const auto* text = value.value().as_string(); first && text) {
        auto label = decode_text_string(text->bytes, doc_.limits().max_string_bytes);
        if (!label) {
          return label.error();
        }
        auto status = append({{}, std::move(label.value()), true, false, depth++, true});
        if (!status) {
          return status;
        }
      } else if (const auto* child = value.value().as_array()) {
        if (first && after_group) {
          ++depth;
        }
        if (auto status = walk(*child, depth, previous_group, hops + item.is_ref()); !status) {
          return status;
        }
      }
      previous_group = false;
    }
    active_.erase(&array);
    return {};
  }

  const Document& doc_;
  const Configuration& config_;
  std::size_t remaining_ = doc_.limits().max_container_elements;
  std::size_t bytes_ = doc_.limits().max_decompressed_bytes;
  std::set<CosRef> locked_, listed_;
  std::set<const CosArray*> active_;
  std::vector<LayerInfo> rows_;
};

}  // namespace

Result<std::vector<LayerInfo>> list_layers(const Document& doc) {
  auto config = configuration(doc);
  if (!config) {
    return config.error();
  }
  return LayerTree(doc, config.value()).read();
}

namespace detail {

Result<bool> OptionalContent::visible(const CosObject& value) {
  if (!states_) {
    auto config = configuration(doc_);
    if (!config) {
      return config.error();
    }
    states_ = std::move(config.value().states);
    for (const auto& [ref, visible] : overrides_) {
      if (auto it = states_->find(ref); it != states_->end()) {
        it->second = visible;
      }
    }
  }
  const auto ref = value.as_ref();
  if (ref) {
    if (auto it = states_->find(*ref); it != states_->end()) {
      return it->second;
    }
    if (auto it = cache_.find(*ref); it != cache_.end()) {
      return it->second;
    }
  }
  auto result = evaluate(value, 0);
  if (result && ref) {
    cache_.emplace(*ref, result.value());
  }
  return result;
}

Result<bool> OptionalContent::evaluate(const CosObject& value, std::size_t hops) {
  if (remaining_ == 0) {
    return too_many();
  }
  --remaining_;
  hops += value.is_ref();
  if (!within_depth(doc_.limits(), active_.size(), hops)) {
    return too_deep();
  }
  const auto ref = value.as_ref();
  if (ref) {
    if (auto it = states_->find(*ref); it != states_->end()) {
      return it->second;
    }
  }
  auto object = doc_.dereference(value);
  if (!object) {
    return object.error();
  }
  const auto* array = object.value().as_array();
  const auto* dict = object.value().as_dict();
  if (!array && !dict) {
    return invalid("Invalid optional content membership");
  }
  const void* id = array ? static_cast<const void*>(array) : dict;
  if (!active_.insert(id).second) {
    return Error{ErrorCode::CycleDetected, 0, "Recursive optional content membership"};
  }
  auto result = array ? expression(*array, hops) : membership(*dict, hops);
  active_.erase(id);
  return result;
}

Result<bool> OptionalContent::membership(const CosDict& dict, std::size_t hops) {
  // ISO 32000-1 §8.11.2.2: /VE takes precedence over the simple policy.
  if (const auto* ve = dict.get("VE")) {
    return evaluate(*ve, hops);
  }
  const auto* members = dict.get("OCGs");
  if (!members) {
    // No membership condition, or an unregistered group.
    return true;
  }
  auto groups = doc_.dereference(*members);
  auto policy = lookup(doc_, dict, "P");
  if (!groups || !policy) {
    return !groups ? groups.error() : policy.error();
  }
  const auto* name = policy.value().as_name();
  const std::string_view p = name ? std::string_view(name->value) : "AnyOn";
  const bool all = p == "AllOn" || p == "AllOff";
  const bool off = p == "AllOff" || p == "AnyOff";
  const auto* array = groups.value().as_array();
  if (!array) {
    // A single indirect OCG is also legal. Keep its original identity.
    auto state = evaluate(*members, hops);
    if (!state) {
      return state.error();
    }
    return state.value() != off;
  }
  if (array->elements.size() > doc_.limits().max_container_elements) {
    return too_many();
  }
  if (!active_.insert(array).second) {
    return Error{ErrorCode::CycleDetected, 0, "Recursive /OCGs array"};
  }
  bool result = all || array->elements.empty();
  for (const auto& child : array->elements) {
    auto state = evaluate(child, hops + members->is_ref());
    if (!state) {
      active_.erase(array);
      return state.error();
    }
    const bool matches = state.value() != off;
    result = all ? result && matches : result || matches;
  }
  active_.erase(array);
  return result;
}

Result<bool> OptionalContent::expression(const CosArray& array, std::size_t hops) {
  const auto& items = array.elements;
  if (items.size() > doc_.limits().max_container_elements) {
    return too_many();
  }
  if (items.size() < 2) {
    return invalid("Missing optional content expression operands");
  }
  auto first = doc_.dereference(items.front());
  if (!first) {
    return first.error();
  }
  const auto* op = first.value().as_name();
  if (!op || (op->value != "And" && op->value != "Or" && op->value != "Not") ||
      (op->value == "Not" && items.size() != 2)) {
    return invalid("Invalid optional content visibility expression");
  }
  const bool and_op = op->value == "And";
  bool result = and_op;
  for (std::size_t i = 1; i < items.size(); ++i) {
    auto state = evaluate(items[i], hops);
    if (!state) {
      return state.error();
    }
    result = and_op ? result && state.value() : result || state.value();
  }
  return op->value == "Not" ? !result : result;
}

}  // namespace detail
}  // namespace vellum::doc
