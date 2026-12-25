#include "object_crypto.hpp"

#include <algorithm>
#include <utility>

namespace vellum::doc::detail {
using cos::CosDict;
using cos::CosObject;
using cos::CosRef;

const cos::CosString* first_id(const CosObject* id) {
  const auto* array = id ? id->as_array() : nullptr;
  return array && !array->elements.empty() ? array->elements.front().as_string() : nullptr;
}

Result<void> crypt_strings(CosDict& dict, CosRef ref, const StandardSecurityHandler& handler,
                           crypto::RandomSource* encrypt_rng) {
  const auto type = dict.get_name("Type");
  const bool signature = type == "Sig" || type == "DocTimeStamp" ||
                         (dict.contains("ByteRange") && dict.contains("Filter"));
  for (auto& entry : dict.entries) {
    if (signature && entry.key == "Contents" && entry.value.is_string()) {
      continue;
    }
    auto result = crypt_strings(entry.value, ref, handler, encrypt_rng);
    if (!result) {
      return result.error();
    }
  }
  return {};
}

Result<void> crypt_strings(CosObject& object, CosRef ref, const StandardSecurityHandler& handler,
                           crypto::RandomSource* encrypt_rng) {
  const auto method = handler.info().string_method;
  if (method == CipherMethod::Identity) {
    return {};
  }
  if (const auto* str = object.as_string()) {
    const auto input = std::as_bytes(std::span(str->bytes));
    auto output = encrypt_rng ? handler.encrypt(ref, method, input, *encrypt_rng)
                              : handler.decrypt(ref, method, input);
    if (!output) {
      return output.error();
    }
    const auto& bytes = output.value();
    std::string value;
    if (!bytes.empty()) {
      value.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    }
    object = CosObject::make_string(std::move(value), encrypt_rng || str->is_hex);
  } else if (const auto* array = object.as_array()) {
    auto copy = *array;
    for (auto& item : copy.elements) {
      auto status = crypt_strings(item, ref, handler, encrypt_rng);
      if (!status) {
        return status.error();
      }
    }
    object = CosObject::make_array(std::move(copy));
  } else if (const auto* dict = object.as_dict()) {
    auto copy = *dict;
    auto status = crypt_strings(copy, ref, handler, encrypt_rng);
    if (!status) {
      return status.error();
    }
    object = CosObject::make_dict(std::move(copy));
  }
  return {};
}

bool starts_with_crypt(const CosObject& filters) {
  const auto* array = filters.as_array();
  const auto* name =
      array && !array->elements.empty() ? array->elements.front().as_name() : filters.as_name();
  return name && name->value == "Crypt";
}

namespace {

Result<CipherMethod> explicit_cipher(const CosObject& filter, const CosObject* params,
                                     const StandardSecurityHandler* handler) {
  if (handler && handler->info().V < 4) {
    return Error{ErrorCode::UnsupportedEncryption, 0, "/Crypt requires V >= 4"};
  }
  const auto count = filter.is_array() ? filter.as_array()->elements.size() : 1U;
  const auto* array = params ? params->as_array() : nullptr;
  if (params && (array ? array->elements.size() != count : count != 1 || !params->is_dict())) {
    return Error{ErrorCode::SyntaxError, 0, "Invalid /DecodeParms for /Crypt filter"};
  }
  if (array) {
    params = &array->elements.front();
  }
  // An explicit /Crypt replaces the default, even when its /Name is absent.
  if (!params || params->is_null()) {
    return CipherMethod::Identity;
  }
  const auto* dict = params->as_dict();
  if (!dict || (dict->contains("Name") && !dict->get_name("Name"))) {
    return Error{ErrorCode::SyntaxError, 0, "Invalid /Crypt parameters"};
  }
  const auto name = dict->get_name("Name").value_or("Identity");
  if (name == "Identity") {
    return CipherMethod::Identity;
  }
  if (!handler) {
    return Error{ErrorCode::UnsupportedEncryption, 0, "Named crypt filter without /Encrypt"};
  }
  return handler->crypt_filter(name);
}

}  // namespace

Result<CipherMethod> stream_cipher(const CosDict& dict, const StandardSecurityHandler& handler) {
  const auto type = dict.get_name("Type");
  const auto& info = handler.info();
  if (type == "XRef" || (type == "Metadata" && !info.encrypt_metadata)) {
    return CipherMethod::Identity;
  }
  const auto* filter = dict.get("Filter");
  if (filter && filter->is_array()) {
    const auto& stages = filter->as_array()->elements;
    for (std::size_t i = 1; i < stages.size(); ++i) {
      if (starts_with_crypt(stages[i])) {
        return Error{ErrorCode::SyntaxError, 0, "/Crypt must be the first stream filter"};
      }
    }
  }
  if (filter && starts_with_crypt(*filter)) {
    return explicit_cipher(*filter, dict.get("DecodeParms"), &handler);
  }
  return type == "EmbeddedFile" ? info.embedded_file_method : info.stream_method;
}

Result<void> remove_crypt_filter(CosDict& dict, const StandardSecurityHandler* handler) {
  const auto* filter = dict.get("Filter");
  if (!filter || !starts_with_crypt(*filter)) {
    return {};
  }
  const auto* filters = filter->as_array();
  const auto count = filters ? filters->elements.size() : 1U;
  const auto* params = dict.get("DecodeParms");
  const auto* array = params ? params->as_array() : nullptr;
  auto method = explicit_cipher(*filter, params, handler);
  if (!method) {
    return method.error();
  }
  if (count == 1) {
    std::erase_if(dict.entries, [](const auto& entry) {
      return entry.key == "Filter" || entry.key == "DecodeParms";
    });
  } else {
    const auto drop_first = [](const cos::CosArray& all) {
      return CosObject::make_array({{all.elements.begin() + 1, all.elements.end()}});
    };
    dict.set("Filter", drop_first(*filters));
    if (array) {
      dict.set("DecodeParms", drop_first(*array));
    }
  }
  return {};
}

}  // namespace vellum::doc::detail
