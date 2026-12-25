#include "vellum/content/page_editor.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <utility>

#include "../doc/doc_util.hpp"
#include "../doc/utf8.hpp"
#include "image_import.hpp"
#include "paragraph_editor.hpp"
#include "text_position.hpp"
#include "vellum/cos/serializer.hpp"
#include "word_boundary.hpp"

namespace vellum::content {
namespace {

using cos::CosDict;
using cos::CosObject;
using doc::Document;
using RGB = std::array<double, 3>;
using Bytes = std::vector<std::byte>;
using Ops = std::vector<ContentOp>;
constexpr auto real = CosObject::make_real;

Error invalid_geometry() {
  return {ErrorCode::SyntaxError, 0, "Invalid page object geometry"};
}

bool finite(Rect box) {
  return std::isfinite(box.x0) && std::isfinite(box.x1) && std::isfinite(box.y0) &&
         std::isfinite(box.y1) && std::isfinite(box.width()) && std::isfinite(box.height());
}

bool finite(Matrix3x2 m) {
  return std::isfinite(m.a) && std::isfinite(m.b) && std::isfinite(m.c) && std::isfinite(m.d) &&
         std::isfinite(m.e) && std::isfinite(m.f);
}

RGB rgb(const ColorValue& color) {
  const auto& v = color.components;
  if (v.size() == 1) {
    return {v[0], v[0], v[0]};
  }
  if (v.size() == 4) {
    return {1 - std::min(1., v[0] + v[3]), 1 - std::min(1., v[1] + v[3]),
            1 - std::min(1., v[2] + v[3])};
  }
  return v.size() == 3 ? RGB{v[0], v[1], v[2]} : RGB{};
}

struct Run {
  bool isolated = false;  // The last paint before the matching Q.
  ContentOp show;
  TextObject text;
  TextState params;
  FontCache::Font font;
  Matrix3x2 after;
  std::optional<std::size_t> restore_line;
  bool clipped = false;
  bool actual_text = false;
};

struct FormEdit {
  FormInvocation invocation;
  std::string name;
  CosDict dict;
  CosDict resources;
  std::shared_ptr<Bytes> data;
};

bool local_resources(const Document& doc, const CosObject& value) {
  const auto* stream = value.as_stream();
  if (!stream) {
    return false;
  }
  auto resources = doc::detail::lookup(doc, stream->dict, "Resources");
  return resources && resources.value().is_dict();
}

// Appearance streams execute outside the page interpreter. Older PDFs
// occasionally let them inherit page names. Check all states, including
// rollover and down, before redirecting an existing page-level name.
bool independent_appearances(const Document& doc, const CosDict& page) {
  auto annotations = doc::detail::lookup(doc, page, "Annots");
  if (!annotations || annotations.value().is_null()) {
    return annotations.has_value();
  }
  const auto* array = annotations.value().as_array();
  auto remaining = doc.limits().max_container_elements;
  if (!array || array->elements.size() > remaining) {
    return false;
  }
  for (const auto& entry : array->elements) {
    auto annotation = doc.dereference(entry);
    if (!annotation || !annotation.value().is_dict()) {
      return false;
    }
    auto ap = doc::detail::lookup(doc, *annotation.value().as_dict(), "AP");
    if (!ap || (!ap.value().is_null() && !ap.value().is_dict())) {
      return false;
    }
    if (const auto* dict = ap.value().as_dict()) {
      for (auto key : {"N", "R", "D"}) {
        auto value = doc::detail::lookup(doc, *dict, key);
        if (!value) {
          return false;
        }
        if (const auto* states = value.value().as_dict()) {
          if (states->entries.size() > remaining) {
            return false;
          }
          remaining -= states->entries.size();
          for (const auto& state : states->entries) {
            auto stream = doc.dereference(state.value);
            if (!stream || !local_resources(doc, stream.value())) {
              return false;
            }
          }
        } else if (!value.value().is_null() && !local_resources(doc, value.value())) {
          return false;
        }
      }
    }
  }
  return true;
}

// Follow the interpreter's Form recursion. CTMs, font selection and glyph
// positions come from the VM. Byte spans and q/Q scopes are stream-local.
class Scan final : public IContentSink {
public:
  Scan(const Document& doc, const doc::PageInfo& page, std::optional<std::size_t> target = {},
       std::optional<std::size_t> last = {})
      : visual(detail::visual_transform(page.crop_box.value_or(page.media_box), page.rotate)),
        fonts_(doc),
        target_(target),
        last_(last.value_or(target.value_or(0))),
        remaining_(doc.limits().max_decompressed_bytes) {}

  Result<FormBytes> decode_form(const Document& doc, cos::CosRef ref,
                                const cos::CosStream& stream) override {
    // Repeated uses of one XObject are common. The interpreter still charges
    // each invocation against its aggregate content and operation budgets.
    if (!ref.obj_num || ref != last_ref_) {
      auto bytes = doc.decode_stream(stream);
      if (!bytes) {
        return bytes.error();
      }
      decoded_ = std::make_shared<Bytes>(std::move(bytes.value()));
      last_ref_ = ref;
    }
    return FormBytes(decoded_);
  }

  void on_begin_form_xobject(std::string_view, cos::CosRef ref, const cos::CosStream&,
                             const InterpreterState&) override {
    note_invocation(ref);
    path_.push_back({ref, begin_, end_});
    parents_.push_back(std::exchange(scope_, {}));
    scope_.first = objects.size();
    scope_.data = decoded_;
  }

  void on_end_form_xobject(std::string_view name, cos::CosRef, const cos::CosStream& stream,
                           const InterpreterState& state) override {
    // Collect only the selected invocation's ancestry, innermost first.
    // state.resources also covers old Forms with inherited resources.
    if (target_ && scope_.first <= *target_ && *target_ < objects.size()) {
      forms.push_back(
          {path_.back(), std::string(name), stream.dict, *state.resources, std::move(scope_.data)});
    }
    scope_ = std::move(parents_.back());
    parents_.pop_back();
    path_.pop_back();
  }

