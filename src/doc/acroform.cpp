#include "vellum/doc/acroform.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <set>
#include <span>
#include <utility>

#include "acroform_internal.hpp"
#include "doc_util.hpp"
#include "field_appearance.hpp"
#include "vellum/core/json.hpp"
#include "vellum/cos/serializer.hpp"

namespace vellum::doc {
namespace {

using cos::CosArray;
using cos::CosDict;
using cos::CosObject;
using cos::CosRef;
using detail::lookup;
using detail::optional_dict;

Error invalid(std::string message) {
  return {ErrorCode::SyntaxError, 0, std::move(message)};
}

Error excessive(std::string message) {
  return {ErrorCode::ContainerLimitExceeded, 0, std::move(message)};
}

Result<CosDict> dictionary(const Document& doc, const CosObject& item) {
  auto object = doc.dereference(item);
  if (!object) {
    return object.error();
  }
  if (const auto* dict = object.value().as_dict()) {
    return *dict;
  }
  return invalid("Expected field or widget dictionary");
}

FieldType field_type(std::optional<std::string_view> type, std::uint32_t flags) {
  if (type == "Tx") {
    return FieldType::Text;
  }
  if (type == "Btn") {
    if (flags & (1U << 16)) {
      return FieldType::Pushbutton;
    }
    return flags & (1U << 15) ? FieldType::Radio : FieldType::Checkbox;
  }
  if (type == "Ch") {
    return FieldType::Choice;
  }
  if (type == "Sig") {
    return FieldType::Signature;
  }
  return FieldType::Unknown;
}

bool button(FieldType type) {
  return type == FieldType::Checkbox || type == FieldType::Radio;
}

struct Field {
  FormFieldInfo info;
  CosDict attrs;
  std::vector<std::string> states;  // Per widget, in the order of /Kids.

  std::string_view display(std::string_view value) const {
    if (info.type != FieldType::Choice) {
      return value;
    }
    for (std::size_t i = 0; i < info.options.size(); ++i) {
      if (value == info.options[i]) {
        return info.option_labels[i];
      }
    }
    return value;
  }
};

Result<std::string> field_string(const Document& doc, const CosObject& value) {
  if (const auto* str = value.as_string()) {
    return decode_text_string(str->bytes, doc.limits().max_string_bytes);
  }
  if (const auto* name = value.as_name()) {
    return name->value;
  }
  return invalid("Expected a string or name as field value");
}

// Bound expansion of shared strings and arrays across the whole tree. A
// single large /Opt array can be inherited by many thousands of children.
struct FieldBudget {
  std::size_t bytes;
  std::size_t options;

