#pragma once

/**
 * @file vellum/cos/object.hpp
 * @ingroup vellum_cos
 * @brief PDF Carousel Object System (COS) value types: Null, Bool, Int, Real, Name, String, Array, Dict, Stream, Ref.
 */

#include <compare>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace vellum::cos {

struct CosArray;
struct CosDict;
struct CosStream;

struct CosNull {
  bool operator==(const CosNull&) const = default;
};

struct CosName {
  std::string value;
  bool operator==(const CosName&) const = default;
};

struct CosString {
  std::string bytes;
  bool is_hex = false;
  // Token position in the original file for strings in uncompressed indirect
  // objects. Provenance does not participate in COS value equality.
  std::size_t token_offset = std::string::npos;
  bool operator==(const CosString& other) const {
    return bytes == other.bytes && is_hex == other.is_hex;
  }
};

struct CosRef {
  std::uint32_t obj_num = 0;
  std::uint16_t gen_num = 0;

  bool operator==(const CosRef&) const = default;
  auto operator<=>(const CosRef&) const = default;
};

class CosObject {
 public:
  using Storage = std::variant<CosNull,
                               bool,
                               std::int64_t,
                               double,
                               CosName,
                               CosString,
                               CosRef,
                               std::shared_ptr<CosArray>,
                               std::shared_ptr<CosDict>,
                               std::shared_ptr<CosStream>>;

  CosObject() : storage_(CosNull{}) {}
  explicit CosObject(Storage storage) : storage_(std::move(storage)) {}

  [[nodiscard]] static CosObject make_null() { return CosObject(CosNull{}); }
  [[nodiscard]] static CosObject make_bool(bool value) { return CosObject(value); }
  [[nodiscard]] static CosObject make_int(std::int64_t value) { return CosObject(value); }
  [[nodiscard]] static CosObject make_real(double value) { return CosObject(value); }
  [[nodiscard]] static CosObject make_name(std::string name) {
    return CosObject(CosName{std::move(name)});
  }
  [[nodiscard]] static CosObject make_string(std::string bytes, bool is_hex = false) {
    return CosObject(CosString{std::move(bytes), is_hex});
  }
  [[nodiscard]] static CosObject make_ref(std::uint32_t obj_num, std::uint16_t gen_num) {
    return CosObject(CosRef{obj_num, gen_num});
  }
  [[nodiscard]] static CosObject make_array(CosArray array);
  [[nodiscard]] static CosObject make_dict(CosDict dict);
  [[nodiscard]] static CosObject make_stream(CosStream stream);

  [[nodiscard]] bool is_null() const noexcept { return std::holds_alternative<CosNull>(storage_); }
  [[nodiscard]] bool is_bool() const noexcept { return std::holds_alternative<bool>(storage_); }
  [[nodiscard]] bool is_int() const noexcept {
    return std::holds_alternative<std::int64_t>(storage_);
  }
  [[nodiscard]] bool is_real() const noexcept { return std::holds_alternative<double>(storage_); }
  [[nodiscard]] bool is_number() const noexcept { return is_int() || is_real(); }
  [[nodiscard]] bool is_name() const noexcept { return std::holds_alternative<CosName>(storage_); }
  [[nodiscard]] bool is_string() const noexcept {
    return std::holds_alternative<CosString>(storage_);
  }
  [[nodiscard]] bool is_ref() const noexcept { return std::holds_alternative<CosRef>(storage_); }
  [[nodiscard]] bool is_array() const noexcept {
    return std::holds_alternative<std::shared_ptr<CosArray>>(storage_);
  }
  [[nodiscard]] bool is_dict() const noexcept {
    return std::holds_alternative<std::shared_ptr<CosDict>>(storage_);
  }
  [[nodiscard]] bool is_stream() const noexcept {
    return std::holds_alternative<std::shared_ptr<CosStream>>(storage_);
  }

  [[nodiscard]] std::optional<bool> as_bool() const noexcept {
    if (const auto* p = std::get_if<bool>(&storage_)) {
      return *p;
    }
    return std::nullopt;
  }

  [[nodiscard]] std::optional<std::int64_t> as_int() const noexcept {
    if (const auto* p = std::get_if<std::int64_t>(&storage_)) {
      return *p;
    }
    return std::nullopt;
  }

  [[nodiscard]] std::optional<double> as_real() const noexcept {
    if (const auto* p = std::get_if<double>(&storage_)) {
      return *p;
    }
    return std::nullopt;
  }

  [[nodiscard]] std::optional<double> as_number() const noexcept {
    if (const auto* p = std::get_if<double>(&storage_)) {
      return *p;
    }
    if (const auto* p = std::get_if<std::int64_t>(&storage_)) {
      return static_cast<double>(*p);
    }
    return std::nullopt;
  }

  [[nodiscard]] const CosName* as_name() const noexcept { return std::get_if<CosName>(&storage_); }
  [[nodiscard]] const CosString* as_string() const noexcept {
    return std::get_if<CosString>(&storage_);
  }
  [[nodiscard]] std::optional<CosRef> as_ref() const noexcept {
    if (const auto* p = std::get_if<CosRef>(&storage_)) {
      return *p;
    }
    return std::nullopt;
  }

  [[nodiscard]] const CosArray* as_array() const noexcept {
    if (const auto* p = std::get_if<std::shared_ptr<CosArray>>(&storage_)) {
      return p->get();
    }
    return nullptr;
  }

  [[nodiscard]] const CosDict* as_dict() const noexcept {
    if (const auto* p = std::get_if<std::shared_ptr<CosDict>>(&storage_)) {
      return p->get();
    }
    return nullptr;
  }

  [[nodiscard]] const CosStream* as_stream() const noexcept {
    if (const auto* p = std::get_if<std::shared_ptr<CosStream>>(&storage_)) {
      return p->get();
    }
    return nullptr;
  }

  [[nodiscard]] const Storage& storage() const noexcept { return storage_; }

  /// Renders inspection JSON. Negative indent selects compact output, positive widths cap at 128.
  [[nodiscard]] std::string to_json(int indent = -1) const;

 private:
  Storage storage_;
};

struct CosArray {
  std::vector<CosObject> elements;
};

struct CosDict {
  struct Entry {
    std::string key;
    CosObject value;
  };

  std::vector<Entry> entries;

  /// PDF null values count as absent for lookup. The original entry remains in entries.
  [[nodiscard]] const CosObject* get(std::string_view key) const noexcept;
  [[nodiscard]] CosObject* get_mut(std::string_view key) noexcept;
  [[nodiscard]] bool contains(std::string_view key) const noexcept { return get(key) != nullptr; }
  void set(std::string key, CosObject value);

  [[nodiscard]] std::optional<std::int64_t> get_int(std::string_view key) const noexcept;
  [[nodiscard]] std::optional<std::string_view> get_name(std::string_view key) const noexcept;
};

struct CosStream {
  CosDict dict;
  std::size_t raw_offset = 0;
  std::size_t raw_length = 0;
  std::vector<std::byte> owned_data;
  // Original indirect object for lazy reads, even if copied to another object.
  CosRef source_ref{};
};

struct IndirectObject {
  CosRef ref{};
  CosObject value;
  std::size_t byte_offset = 0;
};

}  // namespace vellum::cos