  void on_operator(const ContentOp& op, const InterpreterState& state) override {
    ++scope_.ops;
    if (target_ && op.op == "gs" && !state.graphics.soft_mask.is_null()) {
      const auto* mask = state.graphics.soft_mask.as_dict();
      if (mask) {
        auto form = doc::detail::lookup(fonts_.document(), *mask, "G");
        unknown_uses_ |= !form || !local_resources(fonts_.document(), form.value());
      } else {
        unknown_uses_ = true;
      }
    }
    begin_ = op.begin_offset;
    end_ = op.end_offset;
    // A layout hint is meaningful only in the exact sequence DP Tm Tj.
    // A later object-level edit breaks the sequence and invalidates the hint.
    if (op.op == "DP") {
      scope_.line = detail::paragraph_hint(op);
      scope_.positioned = false;
    } else if (scope_.line && !scope_.positioned && op.op == "Tm") {
      scope_.positioned = true;
    } else if (op.op != "Tj" || !scope_.positioned) {
      scope_.line.reset();
    }
    // A final "Do Q" or "Tj ET Q" can reuse its existing scope. Without
    // this, each drag would add another nesting level to the same paint.
    if (scope_.expect_q) {
      run.isolated = op.op == "Q";
    }
    scope_.expect_q = scope_.expect_et && op.op == "ET";
    scope_.expect_et = false;
    if (op.op == "q") {
      ++scope_.depth;
    } else if (op.op == "Q" && scope_.depth) {
      --scope_.depth;
    } else if (!scope_.depth) {
      scope_.unscoped = true;
    }
    if (op.op == "BT") {
      scope_.clipping = false;
    }
    if (!scope_.in_target) {
      return;
    }
    if (op.op == "ET" || op.op == "BT") {
      scope_.in_target = false;
    } else if (scope_.track_line) {
      if (op.op == "Td" || op.op == "TD" || op.op == "T*" || op.op == "'" || op.op == "\"") {
        run.restore_line = begin_;
        scope_.track_line = false;
      } else if (op.op == "Tm") {
        scope_.track_line = false;
      }
    }
  }

  Result<Point> show_text(const ContentOp& op, const InterpreterState& state) override {
    if (error) {
      return *error;
    }
    auto font = detail::selected_font(fonts_, state);
    if (!font) {
      return font.error();
    }
    const auto& ts = state.graphics.text_state;
    // Type 3 glyph programs can also resolve names outside this scan.
    unknown_uses_ |= font.value()->is_type3();
    scope_.clipping |= ts.render_mode >= 4;
    if (scope_.in_target && scope_.clipping) {
      run.clipped = true;
    }
    EditablePageObject item;
    item.paragraph_line = std::exchange(scope_.line, {});
    Matrix3x2 trm;
    std::optional<Matrix3x2> reading;
    bool project_glyphs = false;
    double previous_end = 0;
    bool previous_space = false;
    auto append_glyph = [&](const TextGlyph& glyph, const DecodedGlyph& code, std::size_t,
                            std::size_t byte, double) -> Result<void> {
      if (!finite(glyph.bbox) || !std::isfinite(glyph.font_size)) {
        return invalid_geometry();
      }
      if (item.text.empty()) {
        item.baseline_origin = glyph.baseline_origin;
        item.direction = glyph.direction;
        const auto tm = Matrix3x2::multiply(state.text.text_matrix,
                                            Matrix3x2::multiply(state.graphics.ctm, visual));
        trm = Matrix3x2::multiply(
            Matrix3x2::scale(ts.font_size * ts.horizontal_scale / 100, ts.font_size), tm);
        const Point down = glyph.is_vertical ? Point{-trm.a, -trm.b} : Point{-trm.c, -trm.d};
        const double length = std::hypot(down.x, down.y);
        if (length > 0) {
          item.line_direction = {down.x / length, down.y / length};
        }
        reading = detail::reading_axes(item).invert();
        // Axis-aligned boxes can be projected once at the end. A skewed
        // or rotated run needs its actual glyph corners before bounding.
        project_glyphs = reading && ((reading->a != 0 && reading->b != 0) ||
                                     (reading->c != 0 && reading->d != 0));
      }
      if (project_glyphs) {
        trm.e = glyph.baseline_origin.x;
        trm.f = glyph.baseline_origin.y;
        item.reading_bbox = item.reading_bbox.union_with(
            detail::glyph_box(*font.value(), code, Matrix3x2::multiply(trm, *reading)));
      }
      // TeX often represents spaces by TJ displacements. Match layout on the
      // writing axis, excluding Tc, and keep the original TJ on style edits.
      bool separate = false;
      if (op.op == "TJ") {
        const auto p = glyph.baseline_origin;
        const double x = p.x * glyph.direction.x + p.y * glyph.direction.y;
        const double space = glyph.space_width > 0 ? glyph.space_width : .33 * glyph.font_size;
        const bool blank = detail::whitespace(code.utf8);
        separate = byte == 0 && !previous_space && !blank && !item.text.empty() &&
                   detail::word_gap(x - previous_end, space, item.text, code.utf8);
        previous_space = blank;
        previous_end = x + glyph.advance + glyph.char_spacing;
      }
      if (code.utf8.size() > remaining_ || (separate && code.utf8.size() == remaining_)) {
        return Error{ErrorCode::DecompressionLimitExceeded, 0, "Extracted text exceeds byte limit"};
      }
      if (separate) {
        --remaining_;
        item.text += ' ';
      }
      remaining_ -= code.utf8.size();
      item.text += code.utf8;
      item.visual_bbox = item.visual_bbox.union_with(glyph.bbox);
      item.font_size = glyph.font_size;
      return {};
    };
    const auto advance = detail::position_text(*font.value(), op, state, visual, append_glyph);
    if (!advance || item.text.empty() || item.visual_bbox.empty() || !state.text.in_text ||
        ts.render_mode == 3 || ts.render_mode == 7) {
      return advance;
    }
    if (target_ && objects.size() >= *target_ && objects.size() <= last_) {
      if (*target_ != objects.size()) {
        previous_runs.push_back(std::exchange(run, {}));
      }
      scope_.in_target = scope_.track_line = true;
      run.show = op;
      run.text = state.text;
      run.params = ts;
      run.font = font.value();
      run.clipped = scope_.clipping;
      run.actual_text = std::ranges::any_of(
          state.marked_content, [](const auto& frame) { return frame.actual_text.has_value(); });
      const auto [dx, dy] = advance.value();
      run.after = Matrix3x2::multiply(Matrix3x2::translate(dx, dy), state.text.text_matrix);
    }
    const auto& base = font.value()->metrics().base_font;
    if (!project_glyphs && reading) {
      item.reading_bbox = reading->transform_rect(item.visual_bbox);
    }
    item.font_name = base.empty() ? ts.font_name : base;
    item.resource_name = ts.font_name;
    item.color_rgb = rgb(state.graphics.fill_color);
    if (ts.font_size != 0) {
      item.leading = std::abs(ts.leading / ts.font_size) * item.font_size;
    }
    append(std::move(item), state);
    return advance;
  }

