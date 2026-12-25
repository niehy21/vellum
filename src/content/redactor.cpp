#include "vellum/content/redactor.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <string_view>
#include <utility>
#include <vector>

#include "../doc/acroform_internal.hpp"
#include "../doc/annotations_internal.hpp"
#include "../doc/doc_util.hpp"
#include "text_position.hpp"
#include "vellum/content/encoding.hpp"
#include "vellum/content/standard14.hpp"
#include "vellum/doc/annotations.hpp"

namespace vellum::content {
namespace {

using cos::CosArray;
using cos::CosDict;
using cos::CosObject;
using cos::CosRef;
using cos::CosStream;
using doc::Document;
using RGB = std::array<double, 3>;

Error invalid(std::string message) {
  return {ErrorCode::SyntaxError, 0, std::move(message)};
}

bool finite(Rect r) {
  return std::isfinite(r.x0) && std::isfinite(r.y0) && std::isfinite(r.x1) && std::isfinite(r.y1);
}

Rect rectangle(doc::PageBox b) {
  return {b.x0, b.y0, b.x1, b.y1};
}

// Keep the original visual rectangle for comparisons. A round trip through
// PDF coordinates can otherwise turn a shared glyph edge into an overlap.
struct Region {
  Rect visual;
  Rect pdf;
  const RedactionRegion& spec;
};

// Computing the far edge from a width and the next origin from an advance
// can round the same edge differently. Treat a few ULPs as contact only,
// without discarding interior zero-width marks or very small rectangles.
bool overlaps(double left, double right, double lo, double hi) {
  const auto inside = [](double a, double b) {
    const auto tolerance =
        8 * std::numeric_limits<double>::epsilon() * std::max({1.0, std::abs(a), std::abs(b)});
    return b - a > tolerance;
  };
  return (inside(left, hi) && inside(lo, right)) || (left == lo && right == hi);
}

bool intersects(std::span<const Region> regions, Rect box) {
  return std::ranges::any_of(regions, [box](const auto& region) {
    const auto area = region.visual;
    // A zero-width code (e.g. a combining mark) can still carry text.
    return overlaps(box.x0, box.x1, area.x0, area.x1) && overlaps(box.y0, box.y1, area.y0, area.y1);
  });
}

ContentOp instruction(std::string op, std::vector<CosObject> args = {}) {
  return {std::move(op), std::move(args), {}};
}

// Copy only surviving slices of the original encoded strings. In particular,
// there is no round trip through Unicode, which would lose CMap code lengths,
// ligatures, and unmapped codes. Combine each removed run into one
// displacement so the rewritten stream does not expose each glyph's width.
class TextEdit {
public:
  explicit TextEdit(const ContentOp& op) : items_(detail::show_items(op)) {}

  Result<void> remove(std::size_t item, std::size_t byte, std::size_t length, double displacement,
                      double size) {
    copy_until(item, byte);
    byte_ = byte + length;
    double shift = displacement == 0 ? 0 : -displacement / size * 1000;
    if (!output_.elements.empty() && output_.elements.back().is_number()) {
      shift += *output_.elements.back().as_number();
      output_.elements.pop_back();
    }
    if (!std::isfinite(shift)) {
      return invalid("Cannot preserve redacted text advance");
    }
    output_.elements.push_back(CosObject::make_real(shift));
    return {};
  }

  Result<void> finish(const ContentOp& op, std::vector<ContentOp>& ops,
                      const SecurityLimits& limits) {
    if (output_.elements.empty()) {
      return {};
    }
    copy_until(items_.size(), 0);
    if (output_.elements.size() > limits.max_container_elements) {
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Redacted TJ exceeds array limit"};
    }
    ops.pop_back();
    if (op.op == "\"") {
      ops.push_back(instruction("Tw", {op.operands[0]}));
      ops.push_back(instruction("Tc", {op.operands[1]}));
    }
    if (op.op == "'" || op.op == "\"") {
      ops.push_back(instruction("T*"));
    }
    ops.push_back(instruction("TJ", {CosObject::make_array(std::move(output_))}));
    return {};
  }

private:
  void copy_until(std::size_t item, std::size_t byte) {
    while (item_ < item) {
      if (byte_ == 0) {
        output_.elements.push_back(items_[item_]);
      } else {
        copy_slice(items_[item_].as_string()->bytes.size());
      }
      ++item_;
      byte_ = 0;
    }
    if (byte > byte_) {
      copy_slice(byte);
    }
  }

