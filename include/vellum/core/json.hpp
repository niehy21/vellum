#pragma once

/**
 * @file vellum/core/json.hpp
 * @ingroup vellum_core
 * @brief Pure C++20 RFC 8259 JSON parser and serializer with SecurityLimits enforcement.
 */

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "vellum/core/result.hpp"

namespace vellum::core {

/// Owning JSON tree. Strings and keys are UTF-8. Keys iterate in byte order.
class JsonValue {
public:
  using Array = std::vector<JsonValue>;
  using Object = std::map<std::string, JsonValue, std::less<>>;

  JsonValue(std::nullptr_t = nullptr) : value_(nullptr) {}
  JsonValue(bool value) : value_(value) {}
  JsonValue(int value) : value_(static_cast<std::int64_t>(value)) {}
  JsonValue(std::int64_t value) : value_(value) {}
  JsonValue(double value) : value_(value) {}
  JsonValue(std::string value) : value_(std::move(value)) {}
  JsonValue(std::string_view value) : value_(std::string(value)) {}
  JsonValue(const char* value) : value_(std::string(value)) {}
  JsonValue(Array value) : value_(std::move(value)) {}
  JsonValue(Object value) : value_(std::move(value)) {}

  [[nodiscard]] bool is_null() const noexcept {
    return std::holds_alternative<std::nullptr_t>(value_);
  }
  [[nodiscard]] const bool* as_bool() const noexcept { return std::get_if<bool>(&value_); }
  [[nodiscard]] const std::int64_t* as_int() const noexcept {
    return std::get_if<std::int64_t>(&value_);
  }
  [[nodiscard]] const double* as_real() const noexcept { return std::get_if<double>(&value_); }
  [[nodiscard]] const std::string* as_string() const noexcept {
    return std::get_if<std::string>(&value_);
  }
  [[nodiscard]] const Array* as_array() const noexcept { return std::get_if<Array>(&value_); }
  [[nodiscard]] const Object* as_object() const noexcept { return std::get_if<Object>(&value_); }
  [[nodiscard]] Array* as_array() noexcept { return std::get_if<Array>(&value_); }
  [[nodiscard]] Object* as_object() noexcept { return std::get_if<Object>(&value_); }

  /// Returns nullptr if the value is not an object or the member is missing.
  [[nodiscard]] const JsonValue* find(std::string_view key) const noexcept;
  [[nodiscard]] JsonValue* find(std::string_view key) noexcept;
  bool operator==(const JsonValue&) const = default;

private:
  std::variant<std::nullptr_t, bool, std::int64_t, double, std::string, Array, Object> value_;
};

/// Parse one RFC 8259 value. Reject duplicate keys, malformed Unicode and out-of-range numbers.
[[nodiscard]] Result<JsonValue> parse_json(std::string_view text,
                                           const SecurityLimits& limits = {});

/// A negative indent produces compact JSON. Other values select spaces per level (capped at 128).
/// Invalid UTF-8, non-finite numbers and budget violations return an error.
[[nodiscard]] Result<std::string> write_json(const JsonValue& value, int indent = -1,
                                             const SecurityLimits& limits = {});

}  // namespace vellum::core