  void on_xobject_image(std::string_view name, cos::CosRef ref, const cos::CosStream& stream,
                        const InterpreterState& state) override {
    if (error) {
      return;
    }
    note_invocation(ref);
    EditablePageObject item;
    item.kind = PageObjectKind::Image;
    item.resource_name = name;
    item.visual_bbox = Matrix3x2::multiply(state.graphics.ctm, visual).transform_rect({0, 0, 1, 1});
    const auto dimension = [&](std::string_view key) -> std::uint32_t {
      auto field = doc::detail::lookup(fonts_.document(), stream.dict, key);
      if (!field) {
        error = field.error();
        return 0;
      }
      const auto n = field.value().as_int().value_or(0);
      return std::in_range<std::uint32_t>(n) ? static_cast<std::uint32_t>(n) : 0;
    };
    item.pixel_width = dimension("Width");
    item.pixel_height = dimension("Height");
    if (!item.visual_bbox.empty()) {
      append(std::move(item), state);
    }
  }

  Matrix3x2 visual;
  bool sole_invocation(cos::CosRef ref) const {
    const auto it = repeated_.find(ref);
    return !unknown_uses_ && it != repeated_.end() && !it->second;
  }
  bool unscoped() const { return scope_.unscoped; }
  std::size_t open_scopes() const { return scope_.depth; }
  std::vector<EditablePageObject> objects;
  std::vector<FormEdit> forms;
  Run run;
  std::vector<Run> previous_runs;
  std::optional<Error> error;

private:
  void note_invocation(cos::CosRef ref) {
    // Count executions, not dictionary entries. This includes uses in
    // inherited scopes and under aliases, both before and after the target.
    // Keep an untracked reference conservative when the table reaches its cap.
    if (target_ && ref.obj_num) {
      if (auto it = repeated_.find(ref); it != repeated_.end()) {
        it->second = true;
      } else if (repeated_.size() < fonts_.document().limits().max_container_elements) {
        repeated_.emplace(ref, false);
      }
    }
  }

  void append(EditablePageObject item, const InterpreterState& state) {
    if (!finite(item.visual_bbox) || !finite(state.graphics.ctm)) {
      error = invalid_geometry();
      return;
    }
    const auto length =
        item.resource_name.size() + item.font_name.size() + path_.size() * sizeof(FormInvocation) +
        (item.paragraph_line ? static_cast<std::size_t>(std::abs(item.paragraph_line->separator)) +
                                   item.paragraph_line->trailing_breaks
                             : 0U);
    if (objects.size() >= fonts_.document().limits().max_container_elements ||
        length > remaining_) {
      error = Error{ErrorCode::ContainerLimitExceeded, 0, "Too many page objects"};
      return;
    }
    remaining_ -= length;
    item.id = objects.size();
    item.form_path = path_;
    item.op_index = scope_.ops - 1;
    item.begin_offset = begin_;
    item.end_offset = end_;
    item.ctm = state.graphics.ctm;
    if (target_ && item.id >= *target_ && item.id <= last_ && scope_.depth) {
      scope_.expect_et = item.kind == PageObjectKind::Text;
      scope_.expect_q = item.kind == PageObjectKind::Image;
    }
    objects.push_back(std::move(item));
  }

  FontCache fonts_;
  std::optional<std::size_t> target_;
  std::size_t last_;
  std::size_t remaining_, begin_ = 0, end_ = 0;
  struct Scope {
    std::size_t first = 0;
    std::shared_ptr<Bytes> data;
    std::optional<ParagraphLine> line;
    bool positioned = false;
    std::size_t ops = 0, depth = 0;
    bool unscoped = false;  // A CTM, clip or blend mode may remain active.
    bool expect_et = false, expect_q = false;
    bool in_target = false, track_line = false, clipping = false;
  };
  Scope scope_;
  cos::CosRef last_ref_{};
  std::shared_ptr<Bytes> decoded_;
  std::vector<Scope> parents_;
  std::vector<FormInvocation> path_;
  std::map<cos::CosRef, bool> repeated_;
  bool unknown_uses_ = false;
};

ContentOp matrix_op(std::string op, const Matrix3x2& m) {
  return {std::move(op), {real(m.a), real(m.b), real(m.c), real(m.d), real(m.e), real(m.f)}, {}};
}

struct PageEdit {
  Document& draft;
  CosDict& resources;
  const Scan& snapshot;
  const CosDict* page_owner = nullptr;
  Matrix3x2 visual = snapshot.visual;

  Result<std::string> bind(std::string category, std::string prefix, CosObject value,
                           std::size_t suffix = 0);
  Result<std::string> bind_xobject(std::string prefix, cos::CosRef ref, std::string_view previous);
  Result<std::string> bind_image(std::span<const std::byte> bytes, std::string_view previous = {});
};

struct Replacement {
  std::size_t begin, end;
  std::string content;
};

struct Edit : PageEdit {
  const EditablePageObject& item;
  const Run& run;
  Ops ops{};