  void copy_slice(std::size_t end) {
    if (byte_ < end) {
      const auto& str = *items_[item_].as_string();
      output_.elements.push_back(
          CosObject::make_string(str.bytes.substr(byte_, end - byte_), str.is_hex));
    }
  }

  std::span<const CosObject> items_;
  std::size_t item_ = 0, byte_ = 0;
  CosArray output_;
};

struct Path {
  std::vector<std::size_t> indices;
  std::optional<Rect> bounds;
  bool clip = false;

  void include(Point p) {
    if (!bounds) {
      bounds = Rect{p.x, p.y, p.x, p.y};
    } else {
      bounds->x0 = std::min(bounds->x0, p.x);
      bounds->y0 = std::min(bounds->y0, p.y);
      bounds->x1 = std::max(bounds->x1, p.x);
      bounds->y1 = std::max(bounds->y1, p.y);
    }
  }
};

// Resource names are local to a page or a Form. A Form lacking /Resources
// consumes its caller's names, so retain those too when pruning old entries.
struct Uses {
  std::set<std::string> objects;
  std::set<std::string> properties;

  void collect(std::span<const ContentOp> ops) {
    for (const auto& op : ops) {
      if (op.op == "Do") {
        objects.insert(op.operands.front().as_name()->value);
      } else if ((op.op == "BDC" || op.op == "DP") && op.operands.back().is_name()) {
        properties.insert(op.operands.back().as_name()->value);
      }
    }
  }
};

// An unpainted entry of a shared resource dictionary can keep the original
// secret reachable on another page. Only inspect such pages, and only
// discard entries with no surviving invocation in that resource scope.
struct Discarded {
  std::set<CosRef> refs;
  std::set<const CosDict*> properties;

  void track(const CosObject& entry) {
    if (auto ref = entry.as_ref()) {
      refs.insert(*ref);
    } else if (auto dict = entry.as_dict()) {
      properties.insert(dict);
    }
  }

  bool contains(const CosObject& entry) const {
    if (auto ref = entry.as_ref()) {
      return refs.contains(*ref);
    }
    return properties.contains(entry.as_dict());
  }

  Result<void> clean(Document& doc) const;
};

class ResourceUses final : public IContentSink {
public:
  Uses uses;

  void on_operator(const ContentOp& op, const InterpreterState& state) override {
    if (!page_) {
      page_ = state.resources;
    }
    if (state.resources == page_) {
      uses.collect(std::span(&op, 1));
    }
  }

private:
  const CosDict* page_ = nullptr;
};

Result<void> Discarded::clean(Document& doc) const {
  if (refs.empty() && properties.empty()) {
    return {};
  }
  // Even when the last leaf has a private /Resources copy, a /Pages
  // ancestor may still reference the original resources.
  if (auto status = doc::push_inherited_attributes_to_pages(doc); !status) {
    return status.error();
  }
  auto pages = doc::resolve_pages(doc);
  if (!pages) {
    return pages.error();
  }
  for (auto& page : pages.value()) {
    auto resources = doc::detail::optional_dict(doc, page.dict, "Resources");
    if (!resources) {
      return resources.error();
    }
    ResourceUses sink;
    bool scanned = false;
    bool changed = false;
    for (const auto key : {"XObject", "Properties"}) {
      auto group = doc::detail::lookup(doc, resources.value(), key);
      if (!group) {
        return group.error();
      }
      auto* dict = group.value().as_dict();
      if (!dict ||
          std::ranges::none_of(dict->entries, [&](const auto& e) { return contains(e.value); })) {
        continue;
      }
      if (!scanned) {
        auto status = ContentInterpreter::interpret_resolved_page(doc, page, sink);
        if (!status) {
          return status.error();
        }
        scanned = true;
      }
      const auto& used =
          key == std::string_view("XObject") ? sink.uses.objects : sink.uses.properties;
      auto copy = *dict;
      if (std::erase_if(copy.entries, [&](const auto& e) {
            return contains(e.value) && !used.contains(e.key);
          })) {
        changed = true;
        resources.value().set(key, CosObject::make_dict(std::move(copy)));
      }
    }
    if (changed) {
      page.dict.set("Resources", CosObject::make_dict(std::move(resources.value())));
      auto status = doc.replace_object(page.info.ref, CosObject::make_dict(std::move(page.dict)));
      if (!status) {
        return status.error();
      }
    }
  }
  return {};
}

struct Mark {
  std::size_t index;
  std::size_t before;
};

struct Scope {
  std::vector<ContentOp> ops;
  Path path;
  std::vector<Mark> marks;
  Uses uses;
  std::map<std::size_t, CosRef> clones;
  std::map<std::size_t, CosDict> sanitized;
  std::size_t before = 0;

