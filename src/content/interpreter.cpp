#include "vellum/content/interpreter.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <utility>

#include "content_parser.hpp"
#include "vellum/doc/pages.hpp"

namespace vellum::content {
namespace {

using cos::CosDict;
using cos::CosObject;
using cos::CosRef;
using Operands = std::span<const CosObject>;

Result<CosObject> lookup(const doc::Document& doc, const CosDict& dict, std::string_view key) {
  const auto* value = dict.get(key);
  return value ? doc.dereference(*value) : CosObject{};
}

template <std::size_t N>
Result<std::optional<std::array<double, N>>> form_array(const doc::Document& doc,
                                                        const CosDict& dict, std::string_view key) {
  auto value = lookup(doc, dict, key);
  if (!value) {
    return value.error();
  }
  std::optional<std::array<double, N>> result;
  if (value.value().is_null()) {
    return result;
  }
  const auto* array = value.value().as_array();
  if (!array || array->elements.size() != N) {
    return Error{ErrorCode::SyntaxError, 0, "Invalid Form /" + std::string(key)};
  }
  auto& numbers = result.emplace();
  for (std::size_t i = 0; i < N; ++i) {
    auto element = doc.dereference(array->elements[i]);
    if (!element) {
      return element.error();
    }
    auto number = element.value().as_number();
    if (!number || !std::isfinite(*number)) {
      return Error{ErrorCode::SyntaxError, 0, "Expected number in Form /" + std::string(key)};
    }
    numbers[i] = *number;
  }
  return result;
}

bool numbers(Operands args, std::size_t n) {
  return args.size() == n && std::ranges::all_of(args, &CosObject::is_number);
}

bool one_name(Operands args) {
  return args.size() == 1 && args[0].is_name();
}

bool is_text_show(std::string_view op) {
  return op == "Tj" || op == "TJ" || op == "'" || op == "\"";
}

ColorValue color_space(std::string_view name) {
  if (name == "DeviceGray") {
    return {};
  }
  if (name == "DeviceRGB") {
    return {ColorSpaceKind::DeviceRGB, "DeviceRGB", {0, 0, 0}, {}};
  }
  if (name == "DeviceCMYK") {
    return {ColorSpaceKind::DeviceCMYK, "DeviceCMYK", {0, 0, 0, 1}, {}};
  }
  return {ColorSpaceKind::Named, std::string(name), {}, {}};
}

Result<void> set_color(ColorValue& color, std::string_view op, Operands args) {
  if (op == "cs" || op == "CS") {
    if (!one_name(args)) {
      return Error{ErrorCode::SyntaxError, 0, "Expected color space name"};
    }
    color = color_space(args[0].as_name()->value);
    return {};
  }
  if (op == "g" || op == "G") {
    color = color_space("DeviceGray");
  } else if (op == "rg" || op == "RG") {
    color = color_space("DeviceRGB");
  } else if (op == "k" || op == "K") {
    color = color_space("DeviceCMYK");
  }
  color.pattern_name.reset();
  if ((op == "scn" || op == "SCN") && !args.empty() && args.back().is_name()) {
    color.pattern_name = args.back().as_name()->value;
    args = args.first(args.size() - 1);
  }
  const bool device = color.space != ColorSpaceKind::Named;
  // The built-in /Pattern takes only a resource name. Named spaces may
  // resolve to [/Pattern base], so retain their preceding operands as well.
  if (color.space_name == "Pattern" && (!color.pattern_name || !args.empty())) {
    return Error{ErrorCode::SyntaxError, 0, "Expected colored pattern name"};
  }
  if ((device && color.pattern_name) || (args.empty() && !color.pattern_name) ||
      !numbers(args, device ? color.components.size() : args.size())) {
    return Error{ErrorCode::SyntaxError, 0, "Invalid color components"};
  }
  color.components.clear();
  for (const auto& component : args) {
    color.components.push_back(*component.as_number());
  }
  return {};
}

std::optional<std::size_t> path_arity(std::string_view op) {
  if (op == "m" || op == "l") {
    return 2;
  }
  if (op == "c") {
    return 6;
  }
  if (op == "v" || op == "y" || op == "re") {
    return 4;
  }
  constexpr std::string_view painting[] = {"h",  "S", "s",  "f", "F", "f*", "B",
                                           "B*", "b", "b*", "n", "W", "W*"};
  if (std::ranges::find(painting, op) != std::end(painting)) {
    return 0;
  }
  return std::nullopt;
}

struct Resource {
  CosRef ref;
  CosObject value;
};

struct Scope {
  std::size_t graphics_base;
  std::size_t marked_base;
};

class Execution {
public:
  Execution(const doc::Document& doc, IContentSink& sink, InterpretOptions options,
            const CosDict& resources, std::size_t index = 0, CosRef ref = {})
      : doc_(doc),
        sink_(sink),
        options_(options),
        remaining_ops_(std::min(options.max_content_ops, doc.limits().max_content_ops)),
        remaining_bytes_(doc.limits().max_decompressed_bytes) {
    state_.page_index = index;
    state_.page_ref = ref;
    state_.resources = &resources;
  }