  bool consume(std::size_t size) {
    if (size > bytes) {
      return false;
    }
    bytes -= size;
    return true;
  }
};

Result<void> read_options(const Document& doc, const CosObject& options, Field& field,
                          FieldBudget& budget) {
  if (options.is_null()) {
    return {};
  }
  const auto* array = options.as_array();
  if (!array) {
    return invalid("Expected an array of field options");
  }
  if (array->elements.size() > budget.options) {
    return excessive("Too many field options");
  }
  budget.options -= array->elements.size();
  for (const auto& item : array->elements) {
    auto value = doc.dereference(item);
    if (!value) {
      return value.error();
    }
    if (const auto* pair = value.value().as_array()) {
      if (pair->elements.size() != 2) {
        return invalid("Expected an export value and display label in /Opt");
      }
      for (std::size_t i = 0; i < 2; ++i) {
        auto part = doc.dereference(pair->elements[i]);
        if (!part) {
          return part.error();
        }
        auto text = field_string(doc, part.value());
        if (!text) {
          return text.error();
        }
        if (!budget.consume(text.value().size())) {
          return excessive("Field options exceed byte limit");
        }
        (i == 0 ? field.info.options : field.info.option_labels).push_back(std::move(text.value()));
      }
    } else {
      auto text = field_string(doc, value.value());
      if (!text) {
        return text.error();
      }
      if (!budget.consume(text.value().size()) || !budget.consume(text.value().size())) {
        return excessive("Field options exceed byte limit");
      }
      field.info.options.push_back(text.value());
      field.info.option_labels.push_back(std::move(text.value()));
    }
  }
  return {};
}

// A checkbox's export name is arbitrary. Radio children can have a different
// name each. A widget with no appearance may still carry a current /AS.
Result<std::string> on_name(const Document& doc, const CosDict& widget) {
  auto ap = optional_dict(doc, widget, "AP");
  if (!ap) {
    return ap.error();
  }
  auto normal = lookup(doc, ap.value(), "N");
  if (!normal) {
    return normal.error();
  }
  if (const auto* states = normal.value().as_dict()) {
    for (const auto& entry : states->entries) {
      if (entry.key != "Off" && !entry.key.empty()) {
        return entry.key;
      }
    }
  }
  if (auto as = widget.get_name("AS"); as && *as != "Off") {
    return std::string(*as);
  }
  return std::string{};
}

Result<void> describe(const Document& doc, Field& field, FieldBudget& budget) {
  auto& info = field.info;
  if (!budget.consume(info.qualified_name.size())) {
    return excessive("Field names exceed byte limit");
  }
  if (const auto* da = field.attrs.get("DA");
      da && da->is_string() && !budget.consume(da->as_string()->bytes.size())) {
    return excessive("Field appearance settings exceed byte limit");
  }
  const auto flags = field.attrs.get_int("Ff").value_or(0);
  if (!std::in_range<std::uint32_t>(flags)) {
    return invalid("Invalid field flags");
  }
  info.flags = static_cast<std::uint32_t>(flags);
  info.type = field_type(field.attrs.get_name("FT"), info.flags);
  if (info.type == FieldType::Signature) {
    return {};  // /V is a signature dictionary.
  }
  for (const auto key : {"V", "DV"}) {
    auto obj = lookup(doc, field.attrs, key);
    if (!obj) {
      return obj.error();
    }
    // The public single-value API reports the first selected list item.
    if (const auto* values = obj.value().as_array()) {
      if (values->elements.empty()) {
        continue;
      }
      obj = doc.dereference(values->elements.front());
      if (!obj) {
        return obj.error();
      }
    }
    if (obj.value().is_string() || obj.value().is_name()) {
      auto text = field_string(doc, obj.value());
      if (!text) {
        return text.error();
      }
      if (!budget.consume(text.value().size())) {
        return excessive("Field values exceed byte limit");
      }
      (key[0] == 'V' ? info.value : info.default_value) = std::move(text.value());
    }
  }
  if (const auto* options = field.attrs.get("Opt")) {
    if (auto status = read_options(doc, *options, field, budget); !status) {
      return status.error();
    }
  }
  if (button(info.type)) {
    for (std::size_t i = 0; i < info.widget_refs.size(); ++i) {
      auto widget = dictionary(doc, CosObject(info.widget_refs[i]));
      if (!widget) {
        return widget.error();
      }
      auto name = on_name(doc, widget.value());
      if (!name) {
        return name.error();
      }
      if (name.value().empty()) {
        if (i < info.options.size() && info.options[i] != "Off" && !info.options[i].empty()) {
          name = info.options[i];
        } else if (info.type == FieldType::Radio) {
          name = std::to_string(i);
        } else {
          name = info.value && *info.value != "Off" ? *info.value : "Yes";
        }
      }
      if (!budget.consume(name.value().size())) {
        return excessive("Button states exceed byte limit");
      }
      field.states.push_back(std::move(name.value()));
    }
    if (!field.states.empty()) {
      info.on_state = field.states.front();
    }
  }
  return {};
}

class FieldTree {
public:
  explicit FieldTree(const Document& doc)
      : doc_(doc),
        budget_{doc.limits().max_decompressed_bytes, doc.limits().max_container_elements} {}

  Result<std::vector<Field>> read(const CosDict& form) {
    auto fields = lookup(doc_, form, "Fields");
    if (!fields) {
      return fields.error();
    }
    if (fields.value().is_null()) {
      return std::vector<Field>{};
    }
    const auto* roots = fields.value().as_array();
    if (!roots) {
      return invalid("Expected /AcroForm /Fields array");
    }
    if (roots->elements.size() > doc_.limits().max_container_elements) {
      return excessive("Too many AcroForm root fields");
    }
    CosDict defaults;
    if (auto status = inherit(form, defaults); !status) {
      return status.error();
    }
    for (const auto& item : roots->elements) {
      auto dict = dictionary(doc_, item);
      if (!dict) {
        return dict.error();
      }
      auto status = visit(item, dict.value(), {}, defaults, 0);
      if (!status) {
        return status.error();
      }
    }
    return std::move(fields_);
  }

private:
  Result<void> inherit(const CosDict& node, CosDict& attrs) {
    for (const auto key : {"FT", "Ff", "V", "DV", "DA", "Q", "Opt", "DR"}) {
      if (const auto* item = node.get(key)) {
        auto value = doc_.dereference(*item);
        if (!value) {
          return value.error();
        }
        if (!value.value().is_null()) {
          attrs.set(key, std::move(value.value()));
        }
      }
    }
    return {};
  }

