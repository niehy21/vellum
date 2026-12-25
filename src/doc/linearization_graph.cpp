#include "linearization_graph.hpp"

#include <algorithm>
#include <utility>

#include "doc_util.hpp"
#include "vellum/doc/pages.hpp"
#include "writer_internal.hpp"

namespace vellum::doc::detail {
namespace {

using cos::CosObject;
using cos::CosRef;
using Refs = std::set<CosRef>;

// Follow logical edges first. Members of the same object stream may have
// completely unrelated dependencies. Only collapse their identities at the end.
class Reachability {
public:
  Reachability(const Document& doc, const writer_detail::Graph* graph)
      : doc_(doc), graph_(graph), remaining_(doc.limits().max_object_count) {}

  Result<LinearizationGraph> trace(std::size_t first_page);

private:
  Result<void> enqueue(const CosObject& value, std::size_t depth = 0);
  Result<void> collect(const CosObject& root, Refs& objects, CosRef page = {});
  Result<CosObject> resolve(CosRef ref) const;
  void physical(Refs& objects) const;

  const Document& doc_;
  const writer_detail::Graph* graph_;
  std::size_t remaining_;
  Refs pending_;
};

Result<void> Reachability::enqueue(const CosObject& value, std::size_t depth) {
  if (const auto ref = value.as_ref()) {
    pending_.insert(*ref);
    if (pending_.size() > doc_.limits().max_object_count) {
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many linearization dependencies"};
    }
    return {};
  }
  const auto* array = value.as_array();
  const auto* dict = value.is_stream() ? &value.as_stream()->dict : value.as_dict();
  if (!array && !dict) {
    return {};
  }
  if (depth >= doc_.limits().max_nesting_depth) {
    return Error{ErrorCode::NestingDepthExceeded, 0, "Linearization graph nesting limit"};
  }
  const auto count = array ? array->elements.size() : dict->entries.size();
  if (count > doc_.limits().max_container_elements) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many container elements"};
  }
  const bool page = dict && dict->get_name("Type") == "Page";
  for (std::size_t i = 0; i < count; ++i) {
    if (page && (dict->entries[i].key == "Parent" || dict->entries[i].key == "Thumb")) {
      continue;
    }
    auto status = enqueue(dict ? dict->entries[i].value : array->elements[i], depth + 1);
    if (!status) {
      return status;
    }
  }
  return {};
}

Result<CosObject> Reachability::resolve(CosRef ref) const {
  if (!graph_) {
    return doc_.resolve_object(ref);
  }
  const auto it = graph_->objects.find(ref);
  // Full-write reference rewriting replaces stale references by PDF null.
  return it == graph_->objects.end() ? CosObject{} : it->second.value;
}

Result<void> Reachability::collect(const CosObject& root, Refs& objects, CosRef page) {
  auto status = enqueue(root);
  if (!status) {
    return status;
  }
  while (!pending_.empty()) {
    const auto ref = *pending_.begin();
    pending_.erase(pending_.begin());
    if (objects.contains(ref)) {
      continue;
    }
    auto value = resolve(ref);
    if (!value) {
      return value.error();
    }
    if (value.value().is_null() && graph_ && !graph_->objects.contains(ref)) {
      continue;
    }
    // A link destination, annotation /P, or outline can name a different
    // page. It does not cause that page's entire resources to belong here.
    if (const auto* dict = value.value().as_dict(); dict && ref != page) {
      const auto type = dict->get_name("Type");
      if (type == "Pages" || type == "Page" || type == "Catalog") {
        continue;
      }
    }
    // Bound the aggregate page/object incidence matrix, including the case
    // where every page references the same large transitive subgraph.
    if (remaining_ == 0) {
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Linearization dependency limit exceeded"};
    }
    --remaining_;
    objects.insert(ref);
    status = enqueue(value.value());
    if (!status) {
      return status;
    }
  }
  return {};
}

void Reachability::physical(Refs& objects) const {
  if (graph_ || !doc_.xref().has_xref_streams) {
    return;
  }
  Refs result;
  for (const auto ref : objects) {
    auto it = doc_.xref().entries.find(ref.obj_num);
    if (it != doc_.xref().entries.end() && it->second.type == XRefEntryType::Compressed) {
      // resolve_object has already checked the container number.
      result.insert({static_cast<std::uint32_t>(it->second.field1), 0});
    } else {
      result.insert(ref);
    }
  }
  objects.swap(result);
}

Result<LinearizationGraph> Reachability::trace(std::size_t first_page) {
  auto root = catalog(doc_);
  if (!root) {
    return root.error();
  }
  auto pages = list_pages(doc_);
  if (!pages) {
    return pages.error();
  }
  if (pages.value().empty()) {
    return Error{ErrorCode::SyntaxError, 0, "Linearization needs at least one page"};
  }
  LinearizationGraph result;
  for (const auto key : {"ViewerPreferences", "PageMode", "OpenAction", "Threads", "AcroForm"}) {
    if (const auto* field = root.value().get(key)) {
      if (auto status = collect(*field, result.open); !status) {
        return status.error();
      }
    }
  }
  physical(result.open);
  if (const auto* field = root.value().get("Outlines")) {
    if (auto status = collect(*field, result.outlines); !status) {
      return status.error();
    }
    physical(result.outlines);
    auto mode = lookup(doc_, root.value(), "PageMode");
    if (!mode) {
      return mode.error();
    }
    const auto* name = mode.value().as_name();
    result.show_outlines = name && name->value == "UseOutlines";
  }
  for (const auto& page : pages.value()) {
    auto& entry = result.pages.emplace_back(PageDependencies{page.ref, {}});
    auto status = collect(CosObject(page.ref), entry.objects, page.ref);
    if (!status) {
      return status.error();
    }
    physical(entry.objects);
    if (result.show_outlines && page.index == first_page) {
      entry.objects.insert(result.outlines.begin(), result.outlines.end());
    }
    std::erase_if(entry.objects, [&](CosRef ref) { return result.open.contains(ref); });
  }
  return result;
}

}  // namespace

Result<LinearizationGraph> linearization_graph(const Document& doc,
                                               const writer_detail::Graph& graph) {
  return Reachability(doc, &graph).trace(0);
}

Result<std::vector<PageDependencies>> page_dependencies(const Document& doc,
                                                        std::size_t first_page) {
  auto graph = Reachability(doc, nullptr).trace(first_page);
  if (!graph) {
    return graph.error();
  }
  return std::move(graph.value().pages);
}

}  // namespace vellum::doc::detail