  Result<void> image(std::optional<Rect> bounds, std::optional<std::span<const std::byte>> bytes);
  Result<void> text(std::string_view utf8, std::optional<double> size, std::optional<RGB> color,
                    std::optional<Point> delta, const std::optional<doc::FontSpec>& spec = {});
  Result<std::string> original_font();
  Result<void> begin_text(std::string_view utf8, bool painting);
  void end_text(bool painting);
  void apply_color(RGB color);
  Result<void> paragraph(const EditableParagraph& block, std::string_view text,
                         std::string_view printable, const std::optional<doc::FontSpec>& spec,
                         double size, std::optional<RGB> color, Rect box, const Scan& scan);
  void collect_splices(std::vector<Replacement>& changes) const;
};

// Copy both levels of potentially shared or inherited resource dictionaries.
// Never change the target of an existing name, even for another Do on this page.
Result<std::string> PageEdit::bind(std::string category, std::string prefix, CosObject value,
                                   std::size_t suffix) {
  auto group = doc::detail::optional_dict(draft, resources, category);
  if (!group) {
    return group.error();
  }
  if (group.value().entries.size() >= draft.limits().max_container_elements) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many page resources"};
  }
  std::string name = suffix ? prefix + std::to_string(suffix) : prefix;
  while (group.value().contains(name)) {
    name = prefix + std::to_string(++suffix);
  }
  group.value().set(name, std::move(value));
  resources.set(std::move(category), CosObject::make_dict(std::move(group.value())));
  return name;
}

Result<std::string> PageEdit::bind_xobject(std::string prefix, cos::CosRef ref,
                                           std::string_view previous) {
  if (!previous.empty()) {
    auto group = doc::detail::optional_dict(draft, resources, "XObject");
    if (!group) {
      return group.error();
    }
    // A name which paints just once can be redirected in this private
    // dictionary. Later edits reuse the name, leaving the previous clone
    // unreachable so that a full write can collect it.
    auto* binding = group.value().get_mut(previous);
    if (binding && snapshot.sole_invocation(binding->as_ref().value_or(cos::CosRef{})) &&
        (!page_owner || independent_appearances(draft, *page_owner))) {
      *binding = CosObject(ref);
      resources.set("XObject", CosObject::make_dict(std::move(group.value())));
      return std::string(previous);
    }
  }
  // Repeated Do, alias or ambiguous reference. Give only this invocation a
  // fresh binding, leaving all existing names and dictionaries untouched.
  return bind("XObject", std::move(prefix), CosObject(ref), 1);
}

Result<std::string> PageEdit::bind_image(std::span<const std::byte> bytes,
                                         std::string_view previous) {
  auto ref = detail::import_page_image(draft, bytes);
  if (!ref) {
    return ref.error();
  }
  return bind_xobject("VellumImage", ref.value(), previous);
}

Result<void> Edit::image(std::optional<Rect> bounds,
                         std::optional<std::span<const std::byte>> bytes) {
  if (item.kind != PageObjectKind::Image) {
    return Error{ErrorCode::SyntaxError, 0, "Expected a page image"};
  }
  std::string name = item.resource_name;
  if (bytes) {
    auto binding = bind_image(*bytes, name);
    if (!binding) {
      return binding.error();
    }
    name = std::move(binding.value());
  }
  if (!run.isolated) {
    ops.push_back({"q", {}, {}});
  }
  if (bounds) {
    const auto ctm = Matrix3x2::multiply(item.ctm, visual);
    const auto inverse = ctm.invert();
    if (!inverse || bounds->empty() || !finite(*bounds)) {
      return invalid_geometry();
    }
    // Conjugate the visual translation/scale into local image space. This
    // preserves skew, reflection and rotation, including the page rotation.
    const auto old = item.visual_bbox;
    const double sx = bounds->width() / old.width(), sy = bounds->height() / old.height();
    const Matrix3x2 fit{sx, 0, 0, sy, bounds->x0 - old.x0 * sx, bounds->y0 - old.y0 * sy};
    const auto cm = Matrix3x2::multiply(Matrix3x2::multiply(ctm, fit), *inverse);
    if (!finite(cm) || !cm.invert()) {
      return invalid_geometry();
    }
    ops.push_back(matrix_op("cm", cm));
  }
  ops.push_back({"Do", {CosObject::make_name(std::move(name))}, {}});
  if (!run.isolated) {
    ops.push_back({"Q", {}, {}});
  }
  return {};
}

// Invert only known mappings. A composite CMap may use several code lengths,
// so reuse its actual byte sequences and verify the complete concatenation.
std::optional<std::string> encode(const PdfFont& font, const ContentOp& original,
                                  std::string_view text, std::span<const Run> other = {}) {
  std::map<std::string, std::string, std::less<>> codes;
  const auto collect = [&](std::string_view raw) {
    for (const auto& glyph : font.decode_string(raw)) {
      if (!glyph.utf8.empty() && glyph.utf8 != "\xef\xbf\xbd") {
        codes.try_emplace(glyph.utf8, raw.substr(0, glyph.byte_length));
      }
      raw.remove_prefix(glyph.byte_length);
    }
  };
  const auto collect_show = [&](const ContentOp& op) {
    for (const auto& part : detail::show_items(op)) {
      if (const auto* string = part.as_string()) {
        collect(string->bytes);
      }
    }
  };
  collect_show(original);
  for (const auto& line : other) {
    if (line.font.get() == &font) {
      collect_show(line.show);
    }
  }
  std::string table;
  for (unsigned i = 0; i < 256; ++i) {
    table += static_cast<char>(i);
  }
  collect(table);
  std::string raw;
  std::optional<std::map<std::uint32_t, std::uint16_t>> identity;
  auto todo = text;
  while (!todo.empty()) {
    const auto before = todo;
    auto scalar = doc::detail::next_scalar(todo);
    if (!scalar) {
      return {};
    }
    const auto it = codes.find(before.substr(0, before.size() - todo.size()));
    if (it != codes.end()) {
      raw += it->second;
    } else {
      // A bare CID-keyed CFF has no SFNT cmap. Recover characters removed
      // by an earlier edit from the subset's /ToUnicode, even for aliases.
      if (!identity) {
        identity = font.identity_codes();
      }
      auto found = identity->find(scalar.value());
      const auto& tt = font.metrics().truetype;
      const auto code = found != identity->end() ? found->second
                        : tt                     ? tt->unicode_to_gid(scalar.value())
                                                 : 0;
      if (!code) {
        return {};
      }
      raw += static_cast<char>(code >> 8);
      raw += static_cast<char>(code & 255);
    }
  }
  std::string decoded;
  for (const auto& glyph : font.decode_string(raw)) {
    decoded += glyph.utf8;
  }
  if (decoded != text) {
    return {};
  }
  return raw;
}

Result<std::string> Edit::original_font() {
  // A /Font selected via gs or inherited by a Form may have no local Tf binding.
  const auto& name = run.params.font_name;
  const auto& font = run.params.font;
  if (!font.is_null()) {
    auto fonts = doc::detail::optional_dict(draft, resources, "Font");
    if (!fonts) {
      return fonts.error();
    }
    const auto* old = fonts.value().get(name);
    if (!old ||
        (font.is_dict() ? old->as_dict() != font.as_dict() : old->as_ref() != font.as_ref())) {
      return bind("Font", "VellumFont", font);
    }
  }
  return name;
}

void Edit::apply_color(RGB color) {
  const auto [r, g, b] = color;
  ops.push_back({"rg", {real(r), real(g), real(b)}, {}});
  if (run.params.render_mode == 1 || run.params.render_mode == 2) {
    ops.push_back({"RG", {real(r), real(g), real(b)}, {}});
  }
}

Result<void> Edit::begin_text(std::string_view utf8, bool painting) {
  if (item.kind != PageObjectKind::Text) {
    return Error{ErrorCode::SyntaxError, 0, "Expected page text"};
  }
  if (run.clipped) {
    // ET commits a text clipping path. Splitting such a text object would
    // also change the clip for other operations in that object.
    return Error{ErrorCode::NotImplemented, 0, "Cannot edit text used for clipping"};
  }
  if (utf8 != item.text && run.actual_text) {
    return Error{ErrorCode::NotImplemented, 0, "Cannot replace text with an ActualText override"};
  }
  if (utf8.size() > draft.limits().max_string_bytes) {
    return Error{ErrorCode::StringLimitExceeded, 0, "Text exceeds byte limit"};
  }
  if (!finite(run.after) || !finite(run.text.text_line_matrix)) {
    return invalid_geometry();
  }

  // The quote operators permanently set spacing and/or advance the line.
  // Their non-painting effects must survive deletion too.
  const auto& source = run.show;
  if (source.op == "\"") {
    ops.push_back({"Tw", {source.operands[0]}, {}});
    ops.push_back({"Tc", {source.operands[1]}, {}});
  }
  // q/Q are special graphics state operators, outside BT..ET. Put only
  // the edited paint in this scope, retaining the encoded TJ if unchanged.
  if (painting && !run.isolated) {
    ops.insert(ops.end(), {{"ET", {}, {}}, {"q", {}, {}}, {"BT", {}, {}}});
  }
  return {};
}

void Edit::end_text(bool painting) {
  if (painting && !run.isolated) {
    ops.insert(ops.end(), {{"ET", {}, {}}, {"Q", {}, {}}, {"BT", {}, {}}});
  }
  // Tm and Tlm are independent of q/Q. Reinstate the unedited end position
  // for following shows, then restore Tlm at its first use by Td, TD or T*.
  if (!run.isolated) {
    ops.push_back(matrix_op("Tm", run.after));
  }
}

Result<void> Edit::text(std::string_view utf8, std::optional<double> size, std::optional<RGB> color,
                        std::optional<Point> delta, const std::optional<doc::FontSpec>& spec) {
  if (auto status = begin_text(utf8, !utf8.empty()); !status) {
    return status;
  }
  if ((size && (!std::isfinite(*size) || *size <= 0)) ||
      (color && !std::ranges::all_of(*color, [](double c) { return c >= 0 && c <= 1; })) ||
      (delta && (!std::isfinite(delta->x) || !std::isfinite(delta->y)))) {
    return invalid_geometry();
  }
  if (!utf8.empty()) {
    const auto& source = run.show;
    auto font = run.font;
    auto name = run.params.font_name;
    auto show = source.op == "TJ" ? source : ContentOp{"Tj", {source.operands.back()}, {}};
    bool set_font = size && *size != item.font_size;
    if (spec || utf8 != item.text) {
      auto raw = spec ? std::nullopt : encode(*font, source, utf8);
      bool hex = true;
      if (!raw) {
        const doc::FontSpec fallback{doc::FontKind::Builtin, "Helvetica"};
        auto embedded = doc::embed_font_for_text(draft, spec ? *spec : fallback, utf8);
        if (!embedded) {
          return embedded.error();
        }
        auto& face = embedded.value();
        if (!face.can_encode(utf8)) {
          return Error{ErrorCode::NotImplemented, 0,
                       spec ? "The selected font cannot display all characters"
                            : "Text cannot be represented by this font or Helvetica"};
        }
        raw = face.encode_utf8(utf8);
        hex = face.is_composite;
        auto parsed = FontCache(draft).get_object(face.font_resource);
        if (!parsed) {
          return parsed.error();
        }
        font = std::move(parsed.value());
        auto key = bind("Font", "VellumFont", std::move(face.font_resource));
        if (!key) {
          return key.error();
        }
        name = std::move(key.value());
        set_font = true;
      }
      show = {"Tj", {CosObject::make_string(std::move(*raw), hex)}, {}};
    }
    InterpreterState state;
    state.graphics.ctm = item.ctm;
    state.graphics.text_state = run.params;
    state.text = run.text;
    auto& tf = state.graphics.text_state.font_size;
    if (size && *size != item.font_size) {
      tf *= *size / item.font_size;
      if (!std::isfinite(tf) || tf == 0) {
        return invalid_geometry();
      }
    }
    if (set_font && font == run.font) {
      auto key = original_font();
      if (!key) {
        return key.error();
      }
      name = std::move(key.value());
    }

    auto tm = run.text.text_matrix;
    if (delta) {
      // The inspector edits the top-left of the visual bounds. A change in
      // font, size or string length can change this point on a rotated page.
      Rect bounds;
      auto measured = detail::position_text(*font, show, state, visual,
                                            [&](const TextGlyph& glyph, const DecodedGlyph&,
                                                std::size_t, std::size_t, double) -> Result<void> {
                                              bounds = bounds.union_with(glyph.bbox);
                                              return {};
                                            });
      if (!measured) {
        return measured.error();
      }
      auto inverse = Matrix3x2::multiply(item.ctm, visual).invert();
      if (!inverse || !finite(bounds)) {
        return invalid_geometry();
      }
      inverse->e = inverse->f = 0;  // Transform a displacement, not a point.
      const auto adjustment = inverse->transform_point(item.visual_bbox.x0 + delta->x - bounds.x0,
                                                       item.visual_bbox.y0 + delta->y - bounds.y0);
      tm.e += adjustment.x;
      tm.f += adjustment.y;
      if (!finite(tm)) {
        return invalid_geometry();
      }
    }
    if (set_font) {
      ops.push_back({"Tf", {CosObject::make_name(name), real(tf)}, {}});
    }
    if (color) {
      apply_color(*color);
    }
    ops.push_back(matrix_op("Tm", tm));
    ops.push_back(std::move(show));
  }
  end_text(!utf8.empty());
  return {};
}

Result<void> Edit::paragraph(const EditableParagraph& block, std::string_view text,
                             std::string_view printable, const std::optional<doc::FontSpec>& spec,
                             double size, std::optional<RGB> color, Rect box, const Scan& scan) {
  if (printable.empty()) {
    return {};
  }
  const auto ctm = Matrix3x2::multiply(item.ctm, visual);
  const auto inverse = ctm.invert();
  if (!inverse || !(item.font_size > 0)) {
    return invalid_geometry();
  }
  auto font = run.font;
  auto raw = spec ? std::nullopt : encode(*font, scan.run.show, printable, scan.previous_runs);
  std::string name;
  if (!raw) {
    // Some Standard 14 fonts have a custom encoding. If an inserted
    // character needs WinAnsi, rebind the same face with that encoding.
    auto embedded = spec ? doc::embed_font_for_text(draft, *spec, printable)
                         : doc::builtin_font(item.font_name);
    if (!embedded && spec) {
      return embedded.error();
    }
    if (!embedded || !embedded.value().can_encode(printable)) {
      return Error{ErrorCode::NotImplemented, 0,
                   spec ? "The selected font cannot display all characters"
                        : "The original font cannot display all characters"};
    }
    auto& face = embedded.value();
    raw = face.encode_utf8(printable);
    auto parsed = FontCache(draft).get_object(face.font_resource);
    if (!parsed) {
      return parsed.error();
    }
    font = std::move(parsed.value());
    auto key = bind("Font", "VellumFont", std::move(face.font_resource));
    if (!key) {
      return key.error();
    }
    name = std::move(key.value());
  } else if (size != run.params.font_size) {
    auto key = original_font();
    if (!key) {
      return key.error();
    }
    name = std::move(key.value());
  }

  // Measure in visual points, folding the old Tz and relative em scale
  // into the new Tm. Explicit letter/word spacing from justified source
  // lines must not be inherited by the newly wrapped text.
  const auto tm = Matrix3x2::multiply(run.text.text_matrix, ctm);
  const double width_scale = std::abs(run.params.font_size * run.params.horizontal_scale / 100) *
                             std::hypot(tm.a, tm.b) / item.font_size;
  const auto& limits = draft.limits();
  auto lines = detail::reflow(
      {block, *font, text, *raw, size, box, detail::reading_axes(item), width_scale, *inverse,
       std::min(limits.max_container_elements, limits.max_content_ops / 3)});
  if (!lines) {
    return lines.error();
  }
  if (!name.empty()) {
    ops.push_back({"Tf", {CosObject::make_name(name), real(size)}, {}});
  }
  if (color) {
    apply_color(*color);
  }
  if (run.params.char_space != 0) {
    ops.push_back({"Tc", {real(0)}, {}});
  }
  if (run.params.word_space != 0) {
    ops.push_back({"Tw", {real(0)}, {}});
  }
  if (run.params.horizontal_scale != 100) {
    ops.push_back({"Tz", {real(100)}, {}});
  }
  if (run.params.rise != 0) {
    ops.push_back({"Ts", {real(0)}, {}});
  }
  for (auto& op : lines.value()) {
    ops.push_back(std::move(op));
  }
  return {};
}

void Edit::collect_splices(std::vector<Replacement>& changes) const {
  // Always delimit the inserted operators, including adjacency to a comment
  // or a name whose leading slash was the previous keyword's delimiter.
  changes.push_back({item.begin_offset, item.end_offset, "\n" + serialize_content_ops(ops)});
  if (run.restore_line) {
    const auto tm = matrix_op("Tm", run.text.text_line_matrix);
    changes.push_back(
        {*run.restore_line, *run.restore_line, "\n" + serialize_content_ops(std::span(&tm, 1))});
  }
}

Result<void> splice_content(Bytes& bytes, std::vector<Replacement> changes, std::size_t limit) {
  // At a shared offset a restoration must precede the replacement of the
  // following show. Never rely on offsets into already edited content.
  std::stable_sort(changes.begin(), changes.end(), [](const auto& a, const auto& b) {
    return a.begin < b.begin || (a.begin == b.begin && a.end < b.end);
  });
  std::size_t keep = bytes.size(), added = 0, cursor = 0;
  for (const auto& part : changes) {
    if (part.begin < cursor || part.end < part.begin || part.end > bytes.size()) {
      return Error{ErrorCode::SyntaxError, part.begin, "Invalid content edit range"};
    }
    if (part.content.size() > limit - added) {
      return Error{ErrorCode::DecompressionLimitExceeded, 0, "Content stream exceeds byte limit"};
    }
    keep -= part.end - part.begin;
    added += part.content.size();
    cursor = part.end;
  }
  if (keep > limit - added) {
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "Content stream exceeds byte limit"};
  }
  const std::span<const std::byte> original(bytes);
  Bytes data;
  data.reserve(keep + added);
  const auto append = [&](std::span<const std::byte> part) {
    data.insert(data.end(), part.begin(), part.end());
  };
  cursor = 0;
  for (const auto& part : changes) {
    append(original.subspan(cursor, part.begin - cursor));
    append(std::as_bytes(std::span(part.content)));
    cursor = part.end;
  }
  append(original.subspan(cursor));
  bytes = std::move(data);
  return {};
}