  Result<CosDict> resources(const Document& doc, CosDict source, Discarded& discarded);
};

// Drop unreachable bindings too. Otherwise the superseded streams and named
// /ActualText dictionaries would survive even a garbage-collecting write.
Result<CosDict> Scope::resources(const Document& doc, CosDict source, Discarded& discarded) {
  uses.collect(ops);
  auto filter = [&](std::string_view key, const auto& names, CosDict additions) -> Result<void> {
    auto group = doc::detail::optional_dict(doc, source, key);
    if (!group) {
      return group.error();
    }
    auto& entries = group.value().entries;
    std::erase_if(entries, [&](const auto& entry) {
      if (names.contains(entry.key)) {
        return false;
      }
      discarded.track(entry.value);
      return true;
    });
    for (auto& entry : additions.entries) {
      entries.push_back(std::move(entry));
    }
    if (entries.empty()) {
      doc::detail::erase(source, key);
    } else {
      source.set(std::string(key), CosObject::make_dict(std::move(group.value())));
    }
    return {};
  };
  CosDict objects;
  for (const auto& [index, ref] : clones) {
    std::string name = "VellumForm" + std::to_string(index);
    while (uses.objects.contains(name)) {
      name += "_";
    }
    objects.set(name, CosObject(ref));
    ops[index] = instruction("Do", {CosObject::make_name(std::move(name))});
  }
  if (auto status = filter("XObject", uses.objects, std::move(objects)); !status) {
    return status.error();
  }
  CosDict properties;
  for (auto& [index, dict] : sanitized) {
    auto& arg = ops[index].operands.back();
    // A named property can contain indirect values, which cannot be
    // serialized as direct operands inside the content stream.
    std::string name = "VellumProp" + std::to_string(index);
    while (uses.properties.contains(name)) {
      name += "_";
    }
    properties.set(name, CosObject::make_dict(std::move(dict)));
    arg = CosObject::make_name(std::move(name));
  }
  if (auto status = filter("Properties", uses.properties, std::move(properties)); !status) {
    return status.error();
  }
  return source;
}

class Rewrite final : public IContentSink {
public:
  Rewrite(Document& output, FontCache& fonts, Matrix3x2 visual, std::span<const Region> regions,
          RedactionSummary& summary, Discarded& discarded)
      : output_(output),
        fonts_(fonts),
        visual_(visual),
        regions_(regions),
        summary_(summary),
        discarded_(discarded) {
    scopes_.emplace_back();
  }

  void on_operator(const ContentOp& op, const InterpreterState&) override {
    if (!error_) {
      scopes_.back().ops.push_back(op);
    }
  }

