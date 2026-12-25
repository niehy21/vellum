#include "vellum/doc/structure_tree.hpp"

#include <algorithm>

#include "doc_util.hpp"

namespace vellum::doc {
namespace {

using namespace cos;

struct Reader {
  const Document& doc;
  StructureTree tree{};
  std::set<CosRef> active{};
  std::size_t remaining = doc.limits().max_object_count;
  std::size_t bytes = doc.limits().max_decompressed_bytes;
  // An edit only copies containers up to the nearest indirect owner. Rebuild
  // this path after validating the complete hierarchy, including its siblings.
  struct Step {
    CosObject value;
    CosRef ref;
    std::size_t child = 0;
  };
  std::optional<std::size_t> target{};
  std::vector<Step> path{};
  std::vector<Step> found{};

  Result<void> charge(std::size_t n) {
    if (n > bytes)
      return Error{ErrorCode::DecompressionLimitExceeded, 0, "Structure text limit exceeded"};
    bytes -= n;
    return {};
  }

  Result<void> field(const CosDict& dict, std::string_view key, std::optional<std::string>& dst) {
    auto text = detail::text_field(doc, dict, key);
    if (!text)
      return text.error();
    dst = std::move(text.value());
    return charge(dst ? dst->size() : 0);
  }

  Result<void> visit(const CosObject& object, std::optional<std::size_t> parent,
                     std::optional<CosRef> page, std::size_t depth) {
    if (depth > doc.limits().max_nesting_depth || depth > 256)
      return Error{ErrorCode::NestingDepthExceeded, 0, "Structure hierarchy too deep"};
    if (!remaining)
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Structure object limit exceeded"};
    --remaining;
    auto ref = object.as_ref();
    if (ref && !active.insert(*ref).second)
      return Error{ErrorCode::CycleDetected, 0, "Cyclic structure hierarchy"};
    auto value = doc.dereference(object);
    if (!value)
      return value.error();
    if (target)
      path.push_back({value.value(), ref.value_or(CosRef{})});
    auto result = inspect(value.value(), ref.value_or(CosRef{}), parent, page, depth);
    if (target)
      path.pop_back();
    if (ref)
      active.erase(*ref);
    return result;
  }