// Publish a persistent copy of the edited path. References may be shared by
// other pages, so never overwrite a stream or a resource dictionary in place.
// Return whether the page content itself needs replacement.
Result<bool> publish_forms(PageEdit page, Bytes& data, Scan& scan) {
  auto& forms = scan.forms;
  bool changed = true;
  for (std::size_t i = 0; i < forms.size(); ++i) {
    auto& form = forms[i];
    form.dict.set("Resources", CosObject::make_dict(std::move(form.resources)));
    auto ref = doc::detail::allocate(page.draft, {});
    if (!ref) {
      return ref.error();
    }
    // Input may have been compressed or encrypted. Store decoded bytes and
    // discard the old filter chain while retaining BBox, Matrix, Group, etc.
    auto status =
        page.draft.set_stream_data(ref.value(), std::move(form.dict), std::move(*form.data), false);
    if (!status) {
      return status.error();
    }
    const bool root = i + 1 == forms.size();
    PageEdit parent{page.draft, root ? page.resources : forms[i + 1].resources, scan,
                    root ? page.page_owner : nullptr};
    const auto& call = form.invocation;
    auto name = parent.bind_xobject("VellumForm", ref.value(), form.name);
    if (!name) {
      return name.error();
    }
    if (name.value() == form.name) {
      changed = false;
      continue;
    }
    auto& parent_data = root ? data : *forms[i + 1].data;
    status = splice_content(parent_data,
                            {{call.begin_offset, call.end_offset, "\n/" + name.value() + " Do\n"}},
                            page.draft.limits().max_decompressed_bytes);
    if (!status) {
      return status.error();
    }
    changed = true;
  }
  return changed;
}