  Result<Point> show_text(const ContentOp& op, const InterpreterState& state) override;
  void on_path_op(const ContentOp& op, const InterpreterState& state) override;
  void on_inline_image(const InlineImageData&, const InterpreterState& state) override {
    image(state);
  }
  void on_xobject_image(std::string_view, CosRef, const CosStream&,
                        const InterpreterState& state) override {
    image(state);
  }
  void on_begin_form_xobject(std::string_view, CosRef, const CosStream&,
                             const InterpreterState& state) override;
  void on_end_form_xobject(std::string_view, CosRef, const CosStream& stream,
                           const InterpreterState& state) override;
  void on_begin_marked_content(const MarkedContentFrame&, const InterpreterState&) override {
    if (!error_) {
      auto& scope = scopes_.back();
      scope.marks.push_back({scope.ops.size() - 1, changes_});
    }
  }
  void on_end_marked_content(const MarkedContentFrame& frame, const InterpreterState&) override;
  Result<void> finish(doc::ResolvedPage page);

private:
  void image(const InterpreterState& state);
  Result<CosRef> store(Scope& scope, CosDict dict);
  Result<void> overlays(Scope& scope, CosDict& resources);

  Document& output_;
  FontCache& fonts_;
  Matrix3x2 visual_;
  std::span<const Region> regions_;
  RedactionSummary& summary_;
  Discarded& discarded_;
  std::vector<Scope> scopes_;
  std::optional<Error> error_;
  std::size_t changes_ = 0;
};

Result<Point> Rewrite::show_text(const ContentOp& op, const InterpreterState& state) {
  if (error_) {
    return Point{};
  }
  auto font = detail::selected_font(fonts_, state);
  if (!font) {
    return font.error();
  }
  TextEdit edit(op);
  auto advance =
      detail::position_text(*font.value(), op, state, visual_,
                            [&](const TextGlyph& glyph, const DecodedGlyph& code, std::size_t item,
                                std::size_t byte, double displacement) -> Result<void> {
                              if (!finite(glyph.bbox)) {
                                return detail::invalid_geometry();
                              }
                              if (!intersects(regions_, glyph.bbox)) {
                                return {};
                              }
                              ++changes_;
                              ++summary_.removed_glyphs;
                              return edit.remove(item, byte, code.byte_length, displacement,
                                                 state.graphics.text_state.font_size);
                            });
  if (!advance) {
    return advance.error();
  }
  if (auto status = edit.finish(op, scopes_.back().ops, output_.limits()); !status) {
    return status.error();
  }
  return advance;
}

void Rewrite::image(const InterpreterState& state) {
  if (error_) {
    return;
  }
  const auto box = Matrix3x2::multiply(state.graphics.ctm, visual_).transform_rect({0, 0, 1, 1});
  if (!finite(box)) {
    error_ = invalid("Non-finite image bounds");
  } else if (intersects(regions_, box)) {
    scopes_.back().ops.pop_back();
    ++changes_;
    ++summary_.removed_images;
  }
}

void Rewrite::on_end_marked_content(const MarkedContentFrame& frame, const InterpreterState&) {
  if (error_) {
    return;
  }
  auto& scope = scopes_.back();
  const auto [index, before] = scope.marks.back();
  scope.marks.pop_back();
  if (changes_ != before &&
      (frame.actual_text || frame.properties.contains("Alt") || frame.properties.contains("E"))) {
    auto clean = frame.properties;
    for (const auto key : {"ActualText", "Alt", "E"}) {
      doc::detail::erase(clean, key);
    }
    auto& arg = scope.ops[index].operands.back();
    if (arg.is_name()) {
      arg = CosObject{};
      scope.sanitized.emplace(index, std::move(clean));
    } else {
      arg = CosObject::make_dict(std::move(clean));
    }
  }
}

void Rewrite::on_path_op(const ContentOp& op, const InterpreterState& state) {
  if (error_) {
    return;
  }
  auto& scope = scopes_.back();
  auto& path = scope.path;
  const auto matrix = Matrix3x2::multiply(state.graphics.ctm, visual_);
  const auto number = [&](std::size_t i) { return *op.operands[i].as_number(); };
  const auto add = [&](double x, double y) {
    auto point = matrix.transform_point(x, y);
    if (!std::isfinite(point.x) || !std::isfinite(point.y)) {
      error_ = invalid("Non-finite path geometry");
      return;
    }
    path.include(point);
  };
  if (op.op == "W" || op.op == "W*") {
    path.clip = true;
    return;
  }
  if (!op.operands.empty() || op.op == "h") {
    path.indices.push_back(scope.ops.size() - 1);
    if (op.op == "re") {
      const double x = number(0), y = number(1), w = number(2), h = number(3);
      add(x, y);
      add(x + w, y);
      add(x, y + h);
      add(x + w, y + h);
    } else {
      // The convex hull of the control polygon contains a cubic Bezier.
      for (std::size_t i = 0; i < op.operands.size(); i += 2) {
        add(number(i), number(i + 1));
      }
    }
    return;
  }
  if (path.bounds && op.op != "n") {
    auto box = *path.bounds;
    if (op.op != "f" && op.op != "f*" && op.op != "F") {
      const double radius = state.graphics.line_width / 2;
      const double dx = radius * std::hypot(matrix.a, matrix.c);
      const double dy = radius * std::hypot(matrix.b, matrix.d);
      box = {box.x0 - dx, box.y0 - dy, box.x1 + dx, box.y1 + dy};
    }
    if (intersects(regions_, box)) {
      if (path.clip) {
        // W/W* takes effect at path end. Preserve the clip for later paints.
        scope.ops.back() = instruction("n");
      } else {
        for (auto i : path.indices) {
          scope.ops[i] = {};
        }
        scope.ops.pop_back();
      }
      ++changes_;
      ++summary_.removed_paths;
    }
  }
  path = {};
}

void Rewrite::on_begin_form_xobject(std::string_view, CosRef, const CosStream&,
                                    const InterpreterState&) {
  // A Form may contain extractable text beyond its clipping /BBox. Visit
  // all operators, and clone only if an actual paint or glyph is removed.
  scopes_.emplace_back().before = changes_;
}

void Rewrite::on_end_form_xobject(std::string_view, CosRef, const CosStream& stream,
                                  const InterpreterState& state) {
  auto scope = std::move(scopes_.back());
  scopes_.pop_back();
  auto& parent = scopes_.back();
  if (error_) {
    return;
  }
  if (scope.before == changes_) {
    if (!stream.dict.contains("Resources")) {
      scope.uses.collect(scope.ops);
      parent.uses.objects.merge(scope.uses.objects);
      parent.uses.properties.merge(scope.uses.properties);
    }
    return;
  }

  auto resources = scope.resources(output_, *state.resources, discarded_);
  if (!resources) {
    error_ = resources.error();
    return;
  }
  auto dict = stream.dict;
  dict.set("Resources", CosObject::make_dict(std::move(resources.value())));
  auto ref = store(scope, std::move(dict));
  if (!ref) {
    error_ = ref.error();
    return;
  }
  // One private binding per changed invocation, even for two differently
  // positioned uses of the same name within a single page.
  parent.clones.emplace(parent.ops.size() - 1, ref.value());
  parent.ops.back() = {};
}

Result<CosRef> Rewrite::store(Scope& scope, CosDict dict) {
  std::erase_if(scope.ops, [](const auto& op) { return op.op.empty(); });
  if (scope.ops.size() > output_.limits().max_content_ops) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Redacted content exceeds operation limit"};
  }
  const auto content = serialize_content_ops(scope.ops);
  if (content.size() > output_.limits().max_decompressed_bytes) {
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "Redacted content exceeds byte limit"};
  }
  auto ref = doc::detail::allocate(output_, {});
  if (!ref) {
    return ref.error();
  }
  const auto bytes = std::as_bytes(std::span(content));
  auto status =
      output_.set_stream_data(ref.value(), std::move(dict), {bytes.begin(), bytes.end()}, false);
  if (!status) {
    return status.error();
  }
  return ref;
}

