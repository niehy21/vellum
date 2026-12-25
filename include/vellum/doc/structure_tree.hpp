#pragma once

/**
 * @file vellum/doc/structure_tree.hpp
 * @ingroup vellum_doc
 * @brief Tagged PDF /StructTreeRoot parser, language/Alt text editor, and automatic layout-based tagging.
 */

#include "vellum/doc/document.hpp"

namespace vellum::doc {

/// Nodes are stored in pre-order. Indices refer to the same StructureTree snapshot.
struct StructureNode {
  cos::CosRef ref{};
  std::string role, mapped_role;
  std::optional<std::string> alt, lang, actual_text;
  std::optional<cos::CosRef> page;
  std::vector<std::size_t> children;
  std::vector<std::int64_t> mcids;
};

struct StructureTree {
  bool marked = false;
  std::optional<std::string> lang;
  std::map<std::string, std::string> role_map;
  std::vector<StructureNode> nodes;
  std::vector<std::size_t> roots;
};

[[nodiscard]] Result<StructureTree> read_structure_tree(const Document& doc);
[[nodiscard]] Result<void> set_document_language(Document& doc, std::string_view language);
/// UTF-8, including an empty string for explicitly decorative elements.
[[nodiscard]] Result<void> set_structure_alt(Document& doc, cos::CosRef element,
                                             std::string_view alt);

/// Also supports direct structure dictionaries. Use the pre-order index returned by
/// read_structure_tree on the same revision.
[[nodiscard]] Result<void> set_structure_alt_at(Document& doc, std::size_t index,
                                                std::string_view alt);

/// Tag an untagged document transactionally. Link vellum::content_engine for layout analysis.
[[nodiscard]] Result<void> auto_tag_document(Document& doc);

}  // namespace vellum::doc