  Result<void> visit(const CosObject& item, const CosDict& node, std::string name, CosDict attrs,
                     std::size_t depth) {
    if (depth > doc_.limits().max_nesting_depth) {
      return Error{ErrorCode::NestingDepthExceeded, 0, "AcroForm tree depth exceeded"};
    }
    if (++nodes_ > doc_.limits().max_object_count) {
      return excessive("AcroForm object count exceeded");
    }
    if (auto ref = item.as_ref(); ref && !seen_.insert(*ref).second) {
      return Error{ErrorCode::CycleDetected, 0, "Repeated field reference in AcroForm tree"};
    }
    auto part = detail::text_field(doc_, node, "T");
    if (!part) {
      return part.error();
    }
    if (part.value() && !part.value()->empty()) {
      if (!name.empty()) {
        name += '.';
      }
      if (name.size() > doc_.limits().max_string_bytes - part.value()->size()) {
        return Error{ErrorCode::StringLimitExceeded, 0, "Qualified field name is too long"};
      }
      name += *part.value();
    }
    if (auto status = inherit(node, attrs); !status) {
      return status.error();
    }

    Field field;
    auto& info = field.info;
    info.field_ref = item.as_ref().value_or(CosRef{});
    if (node.get_name("Subtype") == "Widget" && info.field_ref.obj_num) {
      info.widget_refs.push_back(info.field_ref);
    }
    auto kids = lookup(doc_, node, "Kids");
    if (!kids) {
      return kids.error();
    }
    bool has_children = false;
    if (const auto* array = kids.value().as_array()) {
      if (array->elements.size() > doc_.limits().max_container_elements) {
        return excessive("Too many AcroForm children");
      }
      for (const auto& child : array->elements) {
        auto dict = dictionary(doc_, child);
        if (!dict) {
          return dict.error();
        }
        const auto& kid = dict.value();
        // A named /Widget is a merged child field, not a widget of this parent.
        if (kid.get_name("Subtype") == "Widget" && !kid.contains("T") && !kid.contains("Kids")) {
          if (auto ref = child.as_ref()) {
            if (!seen_.insert(*ref).second) {
              return Error{ErrorCode::CycleDetected, 0, "Repeated widget in AcroForm tree"};
            }
            if (++nodes_ > doc_.limits().max_object_count) {
              return excessive("AcroForm object count exceeded");
            }
            info.widget_refs.push_back(*ref);
          }
        } else {
          has_children = true;
          auto status = visit(child, kid, name, attrs, depth + 1);
          if (!status) {
            return status.error();
          }
        }
      }
    } else if (!kids.value().is_null()) {
      return invalid("Expected field /Kids array");
    }
    if (!has_children) {
      if (fields_.size() >= doc_.limits().max_container_elements) {
        return excessive("Too many terminal AcroForm fields");
      }
      info.qualified_name = std::move(name);
      field.attrs = std::move(attrs);
      if (auto status = describe(doc_, field, budget_); !status) {
        return status.error();
      }
      fields_.push_back(std::move(field));
    }
    return {};
  }