Result<std::string> overlay_font(CosDict& resources, const Document& doc) {
  auto fonts = doc::detail::optional_dict(doc, resources, "Font");
  if (!fonts) {
    return fonts.error();
  }
  std::string name = "VellumRedact";
  while (fonts.value().contains(name)) {
    name += "_";
  }
  CosDict font;
  font.set("Type", CosObject::make_name("Font"));
  font.set("Subtype", CosObject::make_name("Type1"));
  font.set("BaseFont", CosObject::make_name("Helvetica-Bold"));
  font.set("Encoding", CosObject::make_name("WinAnsiEncoding"));
  fonts.value().set(name, CosObject::make_dict(std::move(font)));
  resources.set("Font", CosObject::make_dict(std::move(fonts.value())));
  return name;
}

Result<void> Rewrite::overlays(Scope& scope, CosDict& resources) {
  auto& ops = scope.ops;
  // Isolate overlays from any lingering CTM, clip, blend mode or translucency.
  ops.insert(ops.begin(), instruction("q"));
  ops.push_back(instruction("Q"));
  std::string font;
  const auto real = CosObject::make_real;
  std::map<std::string, char, std::less<>> codes;
  const auto& encoding = *standard_encoding("WinAnsiEncoding");
  const auto& metrics = *standard14_metrics("Helvetica-Bold");
  for (const auto& region : regions_) {
    const auto& fill = region.spec.fill_rgb;
    const auto& overlay = region.spec.overlay_text;
    const auto& box = region.pdf;
    if (fill) {
      const auto [r, g, b] = *fill;
      ops.push_back(instruction("rg", {real(r), real(g), real(b)}));
      ops.push_back(
          instruction("re", {real(box.x0), real(box.y0), real(box.width()), real(box.height())}));
      ops.push_back(instruction("f"));
    }
    if (!overlay || overlay->empty()) {
      continue;
    }
    if (font.empty()) {
      auto key = overlay_font(resources, output_);
      if (!key) {
        return key.error();
      }
      font = std::move(key.value());
      for (std::size_t i = 0; i < encoding.size(); ++i) {
        codes.try_emplace(glyph_name_to_utf8(encoding[i]), static_cast<char>(i));
      }
    }
    std::string label;
    bool substituted = false;
    double width = 0;
    std::string_view text(*overlay);
    while (!text.empty()) {
      std::size_t n = 1;
      while (n < text.size() && (static_cast<unsigned char>(text[n]) & 0xc0U) == 0x80U) {
        ++n;
      }
      auto code = codes.find(text.substr(0, n));
      substituted |= code == codes.end();
      const char ch = code == codes.end() ? '?' : code->second;
      label += ch;
      width += metrics.width(encoding[static_cast<unsigned char>(ch)]) / 1000.0;
      text.remove_prefix(n);
    }
    const double size = std::min(box.height() * 0.8, box.width() * 0.92 / std::max(0.1, width));
    const double x = box.x0 + (box.width() - size * width) / 2;
    const double y = box.y0 + (box.height() - size * (metrics.ascent + metrics.descent) / 1000) / 2;
    const bool dark = fill && (0.299 * (*fill)[0] + 0.587 * (*fill)[1] + 0.114 * (*fill)[2] < 0.5);
    ops.push_back(instruction("g", {real(dark ? 1 : 0)}));
    if (substituted) {
      auto encoded = doc::detail::encode_text(*overlay, output_.limits().max_string_bytes);
      if (!encoded) {
        return encoded.error();
      }
      CosDict properties;
      properties.set("ActualText", std::move(encoded.value()));
      ops.push_back(instruction(
          "BDC", {CosObject::make_name("Span"), CosObject::make_dict(std::move(properties))}));
    }
    ops.push_back(instruction("BT"));
    ops.push_back(instruction("Tf", {CosObject::make_name(font), real(size)}));
    ops.push_back(instruction("Td", {real(x), real(y)}));
    ops.push_back(instruction("Tj", {CosObject::make_string(std::move(label))}));
    ops.push_back(instruction("ET"));
    if (substituted) {
      ops.push_back(instruction("EMC"));
    }
  }
  return {};
}

