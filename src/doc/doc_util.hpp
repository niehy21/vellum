#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "vellum/doc/document.hpp"

namespace vellum::doc::detail {

[[nodiscard]] Result<cos::CosObject> encode_text(std::string_view text, std::size_t limit);
[[nodiscard]] Result<std::optional<std::string>> text_field(const Document& doc,
                                                           const cos::CosDict& dict,
                                                           std::string_view key);

inline Result<cos::CosRef> allocate(Document& doc, cos::CosObject value) {
  auto ref = doc.alloc_object(std::move(value));
  if (!ref.obj_num) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "PDF object number limit reached"};
  }
  return ref;
}

inline Result<cos::CosObject> lookup(const Document& doc, const cos::CosDict& dict,
                                     std::string_view key) {
  const auto* entry = dict.get(key);
  return entry ? doc.dereference(*entry) : cos::CosObject{};
}

inline Result<cos::CosDict> optional_dict(const Document& doc, const cos::CosDict& dict,
                                          std::string_view key) {
  auto field = lookup(doc, dict, key);
  if (!field) {
    return field.error();
  }
  if (field.value().is_null()) {
    return cos::CosDict{};
  }
  if (const auto* value = field.value().as_dict()) {
    return *value;
  }
  return Error{ErrorCode::SyntaxError, 0, "Expected dictionary in /" + std::string(key)};
}

inline Result<cos::CosRef> store_stream(Document& doc, cos::CosDict dict,
                                        std::vector<std::byte> data) {
  if (!std::in_range<std::int64_t>(data.size())) {
    return Error{ErrorCode::InvalidStreamLength, 0, "Stream exceeds PDF integer range"};
  }
  dict.set("Length", cos::CosObject::make_int(static_cast<std::int64_t>(data.size())));
  return allocate(doc,
                  cos::CosObject::make_stream({std::move(dict), 0, data.size(), std::move(data)}));
}

inline void erase(cos::CosDict& dict, std::string_view key) {
  std::erase_if(dict.entries, [key](const auto& entry) { return entry.key == key; });
}

inline Result<cos::CosDict> catalog(const Document& doc) {
  auto root = lookup(doc, doc.trailer(), "Root");
  if (!root) {
    return root.error();
  }
  if (const auto* dict = root.value().as_dict()) {
    return *dict;
  }
  return Error{ErrorCode::SyntaxError, 0, "Missing or invalid document catalog"};
}

inline Result<void> replace_catalog(Document& doc, cos::CosDict dict) {
  auto value = cos::CosObject::make_dict(std::move(dict));
  if (const auto* root = doc.trailer().get("Root"); root && root->is_ref()) {
    return doc.replace_object(*root->as_ref(), std::move(value));
  }
  auto ref = allocate(doc, std::move(value));
  if (!ref) {
    return ref.error();
  }
  doc.set_trailer_entry("Root", cos::CosObject(ref.value()));
  return {};
}

}  // namespace vellum::doc::detail