  const Document& doc_;
  FieldBudget budget_;
  std::set<CosRef> seen_;
  std::size_t nodes_ = 0;
  std::vector<Field> fields_;
};

Result<CosDict> acroform(const Document& doc) {
  auto root = detail::catalog(doc);
  if (!root) {
    return root.error();
  }
  return optional_dict(doc, root.value(), "AcroForm");
}

Result<void> save_acroform(Document& doc, CosDict form) {
  auto root = detail::catalog(doc);
  if (!root) {
    return root.error();
  }
  auto object = CosObject::make_dict(std::move(form));
  if (const auto* ref = root.value().get("AcroForm"); ref && ref->is_ref()) {
    return doc.replace_object(*ref->as_ref(), std::move(object));
  }
  root.value().set("AcroForm", std::move(object));
  return detail::replace_catalog(doc, std::move(root.value()));
}

std::string_view state_for(const Field& field, std::size_t widget, std::string_view value) {
  if (!button(field.info.type) || value == "Off" || field.states[widget] != value) {
    return "Off";
  }
  // Only one radio widget may be active unless RadiosInUnison is set.
  if (field.info.type == FieldType::Radio && !(field.info.flags & (1U << 25)) &&
      std::ranges::find(field.states, value) !=
          field.states.begin() + static_cast<std::ptrdiff_t>(widget)) {
    return "Off";
  }
  return value;
}

Result<std::string> button_value(const Field& field, std::string value) {
  if (value == "Off" || std::ranges::find(field.states, value) != field.states.end()) {
    return value;
  }
  for (std::size_t i = 0; i < field.info.options.size() && i < field.states.size(); ++i) {
    if (field.info.options[i] == value) {
      return field.states[i];
    }
  }
  if (value.empty() || value == "false" || value == "0") {
    return std::string("Off");
  }
  if (value == "true" || value == "1" || value == "Yes") {
    return field.info.on_state.value_or("Yes");
  }
  return invalid("Unknown button state for " + field.info.qualified_name);
}

Result<void> update_field(Document& doc, const Field& field, std::string value, bool generate,
                          bool& need_appearances) {
  const auto& info = field.info;
  if (!info.field_ref.obj_num) {
    return invalid("Filling requires an indirect form field");
  }
  if ((info.flags & 1U) ||
      (!button(info.type) && info.type != FieldType::Text && info.type != FieldType::Choice)) {
    return invalid("Field cannot be filled: " + info.qualified_name);
  }
  if (value.size() > doc.limits().max_string_bytes) {
    return Error{ErrorCode::StringLimitExceeded, 0, "Field value is too long"};
  }
  auto field_dict = dictionary(doc, CosObject(info.field_ref));
  if (!field_dict) {
    return field_dict.error();
  }
  auto& dict = field_dict.value();
  if (button(info.type)) {
    auto selected = button_value(field, std::move(value));
    if (!selected) {
      return selected.error();
    }
    value = std::move(selected.value());
    dict.set("V", CosObject::make_name(value));
  } else {
    if (info.type == FieldType::Choice) {
      if (!info.options.empty() && std::ranges::find(info.options, value) == info.options.end()) {
        const auto label = std::ranges::find(info.option_labels, value);
        if (label != info.option_labels.end()) {
          value = info.options[static_cast<std::size_t>(label - info.option_labels.begin())];
        } else if (!(info.flags & (1U << 18)) && !value.empty()) {
          return invalid("Unknown option for " + info.qualified_name);
        }
      }
      detail::erase(dict, "I");
    } else {
      detail::erase(dict, "RV");
    }
    auto encoded = detail::encode_text(value, doc.limits().max_string_bytes);
    if (!encoded) {
      return encoded.error();
    }
    dict.set("V", std::move(encoded.value()));
  }
  auto replaced = doc.replace_object(info.field_ref, CosObject::make_dict(std::move(dict)));
  if (!replaced) {
    return replaced.error();
  }

  // Re-read after changing /V since a field and its widget may be merged.
  const auto display = field.display(value);
  detail::WidgetFonts fonts;
  for (std::size_t i = 0; i < info.widget_refs.size(); ++i) {
    auto widget = dictionary(doc, CosObject(info.widget_refs[i]));
    if (!widget) {
      return widget.error();
    }
    auto& annot = widget.value();
    if (button(info.type)) {
      annot.set("AS", CosObject::make_name(std::string(state_for(field, i, value))));
    }
    if (generate) {
      auto normal =
          detail::make_appearance(doc, info, field.attrs, annot, display,
                                  button(info.type) ? field.states[i] : std::string_view{}, fonts);
      if (!normal) {
        return normal.error();
      }
      if (normal.value().is_null()) {
        need_appearances = true;
        detail::erase(annot, "AP");
      } else {
        CosDict ap;
        ap.set("N", std::move(normal.value()));
        annot.set("AP", CosObject::make_dict(std::move(ap)));
      }
    } else if (!button(info.type)) {
      // A later, unrelated fill can clear /NeedAppearances. Do not let a
      // stale appearance survive that change or get baked during flattening.
      detail::erase(annot, "AP");
    }
    auto status = doc.replace_object(info.widget_refs[i], CosObject::make_dict(std::move(annot)));
    if (!status) {
      return status.error();
    }
  }
  return {};
}

Result<std::size_t> update(Document& doc, const core::JsonValue::Object& edits, bool generate) {
  auto form = acroform(doc);
  if (!form) {
    return form.error();
  }
  auto fields = FieldTree(doc).read(form.value());
  if (!fields) {
    return fields.error();
  }
  std::map<std::string_view, const Field*> by_name;
  for (const auto& field : fields.value()) {
    auto [it, unique] = by_name.emplace(field.info.qualified_name, &field);
    if (!unique) {
      it->second = nullptr;
    }
  }
  Document staged = doc;
  bool need_appearances = !generate;
  for (const auto& [name, item] : edits) {
    auto found = by_name.find(name);
    if (found == by_name.end()) {
      return Error{ErrorCode::NotFound, 0, "Unknown form field: " + name};
    }
    if (!found->second) {
      return invalid("Ambiguous field name: " + name);
    }
    const auto& field = *found->second;
    std::string value;
    if (const auto* text = item.as_string()) {
      value = *text;
    } else if (const auto* flag = item.as_bool()) {
      if (button(field.info.type)) {
        value = *flag ? field.info.on_state.value_or("Yes") : "Off";
      } else {
        value = *flag ? "true" : "false";
      }
    } else {
      return invalid("Expected a string or boolean for field " + name);
    }
    auto status = update_field(staged, field, std::move(value), generate, need_appearances);
    if (!status) {
      return status.error();
    }
  }
  if (!edits.empty() && (need_appearances || form.value().contains("NeedAppearances"))) {
    form.value().set("NeedAppearances", CosObject::make_bool(need_appearances));
    if (auto status = save_acroform(staged, std::move(form.value())); !status) {
      return status.error();
    }
  }
  doc = std::move(staged);
  return edits.size();
}

// Transform the form's four corners by /Matrix, then map their axis-aligned
// bounds to the widget. The Do operator itself applies /Matrix exactly once.
Result<std::string> placement(const Document& doc, const CosDict& appearance, PageBox rect) {
  auto box = detail::appearance_box(doc, appearance, "BBox");
  auto matrix = lookup(doc, appearance, "Matrix");
  if (!box || !matrix) {
    return !box ? box.error() : matrix.error();
  }
  std::array<double, 6> m{1, 0, 0, 1, 0, 0};
  if (!matrix.value().is_null()) {
    const auto* values = matrix.value().as_array();
    if (!values || values->elements.size() != m.size()) {
      return invalid("Expected six numbers in appearance /Matrix");
    }
    for (std::size_t i = 0; i < m.size(); ++i) {
      auto number = doc.dereference(values->elements[i]);
      if (!number) {
        return number.error();
      }
      auto n = number.value().as_number();
      if (!n || !std::isfinite(*n)) {
        return invalid("Invalid appearance /Matrix");
      }
      m[i] = *n;
    }
  }
  const auto [a, b, c, d, e, f] = m;
  const auto [x0, y0, x1, y1] = box.value();
  const double left = std::min(a * x0, a * x1) + std::min(c * y0, c * y1) + e;
  const double bottom = std::min(b * x0, b * x1) + std::min(d * y0, d * y1) + f;
  const double width = std::abs(a) * (x1 - x0) + std::abs(c) * (y1 - y0);
  const double height = std::abs(b) * (x1 - x0) + std::abs(d) * (y1 - y0);
  if (!(width > 0 && height > 0)) {
    return invalid("Empty transformed appearance /BBox");
  }
  const double sx = (rect.x1 - rect.x0) / width;
  const double sy = (rect.y1 - rect.y0) / height;
  std::string result;
  for (double n : {sx, 0.0, 0.0, sy, rect.x0 - sx * left, rect.y0 - sy * bottom}) {
    if (!std::isfinite(n)) {
      return invalid("Invalid widget transform");
    }
    result += cos::format_pdf_real(n) + " ";
  }
  return result;
}

struct Widget {
  const Field* field = nullptr;
  std::size_t index = 0;
};

using Widgets = std::map<CosRef, Widget>;

Result<CosObject> select_normal(const Document& doc, const CosObject& normal,
                                std::string_view state) {
  auto object = doc.dereference(normal);
  if (!object) {
    return object.error();
  }
  if (const auto* dict = object.value().as_dict()) {
    if (const auto* stream = dict->get(state)) {
      return *stream;
    }
    return CosObject{};
  }
  return object.value().is_stream() ? normal : CosObject{};
}

Result<CosObject> normal_appearance(Document& doc, const CosDict& annot, Widget widget,
                                    bool regenerate) {
  const auto* field = widget.field;
  std::string_view state = annot.get_name("AS").value_or("Off");
  std::string_view value;
  if (field && field->info.value) {
    value = *field->info.value;
    if (button(field->info.type) && (!annot.contains("AS") || regenerate)) {
      state = state_for(*field, widget.index, value);
    }
  }
  const bool can_generate =
      field && (field->info.type == FieldType::Text || field->info.type == FieldType::Choice ||
                button(field->info.type));
  if (!regenerate || !can_generate) {
    auto ap = optional_dict(doc, annot, "AP");
    if (!ap) {
      return ap.error();
    }
    if (const auto* normal = ap.value().get("N")) {
      auto selected = select_normal(doc, *normal, state);
      if (!selected || !selected.value().is_null()) {
        return selected;
      }
    }
  }
  if (!can_generate) {
    return CosObject{};
  }
  detail::WidgetFonts fonts;
  auto normal = detail::make_appearance(
      doc, field->info, field->attrs, annot, field->display(value),
      button(field->info.type) ? field->states[widget.index] : std::string_view{}, fonts);
  if (!normal) {
    return normal.error();
  }
  if (normal.value().is_null()) {
    // Flattening must never discard a value that could not be painted.
    return Error{ErrorCode::NotImplemented, 0,
                 "Choose a font to replace this unsupported text encoding"};
  }
  return select_normal(doc, normal.value(), state);
}

Result<CosRef> operators_stream(Document& doc, std::string_view text) {
  if (text.size() > doc.limits().max_decompressed_bytes) {
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "Widget operators exceed byte limit"};
  }
  const auto bytes = std::as_bytes(std::span(text));
  return detail::store_stream(doc, {}, {bytes.begin(), bytes.end()});
}

Result<void> append_draws(Document& doc, ResolvedPage& page, CosDict objects,
                          const std::string& draws) {
  auto resources = optional_dict(doc, page.dict, "Resources");
  if (!resources) {
    return resources.error();
  }
  resources.value().set("XObject", CosObject::make_dict(std::move(objects)));
  page.dict.set("Resources", CosObject::make_dict(std::move(resources.value())));

  // Isolate the original graphics state without decoding or mutating any
  // existing (potentially shared) page streams.
  auto refs = page_content_refs(doc, page.info.ref);
  if (!refs) {
    return refs.error();
  }
  CosArray contents;
  if (!refs.value().empty()) {
    auto before = operators_stream(doc, "q\n");
    if (!before) {
      return before.error();
    }
    contents.elements.emplace_back(before.value());
    for (const auto ref : refs.value()) {
      contents.elements.emplace_back(ref);
    }
  }
  auto after = operators_stream(doc, refs.value().empty() ? draws : "\nQ\n" + draws);
  if (!after) {
    return after.error();
  }
  contents.elements.emplace_back(after.value());
  if (contents.elements.size() > doc.limits().max_container_elements) {
    return excessive("Too many page content streams");
  }
  page.dict.set("Contents", CosObject::make_array(std::move(contents)));
  return {};
}

Result<std::size_t> flatten_page(Document& doc, ResolvedPage& page, const Widgets& widgets,
                                 bool regenerate) {
  auto annotations = lookup(doc, page.dict, "Annots");
  if (!annotations) {
    return annotations.error();
  }
  if (annotations.value().is_null()) {
    return std::size_t{0};
  }
  const auto* array = annotations.value().as_array();
  if (!array || array->elements.size() > doc.limits().max_container_elements) {
    return invalid("Invalid /Annots array");
  }
  auto resources = optional_dict(doc, page.dict, "Resources");
  if (!resources) {
    return resources.error();
  }
  auto objects = optional_dict(doc, resources.value(), "XObject");
  if (!objects) {
    return objects.error();
  }
  CosArray keep;
  std::string draws;
  std::size_t count = 0;
  std::size_t next = 0;
  for (const auto& item : array->elements) {
    auto object = doc.dereference(item);
    if (!object) {
      return object.error();
    }
    const auto* annot = object.value().as_dict();
    if (!annot || annot->get_name("Subtype") != "Widget") {
      keep.elements.push_back(item);
      continue;
    }
    // Invisible, Hidden, NoView. The Print flag does not affect screen display.
    if (annot->get_int("F").value_or(0) & (1 | 2 | 32)) {
      continue;
    }
    auto rect = detail::appearance_box(doc, *annot, "Rect");
    if (!rect) {
      return rect.error();
    }
    if (rect.value().x0 == rect.value().x1 || rect.value().y0 == rect.value().y1) {
      continue;
    }
    auto found = widgets.find(item.as_ref().value_or(CosRef{}));
    auto normal = normal_appearance(doc, *annot, found == widgets.end() ? Widget{} : found->second,
                                    regenerate);
    if (!normal) {
      return normal.error();
    }
    if (normal.value().is_null()) {
      continue;
    }
    auto form = doc.dereference(normal.value());
    if (!form) {
      return form.error();
    }
    const auto* stream = form.value().as_stream();
    if (!stream) {
      return invalid("Expected widget appearance stream");
    }
    auto matrix = placement(doc, stream->dict, rect.value());
    if (!matrix) {
      return matrix.error();
    }
    if (!normal.value().is_ref() || stream->dict.get_name("Subtype") != "Form") {
      auto copy = *stream;
      copy.dict.set("Type", CosObject::make_name("XObject"));
      copy.dict.set("Subtype", CosObject::make_name("Form"));
      auto ref = detail::allocate(doc, CosObject::make_stream(std::move(copy)));
      if (!ref) {
        return ref.error();
      }
      normal = CosObject(ref.value());
    }
    std::string name;
    do {
      name = "VlmWidget" + std::to_string(next++);
    } while (objects.value().contains(name));
    if (objects.value().entries.size() >= doc.limits().max_container_elements) {
      return excessive("Too many widget XObjects");
    }
    objects.value().set(name, std::move(normal.value()));
    draws += "q " + matrix.value() + "cm /" + name + " Do Q\n";
    if (draws.size() > doc.limits().max_decompressed_bytes) {
      return excessive("Too many widget operators");
    }
    ++count;
  }
  if (keep.elements.size() == array->elements.size()) {
    return std::size_t{0};
  }
  if (keep.elements.empty()) {
    detail::erase(page.dict, "Annots");
  } else {
    page.dict.set("Annots", CosObject::make_array(std::move(keep)));
  }
  if (!draws.empty()) {
    auto status = append_draws(doc, page, std::move(objects.value()), draws);
    if (!status) {
      return status.error();
    }
  }
  auto status = doc.replace_object(page.info.ref, CosObject::make_dict(std::move(page.dict)));
  if (!status) {
    return status.error();
  }
  return count;
}

}  // namespace