Result<void> Rewrite::finish(doc::ResolvedPage page) {
  if (error_) {
    return *error_;
  }
  const bool paint = std::ranges::any_of(regions_, [](const Region& r) {
    return r.spec.fill_rgb || (r.spec.overlay_text && !r.spec.overlay_text->empty());
  });
  if (!changes_ && !paint) {
    return {};
  }
  auto& scope = scopes_.front();
  auto resources = doc::detail::optional_dict(output_, page.dict, "Resources");
  if (!resources) {
    return resources.error();
  }
  if (changes_) {
    resources = scope.resources(output_, std::move(resources.value()), discarded_);
    if (!resources) {
      return resources.error();
    }
  }
  if (paint) {
    if (auto result = overlays(scope, resources.value()); !result) {
      return result.error();
    }
  }
  auto content = store(scope, {});
  if (!content) {
    return content.error();
  }
  page.dict.set("Resources", CosObject::make_dict(std::move(resources.value())));
  page.dict.set("Contents", CosObject(content.value()));
  return output_.replace_object(page.info.ref, CosObject::make_dict(std::move(page.dict)));
}

Result<RedactionSummary> apply(Document& doc, std::span<const RedactionRegion> regions,
                               bool annotations) {
  RedactionSummary summary;
  if (regions.empty()) {
    return summary;
  }
  if (regions.size() > doc.limits().max_container_elements) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many redaction regions"};
  }
  auto pages = doc::resolve_pages(doc);
  if (!pages) {
    return pages.error();
  }
  std::map<std::size_t, std::vector<Region>> by_page;
  std::size_t remaining = doc.limits().max_decompressed_bytes;
  for (const auto& spec : regions) {
    if (spec.page_index >= pages.value().size()) {
      return Error{ErrorCode::NotFound, 0, "Redaction page index out of range"};
    }
    const auto& info = pages.value()[spec.page_index].info;
    const auto visual =
        detail::visual_transform(info.crop_box.value_or(info.media_box), info.rotate);
    auto& region = by_page[spec.page_index].emplace_back(Region{spec.area, spec.area, spec});
    if (spec.area_in_pdf_coords) {
      region.visual = visual.transform_rect(spec.area);
    } else {
      region.pdf = visual.invert()->transform_rect(spec.area);
    }
    if (region.pdf.empty() || region.visual.empty() || !finite(region.pdf) ||
        !finite(region.visual) || !std::isfinite(spec.area.width()) ||
        !std::isfinite(spec.area.height())) {
      return invalid("Expected a finite redaction rectangle of positive size");
    }
    if (spec.fill_rgb &&
        !std::ranges::all_of(*spec.fill_rgb, [](double c) { return c >= 0 && c <= 1; })) {
      return invalid("Expected redaction RGB values between 0 and 1");
    }
    if (spec.overlay_text) {
      const auto n = spec.overlay_text->size();
      if (n > doc.limits().max_string_bytes || n > remaining) {
        return Error{ErrorCode::StringLimitExceeded, 0, "Redaction labels exceed byte limit"};
      }
      remaining -= n;
    }
  }

  // Interpret against an unchanged source. Commit only after all target
  // pages (including recursively invoked Forms) have been processed.
  Document edited = doc;
  FontCache fonts(doc);
  Discarded discarded;
  std::set<CosRef> widgets;
  for (auto& [index, group] : by_page) {
    auto& page = pages.value()[index];
    const auto& info = page.info;
    const auto visual =
        detail::visual_transform(info.crop_box.value_or(info.media_box), info.rotate);
    const bool has_annotations = page.dict.contains("Annots");
    const auto page_ref = info.ref;
    Rewrite rewrite(edited, fonts, visual, group, summary, discarded);
    auto status = ContentInterpreter::interpret_resolved_page(doc, page, rewrite);
    if (!status) {
      return status.error();
    }
    if (auto result = rewrite.finish(std::move(page)); !result) {
      return result.error();
    }
    if (has_annotations) {
      auto removed =
          doc::detail::remove_page_annotations(edited, page_ref, [&](const doc::AnnotationInfo& a) {
            const bool remove = (annotations && a.subtype == "Redact") ||
                                intersects(group, visual.transform_rect(rectangle(a.rect)));
            if (remove && a.subtype == "Widget" && a.ref.obj_num) {
              widgets.insert(a.ref);
            }
            return remove;
          });
      if (!removed) {
        return removed.error();
      }
      summary.removed_annotations += removed.value();
    }
    summary.applied_regions += group.size();
  }
  if (!widgets.empty()) {
    if (auto status = doc::detail::detach_widgets(edited, widgets); !status) {
      return status.error();
    }
  }
  if (auto status = discarded.clean(edited); !status) {
    return status.error();
  }
  edited.require_clean_rewrite();
  doc = std::move(edited);
  return summary;
}