  Result<void> run(std::span<const std::byte> bytes);
  Result<void> form(std::string_view name, CosRef ref, const cos::CosStream& stream,
                    std::optional<Rect> target = {}, double opacity = 1);

private:
  Result<void> run_ops(std::span<const std::byte> bytes, Scope scope);
  Result<void> execute(const ContentOp& instruction, Scope scope);
  Result<void> apply_graphics(const ContentOp& instruction, Scope scope);
  Result<void> apply_text(const ContentOp& instruction);
  Result<Resource> resource(std::string_view category, std::string_view name) const;
  Result<void> marked(const ContentOp& instruction);
  Result<void> xobject(std::string_view name);
  Result<void> recover(std::string message) const {
    if (doc_.parse_mode() == ParseMode::Strict) {
      return Error{ErrorCode::SyntaxError, offset_, std::move(message)};
    }
    doc_.add_diagnostic({offset_, std::move(message)});
    return {};
  }

  const doc::Document& doc_;
  IContentSink& sink_;
  InterpretOptions options_;
  std::size_t remaining_ops_;
  std::size_t remaining_bytes_;
  std::size_t offset_ = 0;
  InterpreterState state_;
  std::vector<GraphicsState> saved_;
  std::vector<CosRef> active_forms_;
};

Result<Resource> Execution::resource(std::string_view category, std::string_view name) const {
  auto group = lookup(doc_, *state_.resources, category);
  if (!group) {
    return group.error();
  }
  const auto* dict = group.value().as_dict();
  const auto* entry = dict ? dict->get(name) : nullptr;
  if (!entry) {
    return Error{ErrorCode::NotFound, offset_,
                 "Missing /" + std::string(category) + " resource /" + std::string(name)};
  }
  auto value = doc_.dereference(*entry);
  if (!value) {
    return value.error();
  }
  return Resource{entry->as_ref().value_or(CosRef{}), std::move(value.value())};
}

Result<void> Execution::run(std::span<const std::byte> bytes) {
  if (bytes.size() > remaining_bytes_) {
    return Error{ErrorCode::DecompressionLimitExceeded, offset_, "Content byte limit exceeded"};
  }
  remaining_bytes_ -= bytes.size();
  const Scope scope{saved_.size(), state_.marked_content.size()};
  auto status = run_ops(bytes, scope);
  if (saved_.size() != scope.graphics_base || state_.marked_content.size() != scope.marked_base ||
      state_.text.in_text) {
    if (status) {
      status = recover("Unclosed graphics, marked content or text scope");
    }
    // Balance sink events even if the stream ended without EMC. No synthetic
    // operators are sent to on_operator.
    while (state_.marked_content.size() > scope.marked_base) {
      sink_.on_end_marked_content(state_.marked_content.back(), state_);
      state_.marked_content.pop_back();
    }
    if (saved_.size() > scope.graphics_base) {
      state_.graphics = std::move(saved_[scope.graphics_base]);
      saved_.resize(scope.graphics_base);
    }
    state_.text.in_text = false;
  }
  return status;
}

Result<void> Execution::run_ops(std::span<const std::byte> bytes, Scope scope) {
  std::vector<Diagnostic> diagnostics;
  cos::Parser parser(ByteReader(bytes), {doc_.parse_mode(), doc_.limits()}, &diagnostics);
  for (;;) {
    auto next = detail::next_op(parser, doc_.codecs(), remaining_ops_, offset_);
    for (auto& warning : diagnostics) {
      doc_.add_diagnostic(std::move(warning));
    }
    diagnostics.clear();
    if (!next) {
      return next.error();
    }
    if (!next.value()) {
      return {};
    }
    auto status = execute(*next.value(), scope);
    if (!status) {
      auto error = std::move(status).error();
      if (error.code == ErrorCode::SyntaxError && error.offset == 0) {
        error.offset = offset_;
      }
      return error;
    }
  }
}

Result<void> Execution::marked(const ContentOp& instruction) {
  const auto& args = instruction.operands;
  const bool properties = instruction.op == "BDC" || instruction.op == "DP";
  const bool point = instruction.op == "DP" || instruction.op == "MP";
  if (args.size() != (properties ? 2U : 1U) || !args[0].is_name()) {
    return Error{ErrorCode::SyntaxError, offset_, "Invalid marked content operands"};
  }
  if (!point && state_.marked_content.size() >= doc_.limits().max_nesting_depth) {
    return Error{ErrorCode::NestingDepthExceeded, offset_, "Marked content nesting limit exceeded"};
  }
  MarkedContentFrame frame;
  frame.tag = args[0].as_name()->value;
  frame.visible = state_.visible();
  if (properties) {
    CosObject value = args[1];
    CosRef ref{};
    if (const auto* name = value.as_name()) {
      auto property = resource("Properties", name->value);
      if (!property) {
        return property.error();
      }
      ref = property.value().ref;
      value = std::move(property.value().value);
    }
    const auto* dict = value.as_dict();
    if (!dict) {
      return Error{ErrorCode::SyntaxError, offset_, "Expected marked content properties"};
    }
    if (frame.tag == "OC" && frame.visible && !point) {
      // An OCG's identity is its reference, not its (possibly duplicate) name.
      auto visible = sink_.optional_content_visible(ref.obj_num ? CosObject(ref) : value);
      if (!visible) {
        return visible.error();
      }
      frame.visible = visible.value();
    }
    frame.properties = *dict;
    auto actual = lookup(doc_, *dict, "ActualText");
    if (!actual) {
      return actual.error();
    }
    if (const auto* text = actual.value().as_string()) {
      auto decoded = doc::decode_text_string(text->bytes, doc_.limits().max_string_bytes);
      if (!decoded) {
        return decoded.error();
      }
      frame.actual_text = std::move(decoded.value());
    } else if (!actual.value().is_null()) {
      return Error{ErrorCode::SyntaxError, offset_, "Expected /ActualText string"};
    }
  }
  if (point) {
    sink_.on_operator(instruction, state_);
    sink_.on_marked_content_point(frame, state_);
  } else {
    state_.marked_content.push_back(std::move(frame));
    sink_.on_operator(instruction, state_);
    sink_.on_begin_marked_content(state_.marked_content.back(), state_);
  }
  return {};
}

Result<void> Execution::xobject(std::string_view name) {
  auto object = resource("XObject", name);
  if (!object) {
    return object.error();
  }
  const auto& [ref, value] = object.value();
  const auto* stream = value.as_stream();
  if (!stream) {
    return Error{ErrorCode::SyntaxError, offset_, "Expected XObject stream"};
  }
  auto subtype = lookup(doc_, stream->dict, "Subtype");
  if (!subtype) {
    return subtype.error();
  }
  const auto* type = subtype.value().as_name();
  if (type && type->value == "Image") {
    if (const auto* oc = stream->dict.get("OC")) {
      auto visible = sink_.optional_content_visible(*oc);
      if (!visible) {
        return visible.error();
      }
      if (!visible.value()) {
        return {};
      }
    }
    sink_.on_xobject_image(name, ref, *stream, state_);
    return {};
  }
  if (!type || type->value != "Form") {
    return recover("Unsupported XObject subtype");
  }
  return form(name, ref, *stream);
}

Result<void> Execution::form(std::string_view name, CosRef ref, const cos::CosStream& stream,
                             std::optional<Rect> target, double opacity) {
  if (const auto* oc = stream.dict.get("OC")) {
    auto visible = sink_.optional_content_visible(*oc);
    if (!visible) {
      return visible.error();
    }
    if (!visible.value()) {
      return {};
    }
  }
  if (ref.obj_num && std::ranges::find(active_forms_, ref) != active_forms_.end()) {
    return Error{ErrorCode::CycleDetected, offset_, "Recursive Form XObject"};
  }
  if (active_forms_.size() >= std::min(options_.max_form_depth, doc_.limits().max_nesting_depth)) {
    return Error{ErrorCode::NestingDepthExceeded, offset_, "Form XObject depth limit exceeded"};
  }
  auto matrix = form_array<6>(doc_, stream.dict, "Matrix");
  if (!matrix) {
    return matrix.error();
  }
  auto bbox = form_array<4>(doc_, stream.dict, "BBox");
  if (!bbox) {
    return bbox.error();
  }
  auto ctm = state_.graphics.ctm;
  if (matrix.value()) {
    const auto& [a, b, c, d, e, f] = *matrix.value();
    ctm = Matrix3x2::multiply({a, b, c, d, e, f}, ctm);
  }
  std::optional<Rect> clip;
  if (bbox.value()) {
    const auto& [x0, y0, x1, y1] = *bbox.value();
    clip = Rect{std::min(x0, x1), std::min(y0, y1), std::max(x0, x1), std::max(y0, y1)};
  }
  if (target) {
    // Fit the bounds of all four transformed corners. The ordinary Form
    // clip then confines even a skewed appearance to the annotation rectangle.
    const auto box = ctm.transform_rect(clip.value_or(Rect{}));
    if (!clip || clip->empty() || box.empty() || target->empty() || !ctm.invert() ||
        !std::isfinite(box.width()) || !std::isfinite(box.height()) ||
        !std::isfinite(target->width()) || !std::isfinite(target->height()) ||
        !std::isfinite(opacity)) {
      return Error{ErrorCode::SyntaxError, offset_, "Invalid annotation appearance geometry"};
    }
    const auto sx = target->width() / box.width();
    const auto sy = target->height() / box.height();
    ctm = Matrix3x2::multiply(ctm,
                              {sx, 0, 0, sy, target->x0 - sx * box.x0, target->y0 - sy * box.y0});
  }
  auto resources = lookup(doc_, stream.dict, "Resources");
  if (!resources) {
    return resources.error();
  }
  if (!resources.value().is_null() && !resources.value().is_dict()) {
    return Error{ErrorCode::SyntaxError, offset_, "Invalid Form /Resources"};
  }
  auto group = lookup(doc_, stream.dict, "Group");
  if (!group) {
    return group.error();
  }
  std::optional<TransparencyGroup> transparency;
  if (const auto* dict = group.value().as_dict()) {
    auto kind = lookup(doc_, *dict, "S");
    if (!kind) {
      return kind.error();
    }
    if (const auto* s = kind.value().as_name(); s && s->value == "Transparency") {
      auto isolated = lookup(doc_, *dict, "I");
      auto knockout = lookup(doc_, *dict, "K");
      if (!isolated || !knockout) {
        return !isolated ? isolated.error() : knockout.error();
      }
      transparency = TransparencyGroup{isolated.value().as_bool().value_or(false),
                                       knockout.value().as_bool().value_or(false)};
    }
  }
  auto data = sink_.decode_form(doc_, ref, stream);
  if (!data) {
    return data.error();
  }
  if (!data.value()) {
    return Error{ErrorCode::InvalidStreamLength, offset_, "Missing decoded Form data"};
  }

  // A Form inherits graphics and marked content, but its Q and EMC cannot
  // consume a caller frame. The text object and resource scope are local.
  auto graphics = state_.graphics;
  const auto text = std::exchange(state_.text, {});
  const auto parent_bbox = std::exchange(state_.form_bbox, clip);
  const auto parent_group = std::exchange(state_.form_group, transparency);
  const auto* parent_resources = state_.resources;
  if (const auto* local = resources.value().as_dict()) {
    state_.resources = local;
  }
  state_.graphics.ctm = ctm;
  if (target) {
    // Explicit alpha in the appearance replaces the annotation default.
    state_.graphics.fill_alpha = state_.graphics.stroke_alpha = std::clamp(opacity, 0., 1.);
  }
  active_forms_.push_back(ref);
  sink_.on_begin_form_xobject(name, ref, stream, state_);
  // ISO 32000-2 §11.6.6. Apply the caller's transparency once, when
  // compositing the whole group, even for overlapping child objects.
  if (transparency) {
    state_.graphics.fill_alpha = state_.graphics.stroke_alpha = 1;
    state_.graphics.blend_mode = "Normal";
    state_.graphics.soft_mask = {};
    state_.graphics.soft_mask_ctm = {};
  }
  auto status = run(*data.value());
  sink_.on_end_form_xobject(name, ref, stream, state_);
  active_forms_.pop_back();
  state_.graphics = std::move(graphics);
  state_.resources = parent_resources;
  state_.form_bbox = parent_bbox;
  state_.form_group = parent_group;
  state_.text = text;
  return status;
}

Result<void> Execution::apply_graphics(const ContentOp& instruction, Scope scope) {
  const std::string_view op = instruction.op;
  const Operands args = instruction.operands;
  auto& g = state_.graphics;
  const auto invalid = [&] {
    return Error{ErrorCode::SyntaxError, offset_, "Invalid operands for " + instruction.op};
  };
  const auto number = [&](std::size_t i) { return *args[i].as_number(); };

  if (op == "q" || op == "Q") {
    if (!args.empty()) {
      return invalid();
    }
    if (op == "q") {
      if (saved_.size() >= doc_.limits().max_nesting_depth) {
        return Error{ErrorCode::NestingDepthExceeded, offset_, "Graphics stack limit exceeded"};
      }
      saved_.push_back(g);
    } else if (saved_.size() == scope.graphics_base) {
      auto status = recover("Ignoring Q without a matching q");
      if (!status) {
        return status;
      }
    } else {
      g = std::move(saved_.back());
      saved_.pop_back();
    }
  } else if (op == "cm") {
    if (!numbers(args, 6)) {
      return invalid();
    }
    g.ctm = Matrix3x2::multiply({number(0), number(1), number(2), number(3), number(4), number(5)},
                                g.ctm);
  } else if (op == "J" || op == "j") {
    if (args.size() != 1) {
      return invalid();
    }
    const auto style = args[0].as_int();
    if (!style || *style < 0 || *style > 2) {
      return invalid();
    }
    auto& field = op == "J" ? g.line_cap : g.line_join;
    field = static_cast<int>(*style);
  } else if (op == "w" || op == "M" || op == "i") {
    if (!numbers(args, 1)) {
      return invalid();
    }
    const auto n = number(0);
    if (op == "w" && n >= 0) {
      g.line_width = n;
    } else if (op == "M" && n >= 1) {
      g.miter_limit = n;
    } else if (op == "i" && n >= 0 && n <= 100) {
      g.flatness = n;
    } else {
      return invalid();
    }
  } else if (op == "d") {
    if (args.size() != 2 || !args[0].is_array() || !args[1].is_number()) {
      return invalid();
    }
    auto status = set_line_dash(g, *args[0].as_array(), number(1), &doc_);
    if (!status) {
      return status;
    }
  } else if (op == "ri") {
    if (!one_name(args)) {
      return invalid();
    }
    g.rendering_intent = args[0].as_name()->value;
  } else if (op == "gs") {
    if (!one_name(args)) {
      return invalid();
    }
    auto ext = resource("ExtGState", args[0].as_name()->value);
    if (!ext) {
      return ext.error();
    }
    const auto* dict = ext.value().value.as_dict();
    if (!dict) {
      return Error{ErrorCode::SyntaxError, offset_, "Expected /ExtGState dictionary"};
    }
    auto status = apply_ext_gstate(g, *dict, &doc_);
    if (!status) {
      return status;
    }
  } else if (op == "CS" || op == "cs" || op == "SC" || op == "sc" || op == "SCN" || op == "scn" ||
             op == "G" || op == "g" || op == "RG" || op == "rg" || op == "K" || op == "k") {
    auto& color = op.front() >= 'a' ? g.fill_color : g.stroke_color;
    auto status = set_color(color, op, args);
    if (!status) {
      return status;
    }
  }
  return {};
}

Result<void> Execution::apply_text(const ContentOp& instruction) {
  const std::string_view op = instruction.op;
  const Operands args = instruction.operands;
  auto& text = state_.text;
  auto& ts = state_.graphics.text_state;
  const auto invalid = [&] {
    return Error{ErrorCode::SyntaxError, offset_, "Invalid operands for " + instruction.op};
  };
  const auto number = [&](std::size_t i) { return *args[i].as_number(); };
  const auto move_line = [&](double tx, double ty) {
    text.text_line_matrix =
        Matrix3x2::multiply(Matrix3x2::translate(tx, ty), text.text_line_matrix);
    text.text_matrix = text.text_line_matrix;
  };

  // Text state parameters (e.g. Tf) are also legal outside a text object.
  if (!text.in_text && (op == "Tm" || op == "Td" || op == "TD" || op == "T*" || is_text_show(op))) {
    auto status = recover("Text positioning or showing outside BT/ET");
    if (!status) {
      return status;
    }
  }
  if (op == "Tm") {
    if (!numbers(args, 6)) {
      return invalid();
    }
    text.text_line_matrix = text.text_matrix =
        Matrix3x2{number(0), number(1), number(2), number(3), number(4), number(5)};
  } else if (op == "Tr") {
    if (args.size() != 1) {
      return invalid();
    }
    const auto mode = args[0].as_int();
    if (!mode || *mode < 0 || *mode > 7) {
      return invalid();
    }
    ts.render_mode = static_cast<int>(*mode);
  } else if (op == "BT" || op == "ET") {
    if (!args.empty()) {
      return invalid();
    }
    if (text.in_text == (op == "BT")) {
      auto status = recover("Unmatched text object delimiter " + instruction.op);
      if (!status) {
        return status;
      }
    }
    if (op == "BT") {
      text = TextObject{true};
    } else {
      text.in_text = false;
    }
  } else if (op == "Tc" || op == "Tw" || op == "Tz" || op == "TL" || op == "Ts") {
    if (!numbers(args, 1)) {
      return invalid();
    }
    switch (op[1]) {
      case 'c':
        ts.char_space = number(0);
        break;
      case 'w':
        ts.word_space = number(0);
        break;
      case 'z':
        ts.horizontal_scale = number(0);
        break;
      case 'L':
        ts.leading = number(0);
        break;
      case 's':
        ts.rise = number(0);
        break;
    }
  } else if (op == "Tf") {
    if (args.size() != 2 || !args[0].is_name() || !args[1].is_number()) {
      return invalid();
    }
    ts.font_name = args[0].as_name()->value;
    ts.font_size = number(1);
    // Bind the resource at selection time. A nested Form can shadow the same
    // name while still inheriting this graphics state. Parsing remains lazy.
    auto group = lookup(doc_, *state_.resources, "Font");
    if (!group) {
      return group.error();
    }
    const auto* fonts = group.value().as_dict();
    const auto* entry = fonts ? fonts->get(ts.font_name) : nullptr;
    ts.font = entry && (entry->is_ref() || entry->is_dict()) ? *entry : CosObject{};
  } else if (op == "Td" || op == "TD") {
    if (!numbers(args, 2)) {
      return invalid();
    }
    if (op == "TD") {
      ts.leading = -number(1);
    }
    move_line(number(0), number(1));
  } else if (op == "T*") {
    if (!args.empty()) {
      return invalid();
    }
    move_line(0, -ts.leading);
  } else if (is_text_show(op)) {
    if (op == "TJ") {
      if (args.size() != 1 || !args[0].is_array() ||
          !std::ranges::all_of(args[0].as_array()->elements, [](const CosObject& item) {
            return item.is_string() || item.is_number();
          })) {
        return invalid();
      }
    } else if (op == "\"") {
      if (args.size() != 3 || !numbers(args.first(2), 2) || !args[2].is_string()) {
        return invalid();
      }
      ts.word_space = number(0);
      ts.char_space = number(1);
    } else if (args.size() != 1 || !args[0].is_string()) {
      return invalid();
    }
    if (op == "'" || op == "\"") {
      move_line(0, -ts.leading);
    }
  }
  return {};
}

Result<void> Execution::execute(const ContentOp& instruction, Scope scope) {
  const std::string_view op = instruction.op;
  const Operands args = instruction.operands;
  const auto invalid = [&] {
    return Error{ErrorCode::SyntaxError, offset_, "Invalid operands for " + instruction.op};
  };

  if (op == "BT" || op == "ET" || op.starts_with('T') || op == "'" || op == "\"") {
    auto status = apply_text(instruction);
    if (!status) {
      return status;
    }
    sink_.on_operator(instruction, state_);
    if (is_text_show(op)) {
      auto advance = sink_.show_text(instruction, state_);
      if (!advance) {
        return advance.error();
      }
      const auto [tx, ty] = advance.value();
      auto& tm = state_.text.text_matrix;
      tm = Matrix3x2::multiply(Matrix3x2::translate(tx, ty), tm);
    }
    return {};
  } else if (op == "BMC" || op == "BDC" || op == "MP" || op == "DP") {
    return marked(instruction);
  } else if (op == "EMC") {
    if (!args.empty()) {
      return invalid();
    }
    if (state_.marked_content.size() == scope.marked_base) {
      auto status = recover("Ignoring unmatched EMC");
      if (!status) {
        return status;
      }
    } else {
      sink_.on_operator(instruction, state_);
      sink_.on_end_marked_content(state_.marked_content.back(), state_);
      state_.marked_content.pop_back();
      return {};
    }
  } else if (op == "Do" || op == "sh") {
    if (!one_name(args)) {
      return invalid();
    }
    const auto& name = args[0].as_name()->value;
    sink_.on_operator(instruction, state_);
    if (!state_.visible()) {
      return {};
    }
    if (op == "Do") {
      return xobject(name);
    }
    auto shading = resource("Shading", name);
    if (!shading) {
      return shading.error();
    }
    if (!shading.value().value.is_dict() && !shading.value().value.is_stream()) {
      return Error{ErrorCode::SyntaxError, offset_, "Expected shading dictionary or stream"};
    }
    sink_.on_shading(name, shading.value().value, state_);
    return {};
  } else if (instruction.inline_image) {
    sink_.on_operator(instruction, state_);
    if (state_.visible()) {
      sink_.on_inline_image(*instruction.inline_image, state_);
    }
    return {};
  } else if (const auto arity = path_arity(op)) {
    if (!numbers(args, *arity)) {
      return invalid();
    }
    sink_.on_operator(instruction, state_);
    sink_.on_path_op(instruction, state_);
    return {};
  } else {
    auto status = apply_graphics(instruction, scope);
    if (!status) {
      return status;
    }
  }
  sink_.on_operator(instruction, state_);
  return {};
}

}  // namespace

Result<IContentSink::FormBytes> IContentSink::decode_form(const doc::Document& doc, cos::CosRef,
                                                          const cos::CosStream& stream) {
  auto bytes = doc.decode_stream(stream);
  if (!bytes) {
    return bytes.error();
  }
  return std::make_shared<const std::vector<std::byte>>(std::move(bytes).value());
}

Result<void> ContentInterpreter::interpret_page(const doc::Document& doc, std::size_t page_index,
                                                IContentSink& sink, InterpretOptions opts) {
  auto page = doc::resolve_page(doc, page_index);
  if (!page) {
    return page.error();
  }
  return interpret_resolved_page(doc, page.value(), sink, opts);
}

Result<void> ContentInterpreter::interpret_resolved_page(const doc::Document& doc,
                                                         const doc::ResolvedPage& page,
                                                         IContentSink& sink,
                                                         InterpretOptions opts) {
  const auto& [info, dict] = page;
  auto resources = lookup(doc, dict, "Resources");
  if (!resources) {
    return resources.error();
  }
  auto data = doc::page_content_bytes(doc, dict);
  if (!data) {
    return data.error();
  }
  const CosDict empty;
  const auto* active = resources.value().as_dict();
  return Execution(doc, sink, opts, active ? *active : empty, info.index, info.ref)
      .run(data.value());
}

Result<void> ContentInterpreter::interpret_stream(const doc::Document& doc,
                                                  std::span<const std::byte> bytes,
                                                  const CosDict& resources, IContentSink& sink,
                                                  InterpretOptions opts) {
  return Execution(doc, sink, opts, resources).run(bytes);
}

Result<void> ContentInterpreter::interpret_form(const doc::Document& doc, const CosObject& form,
                                                const CosDict& resources, IContentSink& sink,
                                                InterpretOptions opts) {
  auto object = doc.dereference(form);
  if (!object) {
    return object.error();
  }
  const auto* stream = object.value().as_stream();
  if (!stream) {
    return Error{ErrorCode::SyntaxError, 0, "Expected a Form stream"};
  }
  return Execution(doc, sink, opts, resources).form({}, form.as_ref().value_or(CosRef{}), *stream);
}

Result<void> ContentInterpreter::interpret_appearance(const doc::Document& doc,
                                                      const CosObject& appearance,
                                                      const CosDict& page_resources, Rect rect,
                                                      double opacity, IContentSink& sink,
                                                      InterpretOptions opts) {
  auto object = doc.dereference(appearance);
  if (!object) {
    return object.error();
  }
  const auto* stream = object.value().as_stream();
  if (!stream) {
    return Error{ErrorCode::SyntaxError, 0, "Expected an appearance stream"};
  }
  auto type = lookup(doc, stream->dict, "Subtype");
  if (!type) {
    return type.error();
  }
  if (!type.value().is_null() &&
      (!type.value().is_name() || type.value().as_name()->value != "Form")) {
    return Error{ErrorCode::SyntaxError, 0, "Expected a Form appearance"};
  }
  return Execution(doc, sink, opts, page_resources)
      .form({}, appearance.as_ref().value_or(CosRef{}), *stream, rect, opacity);
}

}  // namespace vellum::content
