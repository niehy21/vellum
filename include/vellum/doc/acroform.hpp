#pragma once

/**
 * @file vellum/doc/acroform.hpp
 * @ingroup vellum_doc
 * @brief AcroForm field inspection, Unicode value filling, appearance regeneration, and flattening.
 */

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "vellum/doc/document.hpp"

namespace vellum::doc {

enum class FieldType { Unknown, Text, Checkbox, Radio, Pushbutton, Choice, Signature };

struct FormFieldInfo {
  std::string qualified_name;
  FieldType type = FieldType::Unknown;
  std::uint32_t flags = 0;
  std::optional<std::string> value;
  std::optional<std::string> default_value;
  std::vector<std::string> options;  // Export values, in /Opt order.
  std::optional<std::string> on_state;
  std::vector<cos::CosRef> widget_refs;
  cos::CosRef field_ref{};
  std::vector<std::string> option_labels{};  // Parallel display labels for /Opt export values.
};

/// Terminal fields in tree order. Text strings and field names use UTF-8.
[[nodiscard]] Result<std::vector<FormFieldInfo>> list_form_fields(const Document& doc);
[[nodiscard]] Result<void> set_form_field_value(Document& doc, std::string_view qualified_name,
                                                const std::string& value,
                                                bool generate_appearance = true);
/// Apply a JSON object of field names to strings or booleans as one edit.
[[nodiscard]] Result<std::size_t> fill_form_from_json(Document& doc, std::string_view json_text);
/// Bake visible widget appearances, remove all widgets and detach /AcroForm.
/// Returns the number of widget appearances painted.
[[nodiscard]] Result<std::size_t> flatten_forms(Document& doc);

}  // namespace vellum::doc