Result<RGB> interior_color(const Document& doc, const CosObject& entry) {
  auto annotation = doc.dereference(entry);
  if (!annotation) {
    return annotation.error();
  }
  auto color = doc::detail::lookup(doc, *annotation.value().as_dict(), "IC");
  if (!color) {
    return color.error();
  }
  if (color.value().is_null()) {
    return RGB{};
  }
  const auto* array = color.value().as_array();
  if (!array || array->elements.size() > 4 || array->elements.size() == 2) {
    return invalid("Invalid redaction /IC");
  }
  std::array<double, 4> components{};
  std::size_t n = 0;
  for (const auto& item : array->elements) {
    auto value = doc.dereference(item);
    if (!value) {
      return value.error();
    }
    auto c = value.value().as_number();
    if (!c || !(*c >= 0 && *c <= 1)) {
      return invalid("Invalid redaction /IC component");
    }
    components[n++] = *c;
  }
  const auto [a, b, c, k] = components;
  if (n == 4) {
    return RGB{1 - std::min(1., a + k), 1 - std::min(1., b + k), 1 - std::min(1., c + k)};
  }
  return n == 1 ? RGB{a, a, a} : RGB{a, b, c};
}

}  // namespace

Result<RedactionSummary> Redactor::redact(Document& doc, std::span<const RedactionRegion> regions) {
  return apply(doc, regions, false);
}

