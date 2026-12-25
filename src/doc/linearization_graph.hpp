#pragma once

#include <set>
#include <vector>

#include "vellum/doc/document.hpp"

namespace vellum::doc {
namespace writer_detail {
class Graph;
}

namespace detail {

struct PageDependencies {
  cos::CosRef page;
  std::set<cos::CosRef> objects;
};

struct LinearizationGraph {
  std::vector<PageDependencies> pages;
  std::set<cos::CosRef> open;
  std::set<cos::CosRef> outlines;
  bool show_outlines = false;
};

// The writer assigns containers after tracing prepared logical objects. The
// inspector projects the source graph onto the physical objects in the file.
[[nodiscard]] Result<LinearizationGraph> linearization_graph(const Document& doc,
                                                             const writer_detail::Graph& graph);
[[nodiscard]] Result<std::vector<PageDependencies>> page_dependencies(const Document& doc,
                                                                      std::size_t first_page);

}  // namespace detail
}  // namespace vellum::doc
