#pragma once

/**
 * @file vellum/cos/serializer.hpp
 * @ingroup vellum_cos
 * @brief Deterministic COS object and real-number serializer for classic, ObjStm, and QDF outputs.
 */

#include <string>
#include <string_view>

#include "vellum/cos/object.hpp"

namespace vellum::cos {

struct SerializeOptions {
  bool pretty = false;
  bool sort_dict_keys = false;
  bool preserve_string_syntax = false;
};

/// Shortest fixed-point spelling. Non-finite values and signed zeros become "0".
[[nodiscard]] std::string format_pdf_real(double value);
[[nodiscard]] std::string serialize_name(std::string_view decoded_name);
[[nodiscard]] std::string serialize_string(const CosString& str);

/// Serialize a direct COS value. For streams this emits just the dictionary.
/// The document writer supplies the payload, stream boundaries and /Length.
[[nodiscard]] std::string serialize_object(const CosObject& obj, const SerializeOptions& opts = {});

}  // namespace vellum::cos