Result<RedactionSummary> Redactor::apply_redaction_annotations(Document& doc) {
  auto pages = doc::resolve_pages(doc);
  if (!pages) {
    return pages.error();
  }
  std::vector<RedactionRegion> regions;
  std::size_t remaining = doc.limits().max_decompressed_bytes;
  for (const auto& [info, dict] : pages.value()) {
    if (!dict.contains("Annots")) {
      continue;
    }
    auto entries = doc::detail::lookup(doc, dict, "Annots");
    if (!entries) {
      return entries.error();
    }
    auto annotations = doc::detail::page_annotations(doc, info.ref);
    if (!annotations) {
      return annotations.error();
    }
    for (const auto& annotation : annotations.value()) {
      if (annotation.subtype != "Redact") {
        continue;
      }
      auto color = interior_color(doc, entries.value().as_array()->elements[annotation.index]);
      if (!color) {
        return color.error();
      }
      auto boxes = std::span(annotation.quad_rects);
      if (boxes.empty()) {
        boxes = std::span(&annotation.rect, 1);
      }
      for (auto box : boxes) {
        if (regions.size() >= doc.limits().max_container_elements) {
          return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many redaction regions"};
        }
        if (annotation.overlay_text) {
          if (annotation.overlay_text->size() > remaining) {
            return Error{ErrorCode::StringLimitExceeded, 0, "Redaction labels exceed byte limit"};
          }
          remaining -= annotation.overlay_text->size();
        }
        regions.push_back(
            {info.index, rectangle(box), true, color.value(), annotation.overlay_text});
      }
    }
  }
  return apply(doc, regions, true);
}

}  // namespace vellum::content