template <typename Change>
Result<void> rewrite_page(Document& doc, std::size_t index, std::optional<std::size_t> id,
                          Change change, std::optional<std::size_t> last_id = {}) {
  auto page = doc::resolve_page(doc, index);
  if (!page) {
    return page.error();
  }
  auto data = doc::page_content_bytes(doc, page.value().dict);
  if (!data) {
    return data.error();
  }
  auto resources = doc::detail::optional_dict(doc, page.value().dict, "Resources");
  if (!resources) {
    return resources.error();
  }
  Scan scan(doc, page.value().info, id, last_id);
  auto status = ContentInterpreter::interpret_stream(doc, data.value(), resources.value(), scan);
  if (!status) {
    return status.error();
  }
  if (scan.error) {
    return *scan.error;
  }
  if (id && (*id >= scan.objects.size() || last_id.value_or(*id) >= scan.objects.size())) {
    return Error{ErrorCode::NotFound, 0, "Page object index out of range"};
  }
  if (id && last_id) {
    for (std::size_t i = *id; i <= *last_id; ++i) {
      if (scan.objects[i].form_path != scan.objects[*id].form_path) {
        return Error{ErrorCode::SyntaxError, 0, "Cannot splice across Form invocations"};
      }
    }
  }
  auto draft = doc;
  auto& forms = scan.forms;
  PageEdit edit{draft, forms.empty() ? resources.value() : forms.front().resources, scan,
                forms.empty() ? &page.value().dict : nullptr};
  auto& target_data = forms.empty() ? data.value() : *forms.front().data;
  if (auto result = change(edit, scan, target_data); !result) {
    return result.error();
  }
  auto changed =
      publish_forms({draft, resources.value(), scan, &page.value().dict}, data.value(), scan);
  if (!changed) {
    return changed.error();
  }

  // Validate nesting, operation limits and new bindings before committing the
  // draft. The original page and shared streams stay intact on failure.
  Scan check(draft, page.value().info);
  status = ContentInterpreter::interpret_stream(draft, data.value(), resources.value(), check);
  if (!status) {
    return status.error();
  }
  if (check.error) {
    return *check.error;
  }
  if (!id && (check.objects.size() != scan.objects.size() + 1 ||
              check.objects.back().kind != PageObjectKind::Image)) {
    return invalid_geometry();
  }
  auto& [info, dict] = page.value();
  if (changed.value()) {
    auto content = doc::detail::store_stream(draft, {}, std::move(data.value()));
    if (!content) {
      return content.error();
    }
    dict.set("Contents", CosObject(content.value()));
  }
  dict.set("Resources", CosObject::make_dict(std::move(resources.value())));
  status = draft.replace_object(info.ref, CosObject::make_dict(std::move(dict)));
  if (!status) {
    return status.error();
  }
  doc = std::move(draft);
  return {};
}

