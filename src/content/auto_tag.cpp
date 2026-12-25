#include <algorithm>
#include <map>
#include <span>

#include "../doc/doc_util.hpp"
#include "heading_levels.hpp"
#include "text_position.hpp"
#include "vellum/content/layout.hpp"
#include "vellum/doc/pages.hpp"
#include "vellum/doc/structure_tree.hpp"

namespace vellum::doc {
namespace {
using namespace cos;
using namespace content;
using Obj = CosObject;

struct Group {
  std::string role;
  std::vector<std::size_t> shows{};
  std::vector<Group> children{};
};

struct Mark {
  std::string role;
  std::size_t id;
};

// Index page-level drawing operations in decoded byte coordinates. A Form is
// one invocation, even if it contains nested images or has several callers.
struct ContentIndex final : IContentSink {
  explicit ContentIndex(const PageInfo& info)
      : visual(content::detail::visual_transform(info.crop_box.value_or(info.media_box),
                                                 info.rotate)) {}
  Matrix3x2 visual;
  std::size_t depth = 0, count = 0;
  bool tagged = false;
  struct Operation {
    std::size_t begin_offset, end_offset;
  };
  std::vector<Operation> ops;
  struct Figure {
    std::size_t offset;
    Rect bounds;
  };
  std::vector<Figure> figures;

  void on_operator(const ContentOp& op, const InterpreterState&) override {
    ++count;
    if (!depth && (op.op == "Tj" || op.op == "TJ" || op.op == "'" || op.op == "\"" ||
                   op.op == "Do" || op.inline_image))
      ops.push_back({op.begin_offset, op.end_offset});
  }
  void on_begin_marked_content(const MarkedContentFrame& frame, const InterpreterState&) override {
    if (frame.properties.contains("MCID"))
      tagged = true;
  }
  void record(const InterpreterState& state, Rect rect = {0, 0, 1, 1}) {
    if (depth)
      return;
    auto bounds = Matrix3x2::multiply(state.graphics.ctm, visual).transform_rect(rect);
    if (!bounds.empty() && std::isfinite(bounds.y0) && std::isfinite(bounds.x0))
      figures.push_back({ops.back().begin_offset, bounds});
  }
  void on_inline_image(const InlineImageData&, const InterpreterState& state) override {
    record(state);
  }
  void on_xobject_image(std::string_view, CosRef, const CosStream&,
                        const InterpreterState& state) override {
    record(state);
  }
  void on_begin_form_xobject(std::string_view, CosRef, const CosStream&,
                             const InterpreterState& state) override {
    record(state, state.form_bbox.value_or(Rect{0, 0, 1, 1}));
    ++depth;
  }
  void on_end_form_xobject(std::string_view, CosRef, const CosStream&,
                           const InterpreterState&) override {
    --depth;
  }
};

struct Tagger {
  Document& doc;
  CosRef page{};
  CosArray parents{};
  std::map<std::size_t, Mark> marks{};
  std::set<std::size_t> assigned{};

  // A PDF show can span more than one logical cell, and a Form may be reused.
  // Assign each invocation exactly once to the first block in reading order.
  void add_words(Group& group, std::span<const TextWord> words) {
    for (const auto& word : words) {
      for (const auto& glyph : word.glyphs) {
        if (assigned.insert(glyph.source_offset).second)
          group.shows.push_back(glyph.source_offset);
      }
    }
  }

  Group classify(const TextBlock& block) {
    if (block.table) {
      Group table{"Table"};
      std::size_t row = 0;
      for (const auto& cells : block.table->rows) {
        Group tr{"TR"};
        auto words = std::span(block.lines[row].words);
        for (const auto& cell : cells) {
          Group td{row == 0 ? "TH" : "TD"};
          add_words(td, words.subspan(cell.first_word, cell.word_count));
          tr.children.push_back(std::move(td));
        }
        ++row;
        table.children.push_back(std::move(tr));
      }
      return table;
    }
    Group text{"P"};
    if (block.kind == BlockKind::Heading)
      text.role = "H" + std::to_string(std::clamp(block.heading_level, 1, 6));
    for (const auto& line : block.lines) add_words(text, line.words);
    if (block.kind == BlockKind::ListItem) {
      text.role = "LBody";
      Group li{"LI"};
      li.children.push_back(std::move(text));
      return li;
    }
    return text;
  }