Result<void> detail::detach_widgets(Document& doc, const std::set<CosRef>& removed) {
  if (removed.empty()) {
    return {};
  }
  auto form = acroform(doc);
  if (!form) {
    return form.error();
  }
  auto detached = removed;
  std::set<CosRef> seen;
  std::size_t remaining = doc.limits().max_object_count;
  // Work bottom-up. Keep surviving indirect field identities (including
  // /Parent links), but replace modified arrays privately if they were shared.
  auto prune = [&](auto& self, CosDict& owner, std::string_view key,
                   std::size_t depth) -> Result<bool> {
    auto object = lookup(doc, owner, key);
    if (!object) {
      return object.error();
    }
    if (object.value().is_null()) {
      return false;
    }
    const auto* array = object.value().as_array();
    if (!array) {
      return invalid("Expected AcroForm array in /" + std::string(key));
    }
    if (array->elements.size() > doc.limits().max_container_elements ||
        array->elements.size() > remaining) {
      return excessive("AcroForm traversal limit exceeded");
    }
    remaining -= array->elements.size();
    CosArray keep;
    bool changed = false;
    for (const auto& item : array->elements) {
      const auto ref = item.as_ref();
      if (ref && detached.contains(*ref)) {
        continue;
      }
      if (key != "CO") {
        if (depth > doc.limits().max_nesting_depth) {
          return Error{ErrorCode::NestingDepthExceeded, 0, "AcroForm tree depth exceeded"};
        }
        if (ref && !seen.insert(*ref).second) {
          return Error{ErrorCode::CycleDetected, 0, "Repeated field in AcroForm tree"};
        }
        auto node = dictionary(doc, item);
        if (!node) {
          return node.error();
        }
        auto kids = self(self, node.value(), "Kids", depth + 1);
        if (!kids) {
          return kids.error();
        }
        if (kids.value()) {
          if (node.value().get("Kids")->as_array()->elements.empty()) {
            if (ref) {
              detached.insert(*ref);
            }
            continue;
          }
          auto updated = CosObject::make_dict(std::move(node.value()));
          if (!ref) {
            keep.elements.push_back(std::move(updated));
            changed = true;
            continue;
          }
          if (auto status = doc.replace_object(*ref, std::move(updated)); !status) {
            return status.error();
          }
        }
      }
      keep.elements.push_back(item);
    }
    if (!changed && keep.elements.size() == array->elements.size()) {
      return false;
    }
    if (key == "CO" && keep.elements.empty()) {
      erase(owner, key);
    } else {
      owner.set(std::string(key), CosObject::make_array(std::move(keep)));
    }
    return true;
  };
  auto fields = prune(prune, form.value(), "Fields", 0);
  if (!fields) {
    return fields.error();
  }
  auto order = prune(prune, form.value(), "CO", 0);
  if (!order) {
    return order.error();
  }
  if (fields.value() || order.value()) {
    return save_acroform(doc, std::move(form.value()));
  }
  return {};
}