template <typename Change>
Result<void> rewrite(Document& doc, std::size_t index, std::size_t id, Change change) {
  return rewrite_page(doc, index, id, [&](PageEdit page, const Scan& scan, Bytes& data) {
    Edit edit{page, scan.objects[id], scan.run};
    if (auto status = change(edit); !status) {
      return status;
    }
    std::vector<Replacement> changes;
    edit.collect_splices(changes);
    return splice_content(data, std::move(changes), edit.draft.limits().max_decompressed_bytes);
  });
}

}  // namespace

Result<std::vector<EditablePageObject>> list_page_objects(const Document& doc,
                                                          std::size_t page_index) {
  auto page = doc::resolve_page(doc, page_index);
  if (!page) {
    return page.error();
  }
  Scan scan(doc, page.value().info);
  if (auto result = ContentInterpreter::interpret_resolved_page(doc, page.value(), scan); !result) {
    return result.error();
  }
  if (scan.error) {
    return *scan.error;
  }
  return std::move(scan.objects);
}

Result<void> move_page_object(Document& doc, std::size_t page_index, std::size_t object_id,
                              double visual_dx, double visual_dy) {
  return rewrite(doc, page_index, object_id, [&](Edit& edit) {
    if (edit.item.kind == PageObjectKind::Text) {
      return edit.text(edit.item.text, {}, {}, Point{visual_dx, visual_dy});
    }
    const auto box = edit.item.visual_bbox;
    return edit.image(
        Rect{box.x0 + visual_dx, box.y0 + visual_dy, box.x1 + visual_dx, box.y1 + visual_dy}, {});
  });
}

Result<void> resize_page_image(Document& doc, std::size_t page_index, std::size_t object_id,
                               Rect new_visual_bbox) {
  return rewrite(doc, page_index, object_id,
                 [&](Edit& edit) { return edit.image(new_visual_bbox, {}); });
}

Result<void> replace_page_image(Document& doc, std::size_t page_index, std::size_t object_id,
                                std::span<const std::byte> png_or_jpeg_bytes) {
  return rewrite(doc, page_index, object_id,
                 [&](Edit& edit) { return edit.image({}, png_or_jpeg_bytes); });
}