  Result<CosRef> element(const Group& group, CosRef parent, std::size_t depth = 1) {
    if (depth > doc.limits().max_nesting_depth)
      return Error{ErrorCode::NestingDepthExceeded, 0, "Tag nesting exceeds document limit"};
    auto ref = detail::allocate(doc, Obj::make_dict({}));
    if (!ref)
      return ref.error();
    CosDict node;
    node.set("Type", Obj::make_name("StructElem"));
    node.set("S", Obj::make_name(group.role));
    node.set("P", Obj(parent));
    node.set("Pg", Obj(page));
    CosArray kids;
    for (auto offset : group.shows) {
      if (parents.elements.size() >= doc.limits().max_container_elements)
        return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many marked contents"};
      const auto id = parents.elements.size();
      parents.elements.emplace_back(ref.value());
      kids.elements.push_back(Obj::make_int(static_cast<std::int64_t>(id)));
      marks.emplace(offset, Mark{group.role, id});
    }
    for (const auto& child : group.children) {
      auto sub = element(child, ref.value(), depth + 1);
      if (!sub)
        return sub.error();
      kids.elements.emplace_back(sub.value());
    }
    if (kids.elements.size() > doc.limits().max_container_elements)
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many structure children"};
    node.set("K", Obj::make_array(std::move(kids)));
    auto result = doc.replace_object(ref.value(), Obj::make_dict(std::move(node)));
    if (!result)
      return result.error();
    return ref.value();
  }