Result<std::vector<detail::SignatureField>> detail::signature_fields(const Document& doc) {
  auto form = acroform(doc);
  if (!form) {
    return form.error();
  }
  auto fields = FieldTree(doc).read(form.value());
  if (!fields) {
    return fields.error();
  }
  std::vector<SignatureField> result;
  for (auto& field : fields.value()) {
    if (field.info.type == FieldType::Signature) {
      const auto* value = field.attrs.get("V");
      result.push_back({std::move(field.info.qualified_name), value ? *value : CosObject{}});
    }
  }
  return result;
}

Result<std::vector<FormFieldInfo>> list_form_fields(const Document& doc) {
  auto form = acroform(doc);
  if (!form) {
    return form.error();
  }
  auto fields = FieldTree(doc).read(form.value());
  if (!fields) {
    return fields.error();
  }
  std::vector<FormFieldInfo> result;
  result.reserve(fields.value().size());
  for (auto& field : fields.value()) {
    result.push_back(std::move(field.info));
  }
  return result;
}

Result<void> set_form_field_value(Document& doc, std::string_view qualified_name,
                                  const std::string& value, bool generate_appearance) {
  auto status = update(doc, {{std::string(qualified_name), value}}, generate_appearance);
  if (!status) {
    return status.error();
  }
  return {};
}