Result<std::size_t> insert_page_image(Document& doc, std::size_t page_index, Rect visual_rect,
                                      std::span<const std::byte> png_or_jpeg_bytes) {
  if (visual_rect.empty() || !finite(visual_rect)) {
    return invalid_geometry();
  }
  std::size_t id = 0;
  auto append = [&](PageEdit edit, const Scan& scan, Bytes& data) -> Result<void> {
    // Image samples start at the top of the PDF unit square. Keep the image
    // upright on screen even when the cropped page is rotated.
    const Matrix3x2 placement{visual_rect.width(), 0, 0, -visual_rect.height(), visual_rect.x0,
                              visual_rect.y1};
    const auto inverse = edit.visual.invert();
    if (!inverse) {
      return invalid_geometry();
    }
    const auto cm = Matrix3x2::multiply(placement, *inverse);
    if (!finite(cm) || !cm.invert()) {
      return invalid_geometry();
    }
    auto name = edit.bind_image(png_or_jpeg_bytes);
    if (!name) {
      return name.error();
    }
    // Isolate any pre-existing clip, CTM or opacity only once. Subsequent
    // insertions already start in the default state and do not nest further.
    std::string suffix = "\n";
    for (std::size_t i = 0; i < scan.open_scopes() + scan.unscoped(); ++i) {
      suffix += "Q\n";
    }
    const Ops ops{{"q", {}, {}},
                  matrix_op("cm", cm),
                  {"Do", {CosObject::make_name(std::move(name.value()))}, {}},
                  {"Q", {}, {}}};
    suffix += serialize_content_ops(ops);
    const auto extra = suffix.size() + (scan.unscoped() ? 2U : 0U);
    if (extra > edit.draft.limits().max_decompressed_bytes - data.size()) {
      return Error{ErrorCode::DecompressionLimitExceeded, 0, "Content stream exceeds byte limit"};
    }
    data.reserve(data.size() + extra);
    if (scan.unscoped()) {
      data.insert(data.begin(), {std::byte{'q'}, std::byte{'\n'}});
    }
    const auto bytes = std::as_bytes(std::span(suffix));
    data.insert(data.end(), bytes.begin(), bytes.end());
    id = scan.objects.size();
    return {};
  };
  if (auto status = rewrite_page(doc, page_index, std::nullopt, append); !status) {
    return status.error();
  }
  return id;
}

Result<void> edit_page_text(Document& doc, std::size_t page_index, std::size_t object_id,
                            std::string_view new_utf8_text, std::optional<double> font_size,
                            std::optional<RGB> color_rgb, std::optional<Point> visual_delta,
                            std::optional<doc::FontSpec> font) {
  return rewrite(doc, page_index, object_id, [&](Edit& edit) {
    return edit.text(new_utf8_text, font_size, color_rgb, visual_delta, font);
  });
}

Result<void> edit_page_paragraph(Document& doc, std::size_t page_index, std::size_t paragraph_id,
                                 std::string_view new_utf8_text, std::optional<doc::FontSpec> font,
                                 std::optional<double> font_size, std::optional<RGB> color_rgb,
                                 std::optional<Rect> visual_rect) {
  if (new_utf8_text.size() > doc.limits().max_string_bytes) {
    return Error{ErrorCode::StringLimitExceeded, 0, "Text exceeds byte limit"};
  }
  auto blocks = list_page_paragraphs(doc, page_index);
  if (!blocks) {
    return blocks.error();
  }
  if (paragraph_id >= blocks.value().size()) {
    return Error{ErrorCode::NotFound, 0, "Paragraph index out of range"};
  }
  const auto& block = blocks.value()[paragraph_id];
  const auto box = visual_rect.value_or(block.visual_bbox);
  const auto size = font_size.value_or(block.font_size);
  if (box.empty() || !finite(box) || size <= 0 || !std::isfinite(size) ||
      (color_rgb && !std::ranges::all_of(*color_rgb, [](double c) { return c >= 0 && c <= 1; }))) {
    return Error{ErrorCode::SyntaxError, 0, "Invalid paragraph geometry"};
  }

  std::string text, printable;
  while (!new_utf8_text.empty()) {
    auto scalar = doc::detail::next_scalar(new_utf8_text);
    if (!scalar) {
      return scalar.error();
    }
    const auto cp = scalar.value();
    if (cp == '\r' || cp == '\n' || cp == 0x2028 || cp == 0x2029) {
      text += '\n';
      if (cp == '\r' && new_utf8_text.starts_with('\n')) {
        new_utf8_text.remove_prefix(1);
      }
    } else {
      doc::detail::append_utf8(text, cp == '\t' ? ' ' : cp);
      doc::detail::append_utf8(printable, cp == '\t' ? ' ' : cp);
    }
  }
  const auto first = block.object_ids.front();
  const auto last = block.object_ids.back();
  const auto change = [&](PageEdit page, const Scan& scan, Bytes& data) -> Result<void> {
    if (scan.previous_runs.size() != last - first) {
      return Error{ErrorCode::SyntaxError, 0, "Expected page text"};
    }
    const auto source = [&](std::size_t id) -> const Run& {
      return id == last ? scan.run : scan.previous_runs[id - first];
    };
    const auto& anchor = scan.objects[first];
    Edit paint{page, anchor, source(first)};
    if (auto result = paint.paragraph(block, text, printable, font, size, color_rgb, box, scan);
        !result) {
      return result;
    }

    // Re-edit an isolated DP Tm Tj sequence in place. The scanner has
    // verified those operators and the grouping requires consecutive
    // triples. Hints never supply offsets or authorize deleting other ops.
    std::vector<Replacement> changes;
    const bool contiguous = anchor.paragraph_line && scan.run.isolated;
    for (const auto id : block.object_ids) {
      const auto& run = source(id);
      Edit erase{page, scan.objects[id], run};
      // Retain the nonpainting side effects of Tj, TJ, ' and " and reject
      // clipping or ActualText even if only one line of the block uses it.
      const bool painting = !contiguous && id == first && !paint.ops.empty();
      if (auto result = erase.begin_text({}, painting); !result) {
        return result;
      }
      if (contiguous) {
        continue;
      }
      if (painting) {
        for (auto& op : paint.ops) {
          erase.ops.push_back(std::move(op));
        }
      }
      erase.end_text(painting);
      erase.collect_splices(changes);
    }
    if (contiguous) {
      changes.push_back({anchor.paragraph_line->marker_offset, scan.objects[last].end_offset,
                         "\n" + serialize_content_ops(paint.ops)});
    }
    return splice_content(data, std::move(changes), doc.limits().max_decompressed_bytes);
  };
  return rewrite_page(doc, page_index, first, change, last);
}

Result<void> delete_page_object(Document& doc, std::size_t page_index, std::size_t object_id) {
  return rewrite(doc, page_index, object_id, [](Edit& edit) {
    return edit.item.kind == PageObjectKind::Image ? Result<void>{} : edit.text({}, {}, {}, {});
  });
}

}  // namespace vellum::content