  Result<void> tag(const ResolvedPage& resolved, const PageLayout& layout, CosRef parent,
                   CosArray& nodes, CosArray& nums) {
    page = resolved.info.ref;
    auto dict = resolved.dict;
    auto bytes = page_content_bytes(doc, dict);
    if (!bytes)
      return bytes.error();
    ContentIndex index(resolved.info);
    auto indexed = ContentInterpreter::interpret_resolved_page(doc, resolved, index);
    if (!indexed)
      return indexed;
    if (index.tagged)
      return Error{ErrorCode::SyntaxError, 0, "Page already contains MCIDs"};
    std::ranges::stable_sort(index.figures, {}, [](const auto& figure) {
      return std::pair{figure.bounds.y0, figure.bounds.x0};
    });
    std::vector<Group> blocks;
    for (const auto& block : layout.blocks) blocks.push_back(classify(block));
    std::vector<Group> groups;
    auto figure = index.figures.begin();
    auto add_figure = [&] {
      if (!assigned.contains(figure->offset))
        groups.push_back({"Figure", {figure->offset}});
      ++figure;
    };
    for (std::size_t i = 0; i < blocks.size(); ++i) {
      while (figure != index.figures.end() && figure->bounds.y0 < layout.blocks[i].bbox.y0)
        add_figure();
      auto& item = blocks[i];
      if (item.shows.empty() && item.children.empty())
        continue;
      if (item.role == "LI") {
        if (groups.empty() || groups.back().role != "L")
          groups.push_back({"L"});
        groups.back().children.push_back(std::move(item));
      } else {
        groups.push_back(std::move(item));
      }
    }
    while (figure != index.figures.end()) add_figure();
    for (const auto& group : groups) {
      if (nodes.elements.size() >= doc.limits().max_container_elements)
        return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many structure children"};
      auto ref = element(group, parent);
      if (!ref)
        return ref.error();
      nodes.elements.emplace_back(ref.value());
    }
    if (marks.empty())
      return {};
    if (marks.size() > (doc.limits().max_content_ops - index.count) / 2)
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many tagged content operators"};
    std::string tagged;
    const auto raw =
        std::string_view(reinterpret_cast<const char*>(bytes.value().data()), bytes.value().size());
    std::size_t offset = 0;
    for (const auto& op : index.ops) {
      auto it = marks.find(op.begin_offset);
      if (it == marks.end())
        continue;
      tagged.append(raw.substr(offset, op.begin_offset - offset));
      tagged += "/" + it->second.role + " <</MCID " + std::to_string(it->second.id) + ">> BDC\n";
      tagged.append(raw.substr(op.begin_offset, op.end_offset - op.begin_offset));
      tagged += "\nEMC\n";
      offset = op.end_offset;
      marks.erase(it);
      if (tagged.size() > doc.limits().max_decompressed_bytes)
        return Error{ErrorCode::DecompressionLimitExceeded, 0, "Tagged content exceeds byte limit"};
    }
    if (!marks.empty())
      return Error{ErrorCode::SyntaxError, 0, "Missing source for tagged content"};
    tagged.append(raw.substr(offset));
    if (tagged.size() > doc.limits().max_decompressed_bytes)
      return Error{ErrorCode::DecompressionLimitExceeded, 0, "Tagged content exceeds byte limit"};
    auto data = std::as_bytes(std::span(tagged));
    auto stream = detail::store_stream(doc, {}, {data.begin(), data.end()});
    if (!stream)
      return stream.error();
    const auto key = Obj::make_int(static_cast<std::int64_t>(nums.elements.size() / 2));
    if (nums.elements.size() + 2 > doc.limits().max_container_elements)
      return Error{ErrorCode::ContainerLimitExceeded, 0, "ParentTree exceeds document limit"};
    nums.elements.push_back(key);
    nums.elements.push_back(Obj::make_array(std::move(parents)));
    dict.set("StructParents", key);
    dict.set("Contents", Obj(stream.value()));
    return doc.replace_object(page, Obj::make_dict(std::move(dict)));
  }
};
}  // namespace

Result<void> auto_tag_document(Document& doc) {
  auto catalog = detail::catalog(doc);
  if (!catalog)
    return catalog.error();
  if (catalog.value().contains("StructTreeRoot"))
    return Error{ErrorCode::SyntaxError, 0, "Document already has a structure tree"};
  auto mark = detail::optional_dict(doc, catalog.value(), "MarkInfo");
  if (!mark)
    return mark.error();
  auto pages = resolve_pages(doc);
  if (!pages)
    return pages.error();
  auto texts = TextExtractor{}.extract_document(doc);
  if (!texts)
    return texts.error();
  Document draft = doc;
  auto root = detail::allocate(draft, Obj::make_dict({}));
  if (!root)
    return root.error();
  auto document = detail::allocate(draft, Obj::make_dict({}));
  if (!document)
    return document.error();
  CosArray kids, nums;
  for (const auto& page : pages.value()) {
    auto layout = analyze_layout(texts.value()[page.info.index]);
    content::detail::refine_headings(layout);
    Tagger tagger{draft};
    if (auto r = tagger.tag(page, layout, document.value(), kids, nums); !r)
      return r;
  }
  CosDict hierarchy;
  hierarchy.set("Type", Obj::make_name("StructElem"));
  hierarchy.set("S", Obj::make_name("Document"));
  hierarchy.set("P", Obj(root.value()));
  hierarchy.set("K", Obj::make_array(std::move(kids)));
  if (auto r = draft.replace_object(document.value(), Obj::make_dict(std::move(hierarchy))); !r)
    return r;
  CosDict tree, number_tree;
  tree.set("Type", Obj::make_name("StructTreeRoot"));
  tree.set("K", Obj(document.value()));
  tree.set("ParentTreeNextKey", Obj::make_int(static_cast<std::int64_t>(nums.elements.size() / 2)));
  number_tree.set("Nums", Obj::make_array(std::move(nums)));
  auto parents = detail::allocate(draft, Obj::make_dict(std::move(number_tree)));
  if (!parents)
    return parents.error();
  tree.set("ParentTree", Obj(parents.value()));
  if (auto r = draft.replace_object(root.value(), Obj::make_dict(std::move(tree))); !r)
    return r;
  catalog.value().set("StructTreeRoot", Obj(root.value()));
  mark.value().set("Marked", Obj::make_bool(true));
  catalog.value().set("MarkInfo", Obj::make_dict(std::move(mark.value())));
  if (auto r = detail::replace_catalog(draft, std::move(catalog.value())); !r)
    return r;
  auto check = read_structure_tree(draft);
  if (!check)
    return check.error();
  doc = std::move(draft);
  return {};
}
}  // namespace vellum::doc