  Result<void> inspect(const CosObject& value, CosRef ref, std::optional<std::size_t> parent,
                       std::optional<CosRef> page, std::size_t depth) {
    const auto limit = doc.limits().max_container_elements;
    if (auto array = value.as_array()) {
      if (array->elements.size() > limit)
        return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many structure children"};
      for (const auto& item : array->elements) {
        if (auto r = visit(item, parent, page, depth + 1); !r)
          return r;
        if (target)
          ++path.back().child;
      }
      return {};
    }
    if (value.is_null())
      return {};
    auto dict = value.as_dict();
    if (dict && dict->contains("Pg"))
      page = dict->get("Pg")->as_ref();
    if (value.is_int() ||
        (dict && (dict->get_name("Type") == "MCR" || dict->get_name("Type") == "OBJR"))) {
      auto id = dict ? dict->get_int("MCID") : value.as_int();
      if (parent) {
        auto& node = tree.nodes[*parent];
        if (page && !node.page)
          node.page = page;
        if (id) {
          if (*id < 0 || node.mcids.size() >= limit)
            return Error{ErrorCode::ContainerLimitExceeded, 0, "Invalid structure MCID"};
          node.mcids.push_back(*id);
        }
      }
      return {};
    }
    if (!dict)
      return Error{ErrorCode::SyntaxError, 0, "Invalid structure child"};
    if (tree.nodes.size() >= limit)
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many structure elements"};
    auto role = detail::lookup(doc, *dict, "S");
    if (!role)
      return role.error();
    if (!role.value().is_name())
      return Error{ErrorCode::SyntaxError, 0, "Missing structure role"};
    StructureNode node;
    node.ref = ref;
    node.page = page;
    node.role = role.value().as_name()->value;
    node.mapped_role = node.role;
    for (std::size_t i = 0;; ++i) {
      auto it = tree.role_map.find(node.mapped_role);
      if (it == tree.role_map.end())
        break;
      if (i >= doc.limits().max_indirect_hops || i >= tree.role_map.size())
        return Error{ErrorCode::CycleDetected, 0, "Cyclic or excessive RoleMap"};
      node.mapped_role = it->second;
    }
    if (auto r = charge(node.role.size() + node.mapped_role.size()); !r)
      return r;
    if (auto r = field(*dict, "Alt", node.alt); !r)
      return r;
    if (auto r = field(*dict, "ActualText", node.actual_text); !r)
      return r;
    if (auto r = field(*dict, "Lang", node.lang); !r)
      return r;
    auto index = tree.nodes.size();
    if (target == index)
      found = path;
    (parent ? tree.nodes[*parent].children : tree.roots).push_back(index);
    tree.nodes.push_back(std::move(node));
    if (auto kids = dict->get("K"))
      return visit(*kids, index, page, depth + 1);
    return {};
  }
};
Result<StructureTree> read_tree(Reader& reader) {
  const auto& doc = reader.doc;
  auto catalog = detail::catalog(doc);
  if (!catalog)
    return catalog.error();
  auto& tree = reader.tree;
  if (auto r = reader.field(catalog.value(), "Lang", tree.lang); !r)
    return r.error();
  auto mark = detail::optional_dict(doc, catalog.value(), "MarkInfo");
  if (!mark)
    return mark.error();
  auto marked = detail::lookup(doc, mark.value(), "Marked");
  if (!marked)
    return marked.error();
  tree.marked = marked.value().as_bool().value_or(false);
  auto root = detail::optional_dict(doc, catalog.value(), "StructTreeRoot");
  if (!root)
    return root.error();
  auto roles = detail::optional_dict(doc, root.value(), "RoleMap");
  if (!roles)
    return roles.error();
  if (roles.value().entries.size() > doc.limits().max_container_elements)
    return Error{ErrorCode::ContainerLimitExceeded, 0, "RoleMap exceeds limit"};
  for (const auto& [name, value] : roles.value().entries) {
    auto role = doc.dereference(value);
    if (!role)
      return role.error();
    if (auto mapped = role.value().as_name()) {
      if (auto r = reader.charge(name.size() + mapped->value.size()); !r)
        return r.error();
      tree.role_map[name] = mapped->value;
    }
  }
  if (auto kids = root.value().get("K")) {
    if (auto r = reader.visit(*kids, {}, {}, 0); !r)
      return r.error();
  }
  return std::move(reader.tree);
}
}  // namespace

Result<StructureTree> read_structure_tree(const Document& doc) {
  Reader reader{doc};
  return read_tree(reader);
}

Result<void> set_structure_alt_at(Document& doc, std::size_t index, std::string_view alt) {
  Reader reader{doc};
  reader.target = index;
  auto tree = read_tree(reader);
  if (!tree)
    return tree.error();
  if (reader.found.empty())
    return Error{ErrorCode::NotFound, 0, "Unknown structure element"};
  auto text = detail::encode_text(alt, doc.limits().max_string_bytes);
  if (!text)
    return text.error();
  auto updated = std::move(text.value());
  bool editing = true;
  for (auto it = reader.found.rbegin(); it != reader.found.rend(); ++it) {
    if (auto array = it->value.as_array()) {
      auto copy = *array;
      copy.elements[it->child] = std::move(updated);
      updated = CosObject::make_array(std::move(copy));
    } else {
      auto copy = *it->value.as_dict();
      copy.set(editing ? "Alt" : "K", std::move(updated));
      updated = CosObject::make_dict(std::move(copy));
    }
    if (it->ref.obj_num)
      return doc.replace_object(it->ref, std::move(updated));
    editing = false;
  }
  auto catalog = detail::catalog(doc);
  if (!catalog)
    return catalog.error();
  auto root = detail::optional_dict(doc, catalog.value(), "StructTreeRoot");
  if (!root)
    return root.error();
  root.value().set("K", std::move(updated));
  auto replacement = CosObject::make_dict(std::move(root.value()));
  if (auto ref = catalog.value().get("StructTreeRoot")->as_ref())
    return doc.replace_object(*ref, std::move(replacement));
  catalog.value().set("StructTreeRoot", std::move(replacement));
  return detail::replace_catalog(doc, std::move(catalog.value()));
}

Result<void> set_document_language(Document& doc, std::string_view language) {
  auto catalog = detail::catalog(doc);
  if (!catalog)
    return catalog.error();
  if (language.empty()) {
    detail::erase(catalog.value(), "Lang");
  } else {
    if (language.size() > doc.limits().max_string_bytes)
      return Error{ErrorCode::StringLimitExceeded, 0, "Document language exceeds string limit"};
    bool primary = true;
    std::size_t count = 0;
    for (char c : language) {
      if (c == '-' && count) {
        primary = false;
        count = 0;
      } else if (++count > 8 || !((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                  (!primary && c >= '0' && c <= '9'))) {
        return Error{ErrorCode::SyntaxError, 0, "Invalid document language tag"};
      }
    }
    if (!count)
      return Error{ErrorCode::SyntaxError, 0, "Invalid document language tag"};
    catalog.value().set("Lang", cos::CosObject::make_string(std::string(language)));
  }
  return detail::replace_catalog(doc, std::move(catalog.value()));
}

Result<void> set_structure_alt(Document& doc, cos::CosRef element, std::string_view alt) {
  auto tree = read_structure_tree(doc);
  if (!tree)
    return tree.error();
  if (!element.obj_num || std::ranges::find(tree.value().nodes, element, &StructureNode::ref) ==
                              tree.value().nodes.end())
    return Error{ErrorCode::NotFound, 0, "Unknown structure element"};
  auto original = doc.resolve_object(element);
  if (!original)
    return original.error();
  if (!original.value().is_dict())
    return Error{ErrorCode::SyntaxError, 0, "Invalid structure element"};
  auto dict = *original.value().as_dict();
  auto text = detail::encode_text(alt, doc.limits().max_string_bytes);
  if (!text)
    return text.error();
  dict.set("Alt", std::move(text.value()));
  return doc.replace_object(element, cos::CosObject::make_dict(std::move(dict)));
}
}  // namespace vellum::doc