Result<std::size_t> fill_form_from_json(Document& doc, std::string_view json_text) {
  auto parsed = core::parse_json(json_text, doc.limits());
  if (!parsed) {
    return parsed.error();
  }
  auto* edits = parsed.value().as_object();
  if (!edits) {
    return invalid("Expected a JSON object mapping form fields to values");
  }
  return update(doc, *edits, true);
}

Result<std::size_t> flatten_forms(Document& doc) {
  auto root = detail::catalog(doc);
  if (!root) {
    return root.error();
  }
  auto form = optional_dict(doc, root.value(), "AcroForm");
  if (!form) {
    return form.error();
  }
  auto fields = FieldTree(doc).read(form.value());
  if (!fields) {
    return fields.error();
  }
  Widgets widgets;
  for (const auto& field : fields.value()) {
    for (std::size_t i = 0; i < field.info.widget_refs.size(); ++i) {
      widgets.emplace(field.info.widget_refs[i], Widget{&field, i});
    }
  }
  auto need = lookup(doc, form.value(), "NeedAppearances");
  auto pages = resolve_pages(doc);
  if (!need || !pages) {
    return !need ? need.error() : pages.error();
  }
  auto staged = doc;
  std::size_t count = 0;
  for (auto& page : pages.value()) {
    auto flattened = flatten_page(staged, page, widgets, need.value().as_bool().value_or(false));
    if (!flattened) {
      return flattened.error();
    }
    count += flattened.value();
  }
  if (root.value().contains("AcroForm")) {
    detail::erase(root.value(), "AcroForm");
    auto status = detail::replace_catalog(staged, std::move(root.value()));
    if (!status) {
      return status.error();
    }
  }
  doc = std::move(staged);
  return count;
}

}  // namespace vellum::doc
