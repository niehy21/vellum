#include "vellum/doc/json_codec.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "object_crypto.hpp"
#include "vellum/doc/attachments.hpp"
#include "vellum/doc/checker.hpp"
#include "vellum/doc/linearize.hpp"
#include "vellum/doc/pages.hpp"

namespace vellum::doc {
namespace {

using core::JsonValue;
using Array = JsonValue::Array;
using Object = JsonValue::Object;
using cos::CosDict;
using cos::CosObject;
using cos::CosRef;
using cos::CosStream;
using Bytes = std::vector<std::byte>;

Error invalid(std::string message) {
  return {ErrorCode::SyntaxError, 0, std::move(message)};
}

std::string reference(CosRef ref) {
  return std::to_string(ref.obj_num) + " " + std::to_string(ref.gen_num) + " R";
}

std::optional<CosRef> parse_reference(std::string_view key) {
  CosRef ref;
  const auto* end = key.data() + key.size();
  auto number = std::from_chars(key.data(), end, ref.obj_num);
  if (number.ec != std::errc{} || number.ptr == end || *number.ptr != ' ') {
    return {};
  }
  auto generation = std::from_chars(number.ptr + 1, end, ref.gen_num);
  if (generation.ec != std::errc{} || key != reference(ref)) {
    return {};
  }
  return ref;
}

// PDF names, keys and strings are byte sequences. Match the inspector's reversible
// mapping of each byte to U+0000..U+00FF, independently of the PDF text encoding.
std::string byte_text(std::string_view bytes) {
  std::string text;
  text.reserve(bytes.size());
  for (char c : bytes) {
    const auto b = static_cast<unsigned char>(c);
    if (b < 128) {
      text += c;
    } else {
      text += static_cast<char>(0xc0U | (b >> 6));
      text += static_cast<char>(0x80U | (b & 63U));
    }
  }
  return text;
}

Result<std::string> pdf_bytes(std::string_view text) {
  // parse_json has already validated UTF-8.
  std::string bytes;
  bytes.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    const auto b = static_cast<unsigned char>(text[i]);
    if (b < 128) {
      bytes += text[i];
    } else if ((b == 0xc2 || b == 0xc3) && i + 1 < text.size()) {
      bytes += static_cast<char>(((b & 3U) << 6) | (static_cast<unsigned char>(text[++i]) & 63U));
    } else {
      return invalid("Expected PDF bytes in the range U+0000 through U+00FF");
    }
  }
  return bytes;
}

constexpr std::string_view kAlphabet =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

Result<std::string> base64(std::span<const std::byte> bytes, const SecurityLimits& limits) {
  const auto groups = bytes.size() / 3 + (bytes.size() % 3 != 0 ? 1U : 0U);
  if (groups > limits.max_string_bytes / 4) {
    return Error{ErrorCode::StringLimitExceeded, 0, "Base64 payload exceeds JSON string limit"};
  }
  std::string out;
  out.reserve(groups * 4);
  unsigned bits = 0;
  unsigned count = 0;
  for (const auto b : bytes) {
    bits = (bits << 8) | std::to_integer<unsigned>(b);
    count += 8;
    while (count >= 6) {
      count -= 6;
      out += kAlphabet[(bits >> count) & 63U];
    }
  }
  if (count != 0) {
    out += kAlphabet[(bits << (6 - count)) & 63U];
    out.append(groups * 4 - out.size(), '=');
  }
  return out;
}

Result<Bytes> unbase64(const JsonValue& value, const SecurityLimits& limits) {
  const auto* text = value.as_string();
  if (!text || text->size() % 4 != 0) {
    return invalid("Expected a padded base64 string");
  }
  const auto padding = text->ends_with("==") ? 2U : text->ends_with('=') ? 1U : 0U;
  const auto size = text->size() / 4 * 3 - padding;
  if (size > limits.max_decompressed_bytes) {
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "Stream exceeds byte limit"};
  }
  Bytes bytes;
  bytes.reserve(size);
  unsigned bits = 0;
  unsigned count = 0;
  for (std::size_t i = 0; i < text->size() - padding; ++i) {
    const auto n = kAlphabet.find((*text)[i]);
    if (n == kAlphabet.npos) {
      return invalid("Invalid base64 character or padding");
    }
    bits = (bits << 6) | static_cast<unsigned>(n);
    count += 6;
    if (count >= 8) {
      count -= 8;
      bytes.push_back(static_cast<std::byte>((bits >> count) & 255U));
    }
  }
  if ((bits & ((1U << count) - 1U)) != 0) {
    return invalid("Nonzero base64 padding bits");
  }
  return bytes;
}

bool is_stream_object(const Object& fields) {
  return fields.contains("dict") || fields.contains("data_base64") ||
         fields.contains("decoded_base64") || fields.contains("raw_length");
}

bool has_tag(const Object& fields) {
  return fields.contains("$ref") || fields.contains("$string") || fields.contains("$dict") ||
         fields.contains("$null");
}

Result<JsonValue> export_value(const CosObject& value, const SecurityLimits& limits,
                               std::size_t depth);

Result<JsonValue> export_dict(const CosDict& dict, const SecurityLimits& limits,
                              std::size_t depth) {
  if (depth >= limits.max_nesting_depth) {
    return Error{ErrorCode::NestingDepthExceeded, 0, "PDF dictionary exceeds nesting limit"};
  }
  if (dict.entries.size() > limits.max_container_elements) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many PDF dictionary entries"};
  }
  Object fields;
  for (const auto& [key, value] : dict.entries) {
    auto item = export_value(value, limits, depth + 1);
    if (!item) {
      return item.error();
    }
    if (!fields.emplace(byte_text(key), std::move(item.value())).second) {
      return invalid("Cannot represent duplicate PDF dictionary keys in JSON");
    }
  }
  return JsonValue(std::move(fields));
}

Result<JsonValue> export_value(const CosObject& value, const SecurityLimits& limits,
                               std::size_t depth) {
  if (value.is_null()) {
    // Only a bare null at the object-map level means deletion.
    return depth == 0 ? JsonValue(Object{{"$null", true}}) : JsonValue{};
  }
  if (const auto b = value.as_bool()) {
    return JsonValue(*b);
  }
  if (const auto n = value.as_int()) {
    return JsonValue(*n);
  }
  if (const auto n = value.as_real()) {
    return JsonValue(*n);
  }
  if (const auto* name = value.as_name()) {
    return JsonValue("/" + byte_text(name->value));
  }
  if (const auto* s = value.as_string()) {
    Object fields{{"$string", byte_text(s->bytes)}};
    if (s->is_hex) {
      fields.emplace("$hex", true);
    }
    return JsonValue(std::move(fields));
  }
  if (const auto ref = value.as_ref()) {
    return JsonValue(Object{{"$ref", Array{std::int64_t{ref->obj_num}, ref->gen_num}}});
  }
  if (const auto* dict = value.as_dict()) {
    auto fields = export_dict(*dict, limits, depth);
    if (!fields) {
      return fields.error();
    }
    const auto& map = *fields.value().as_object();
    if (has_tag(map) || (depth == 0 && is_stream_object(map))) {
      Object escaped;
      escaped.emplace("$dict", std::move(fields.value()));
      return JsonValue(std::move(escaped));
    }
    return fields;
  }
  if (const auto* array = value.as_array()) {
    if (depth >= limits.max_nesting_depth) {
      return Error{ErrorCode::NestingDepthExceeded, 0, "PDF array exceeds nesting limit"};
    }
    if (array->elements.size() > limits.max_container_elements) {
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many PDF array elements"};
    }
    Array result;
    result.reserve(array->elements.size());
    for (const auto& element : array->elements) {
      auto item = export_value(element, limits, depth + 1);
      if (!item) {
        return item.error();
      }
      result.push_back(std::move(item.value()));
    }
    return JsonValue(std::move(result));
  }
  return invalid("Expected a direct PDF value, streams must be indirect");
}

Result<JsonValue> export_stream(const Document& doc, const CosStream& stream, StreamDataMode mode) {
  auto dict = export_dict(stream.dict, doc.limits(), 0);
  if (!dict) {
    return dict.error();
  }
  if (!std::in_range<std::int64_t>(stream.raw_length)) {
    return Error{ErrorCode::InvalidStreamLength, 0, "Stream length exceeds integer range"};
  }
  Object result;
  result.emplace("dict", std::move(dict.value()));
  result.emplace("raw_length", static_cast<std::int64_t>(stream.raw_length));
  if (mode == StreamDataMode::Inline) {
    auto bytes = doc.raw_stream_data(stream);
    if (!bytes) {
      return bytes.error();
    }
    auto payload = base64(bytes.value(), doc.limits());
    if (!payload) {
      return payload.error();
    }
    result.emplace("data_base64", std::move(payload.value()));
  } else if (mode == StreamDataMode::Decoded) {
    auto bytes = doc.decode_stream(stream);
    if (!bytes) {
      return bytes.error();
    }
    auto payload = base64(bytes.value(), doc.limits());
    if (!payload) {
      return payload.error();
    }
    result.emplace("decoded_base64", std::move(payload.value()));
  }
  return JsonValue(std::move(result));
}

Array box(PageBox b) {
  return {b.x0, b.y0, b.x1, b.y1};
}

Result<JsonValue> page_summary(const Document& doc) {
  auto pages = list_pages(doc);
  if (!pages) {
    return pages.error();
  }
  Array result;
  for (const auto& page : pages.value()) {
    auto contents = page_content_refs(doc, page.ref);
    if (!contents) {
      return contents.error();
    }
    Array refs;
    for (const auto ref : contents.value()) {
      refs.emplace_back(reference(ref));
    }
    Object fields{{"index", static_cast<std::int64_t>(page.index)},
                  {"ref", reference(page.ref)},
                  {"object_ref", reference(page.ref)},
                  {"media_box", box(page.media_box)},
                  {"crop_box", page.crop_box ? JsonValue(box(*page.crop_box)) : JsonValue{}},
                  {"rotate", page.rotate}};
    fields.emplace("content_refs", std::move(refs));
    result.emplace_back(std::move(fields));
  }
  return JsonValue(std::move(result));
}

JsonValue outline_summary(const std::vector<OutlineItem>& items) {
  Array result;
  for (const auto& item : items) {
    Object fields{
        {"title", item.title},
        {"target_page",
         item.target_page ? JsonValue(static_cast<std::int64_t>(*item.target_page)) : JsonValue{}}};
    fields.emplace("children", outline_summary(item.children));
    result.emplace_back(std::move(fields));
  }
  return result;
}

std::string_view cipher_method(CipherMethod method) {
  switch (method) {
    case CipherMethod::Identity:
      return "Identity";
    case CipherMethod::RC4:
      return "RC4";
    case CipherMethod::AESV2:
      return "AESV2";
    case CipherMethod::AESV3:
      return "AESV3";
  }
  return "Unknown";
}

}  // namespace

core::JsonValue encryption_info_json(const EncryptionInfo* info) {
  if (!info) {
    return Object{{"encrypted", false}};
  }
  return Object{{"encrypted", true},
                {"V", info->V},
                {"R", info->R},
                {"key_bits", info->key_bits},
                {"permissions", info->permissions},
                {"encrypt_metadata", info->encrypt_metadata},
                {"stream_method", cipher_method(info->stream_method)},
                {"string_method", cipher_method(info->string_method)},
                {"embedded_file_method", cipher_method(info->embedded_file_method)},
                {"authenticated_as", info->authenticated_as_owner ? "owner" : "user"}};
}

Result<std::string> export_document_json(const Document& doc, const JsonExportOptions& opts) {
  const auto& header = doc.summary().header;
  Object output{{"vellum_json_version", 1},
                {"pdf_version", std::to_string(header.major) + "." + std::to_string(header.minor)},
                {"header_offset", static_cast<std::int64_t>(header.offset)},
                {"is_linearized", Linearizer::inspect(doc).info.is_linearized},
                {"is_encrypted", doc.is_encrypted()},
                {"encryption_info", encryption_info_json(doc.encryption_info())}};
  auto trailer = export_dict(doc.trailer(), doc.limits(), 0);
  if (!trailer) {
    return trailer.error();
  }
  output.emplace("trailer", std::move(trailer.value()));
  if (opts.include_objects) {
    Object objects;
    for (const auto number : doc.object_numbers()) {
      const auto& entry = doc.xref().entries.at(number);
      const auto generation = entry.type == XRefEntryType::Compressed ? 0U : entry.field2;
      const CosRef ref{number, static_cast<std::uint16_t>(generation)};
      auto object = doc.resolve_object(ref);
      if (!object) {
        return object.error();
      }
      const auto* stream = object.value().as_stream();
      auto item = stream ? export_stream(doc, *stream, opts.stream_data)
                         : export_value(object.value(), doc.limits(), 0);
      if (!item) {
        auto error = item.error();
        error.message = "Object " + reference(ref) + ": " + error.message;
        return error;
      }
      objects.emplace(reference(ref), std::move(item.value()));
    }
    output.emplace("objects", std::move(objects));
  }
  if (opts.include_pages) {
    auto pages = page_summary(doc);
    if (!pages) {
      return pages.error();
    }
    output.emplace("pages", std::move(pages.value()));
  }
  if (opts.include_attachments) {
    auto files = list_attachments(doc);
    if (!files) {
      return files.error();
    }
    Array attachments;
    for (const auto& file : files.value()) {
      attachments.emplace_back(Object{
          {"key", file.key},
          {"filename", file.filename},
          {"mime_type", file.mime_type ? JsonValue(byte_text(*file.mime_type)) : JsonValue{}},
          {"description", file.description ? JsonValue(*file.description) : JsonValue{}},
          {"size", static_cast<std::int64_t>(file.size)},
          {"filespec_ref", reference(file.filespec_ref)},
          {"stream_ref", reference(file.stream_ref)}});
    }
    output.emplace("attachments", std::move(attachments));
  }
  if (opts.include_outlines) {
    auto outlines = read_outlines(doc);
    if (!outlines) {
      return outlines.error();
    }
    output.emplace("outlines", outline_summary(outlines.value()));
  }
  return core::write_json(JsonValue(std::move(output)), opts.indent, doc.limits());
}

namespace {

Result<CosObject> import_value(const JsonValue& json);

Result<CosDict> import_dict(const JsonValue& json) {
  const auto* fields = json.as_object();
  if (!fields) {
    return invalid("Expected a PDF dictionary");
  }
  CosDict result;
  result.entries.reserve(fields->size());
  for (const auto& [field, value] : *fields) {
    auto key = pdf_bytes(field);
    if (!key) {
      return key.error();
    }
    auto item = import_value(value);
    if (!item) {
      return item.error();
    }
    if (key.value().find('\0') != std::string::npos) {
      return invalid("PDF dictionary keys cannot contain NUL");
    }
    result.entries.push_back({std::move(key.value()), std::move(item.value())});
  }
  return result;
}

// The JSON parser has already bounded the depth, byte size and element count
// of this tree. Indirect references remain leaves throughout the conversion.
Result<CosObject> import_value(const JsonValue& json) {
  if (json.is_null()) {
    return CosObject{};
  }
  if (const auto* b = json.as_bool()) {
    return CosObject::make_bool(*b);
  }
  if (const auto* n = json.as_int()) {
    return CosObject::make_int(*n);
  }
  if (const auto* n = json.as_real()) {
    return CosObject::make_real(*n);
  }
  if (const auto* s = json.as_string()) {
    if (s->starts_with('/')) {
      auto name = pdf_bytes(std::string_view(*s).substr(1));
      if (!name) {
        return name.error();
      }
      if (name.value().find('\0') != std::string::npos) {
        return invalid("PDF names cannot contain NUL");
      }
      return CosObject::make_name(std::move(name.value()));
    }
    if (const auto ref = parse_reference(*s)) {
      return CosObject(*ref);
    }
    return CosObject::make_string(*s);
  }
  if (const auto* values = json.as_array()) {
    cos::CosArray result;
    result.elements.reserve(values->size());
    for (const auto& item : *values) {
      auto element = import_value(item);
      if (!element) {
        return element.error();
      }
      result.elements.push_back(std::move(element.value()));
    }
    return CosObject::make_array(std::move(result));
  }
  const auto count = json.as_object()->size();
  if (const auto* tag = json.find("$ref")) {
    const auto* pair = tag->as_array();
    if (count != 1 || !pair || pair->size() != 2) {
      return invalid("Expected $ref: [object number, generation]");
    }
    const auto* number = (*pair)[0].as_int();
    const auto* generation = (*pair)[1].as_int();
    if (!number || !generation || !std::in_range<std::uint32_t>(*number) ||
        !std::in_range<std::uint16_t>(*generation)) {
      return invalid("Invalid $ref number or generation");
    }
    return CosObject::make_ref(static_cast<std::uint32_t>(*number),
                               static_cast<std::uint16_t>(*generation));
  }
  if (const auto* tag = json.find("$string")) {
    const auto* hex = json.find("$hex");
    if (!tag->as_string() || (hex && !hex->as_bool()) || count != (hex ? 2U : 1U)) {
      return invalid("Expected $string with optional boolean $hex");
    }
    auto bytes = pdf_bytes(*tag->as_string());
    if (!bytes) {
      return bytes.error();
    }
    return CosObject::make_string(std::move(bytes.value()), hex && *hex->as_bool());
  }
  if (const auto* tag = json.find("$null")) {
    if (count != 1 || !tag->as_bool() || !*tag->as_bool()) {
      return invalid("Expected $null: true");
    }
    return CosObject{};
  }
  const auto* escaped = json.find("$dict");
  if (escaped && count != 1) {
    return invalid("Unexpected fields alongside $dict");
  }
  auto dict = import_dict(escaped ? *escaped : json);
  if (!dict) {
    return dict.error();
  }
  return CosObject::make_dict(std::move(dict.value()));
}

}  // namespace

// Keep sparse numbering, generations and the allocator consistent without making
// arbitrary xref edits part of Document's public API.
class JsonImporter {
public:
  explicit JsonImporter(Document& doc) : doc_(doc) {}

  Result<void> apply(const JsonValue& root, bool creating, std::string_view password = {}) {
    if (!root.as_object()) {
      return invalid("Expected a Vellum JSON document");
    }
    if (const auto* version = root.find("vellum_json_version");
        version && (!version->as_int() || *version->as_int() != 1)) {
      return invalid("Unsupported vellum_json_version");
    }
    if (const auto* version = root.find("pdf_version"); creating && version) {
      const auto* s = version->as_string();
      if (!s || s->size() != 3 ||
          (*s != "2.0" && (!s->starts_with("1.") || (*s)[2] < '0' || (*s)[2] > '7'))) {
        return Error{ErrorCode::InvalidHeader, 0, "Expected PDF version 1.0 through 1.7 or 2.0"};
      }
      doc_.summary_.header = {(*s)[0] - '0', (*s)[2] - '0', 0};
    }
    const auto* objects = root.find("objects");
    const auto* trailer = root.find("trailer");
    if ((!objects && !trailer) || (objects && !objects->as_object()) ||
        (trailer && !trailer->as_object())) {
      return invalid("Expected an objects or trailer dictionary");
    }
    if (objects) {
      auto status = prepare(*objects->as_object());
      if (!status) {
        return status.error();
      }
    }
    if (trailer) {
      auto status = merge_trailer(*trailer, creating);
      if (!status) {
        return status.error();
      }
    }
    // Install direct objects first, including the indirect /Filter and
    // /DecodeParms values needed to encode streams in the second pass.
    auto size = doc_.trailer().get_int("Size").value_or(0);
    for (auto& [number, edit] : edits_) {
      const auto ref = edit.ref;
      if (edit.remove) {
        auto status = doc_.delete_object(ref);
        if (!status) {
          return status.error();
        }
        continue;
      }
      if (!doc_.live_entry(ref)) {
        doc_.xref_.entries.emplace(number, XRefEntry{XRefEntryType::InUse, 0, ref.gen_num});
        size = std::max(size, std::int64_t{number} + 1);
      }
      auto status = doc_.replace_object(ref, std::move(edit.value));
      if (!status) {
        return status.error();
      }
    }
    if (size > doc_.trailer().get_int("Size").value_or(0)) {
      doc_.set_trailer_entry("Size", CosObject::make_int(size));
    }
    if (creating && doc_.trailer().contains("Encrypt")) {
      auto authenticated = doc_.authenticate(password);
      if (!authenticated) {
        return authenticated.error();
      }
    }
    for (auto& [number, edit] : edits_) {
      if (!edit.payload) {
        continue;
      }
      auto status = install_stream(edit.ref, std::move(*edit.payload));
      if (!status) {
        auto error = status.error();
        error.message = "Stream " + reference(edit.ref) + ": " + error.message;
        return error;
      }
    }
    return {};
  }

private:
  Result<void> merge_trailer(const JsonValue& trailer, bool creating) {
    auto fields = import_dict(trailer);
    if (!fields) {
      return fields.error();
    }
    // Index once. Repeated CosDict::set on a large patch would be quadratic.
    auto& entries = doc_.xref_.trailer.entries;
    std::map<std::string, std::size_t, std::less<>> positions;
    for (std::size_t i = 0; i < entries.size(); ++i) {
      positions.emplace(entries[i].key, i);
    }
    for (auto& [key, item] : fields.value().entries) {
      if (key == "Size") {
        continue;  // Derived from the xref including any new objects.
      }
      if (!creating && key == "Encrypt") {
        const auto* current = doc_.trailer().get(key);
        auto original =
            current ? export_value(*current, doc_.limits(), 1) : Result<JsonValue>(JsonValue{});
        if (!original || original.value() != *trailer.find(key)) {
          return Error{ErrorCode::UnsupportedEncryption, 0,
                       "Use WriteOptions to change encryption"};
        }
        continue;
      }
      if (key == "ID" && doc_.is_encrypted()) {
        const auto* first = detail::first_id(&doc_.original_id_);
        const auto* replacement = detail::first_id(&item);
        if (!first || !replacement || first->bytes != replacement->bytes) {
          return Error{ErrorCode::UnsupportedEncryption, 0, "Cannot change encrypted file ID"};
        }
      }
      // Keep explicit nulls to mask fields inherited from older revisions.
      if (const auto it = positions.find(key); it != positions.end()) {
        entries[it->second].value = std::move(item);
      } else {
        if (entries.size() >= doc_.limits().max_container_elements) {
          return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many merged trailer keys"};
        }
        entries.push_back({std::move(key), std::move(item)});
      }
      doc_.trailer_dirty_ = true;
    }
    return {};
  }

  struct Payload {
    CosStream stream;
    bool decoded = false;
  };

  Result<void> install_stream(CosRef ref, Payload payload) {
    auto& stream = payload.stream;
    auto& dict = stream.dict;
    if (payload.decoded) {
      auto encoded = doc_.encode_stream(dict, stream.owned_data);
      if (!encoded) {
        return encoded.error();
      }
      if (dict.contains("DL")) {
        dict.set("DL", CosObject::make_int(static_cast<std::int64_t>(stream.owned_data.size())));
      }
      stream.owned_data = std::move(encoded.value());
      stream.raw_length = stream.owned_data.size();
      // A successful encode can still exceed the permitted expansion ratio
      // when read back. Check all stages before committing the replacement.
      if (dict.contains("Filter")) {
        auto verified = doc_.decode_stream(stream);
        if (!verified) {
          return verified.error();
        }
      }
    }
    if (!std::in_range<std::int64_t>(stream.raw_length)) {
      return Error{ErrorCode::InvalidStreamLength, 0, "Stream length exceeds PDF integer range"};
    }
    // Keep a valid indirect length and any external-file metadata. The normal
    // set_stream_data replacement API intentionally strips these fields.
    const auto* length = dict.get("Length");
    const auto n = static_cast<std::int64_t>(stream.raw_length);
    auto actual = length ? doc_.dereference(*length) : Result<CosObject>(CosObject{});
    if (!actual || actual.value().as_int() != n) {
      dict.set("Length", CosObject::make_int(n));
    }
    if (dict.entries.size() > doc_.limits().max_container_elements) {
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many stream dictionary entries"};
    }
    return doc_.replace_object(ref, CosObject::make_stream(std::move(stream)));
  }
  struct Edit {
    CosRef ref;
    CosObject value;
    bool remove = false;
    std::optional<Payload> payload;
  };

  Result<void> prepare(const Object& objects) {
    for (const auto& [key, item] : objects) {
      const auto ref = parse_reference(key);
      if (!ref || !ref->obj_num) {
        return invalid("Expected object key 'N G R' with a positive object number");
      }
      const auto number = ref->obj_num;
      if (number >= doc_.limits().max_object_count) {
        return Error{ErrorCode::ContainerLimitExceeded, 0, "PDF object number limit exceeded"};
      }
      if (doc_.xref_.entries.contains(number) && !doc_.live_entry(*ref)) {
        return Error{ErrorCode::NotFound, 0, "Free or stale JSON object reference " + key};
      }
      if (doc_.encrypt_ref_ == ref) {
        auto current = doc_.resolve_object(*ref);
        if (!current) {
          return current.error();
        }
        auto original = export_value(current.value(), doc_.limits(), 0);
        if (!original || original.value() != item) {
          return Error{ErrorCode::UnsupportedEncryption, 0, "Cannot modify encryption dictionary"};
        }
        continue;
      }
      auto [it, inserted] = edits_.try_emplace(number);
      if (!inserted) {
        return invalid("Multiple generations for one JSON object number");
      }
      auto& edit = it->second;
      edit.ref = *ref;
      if (item.is_null()) {
        edit.remove = true;
      } else if (item.as_object() && is_stream_object(*item.as_object())) {
        auto status = prepare_stream(edit, item);
        if (!status) {
          auto error = status.error();
          error.message = "Stream " + key + ": " + error.message;
          return error;
        }
      } else {
        auto value = import_value(item);
        if (!value) {
          return value.error();
        }
        edit.value = std::move(value.value());
      }
    }
    return {};
  }

  Result<void> prepare_stream(Edit& edit, const JsonValue& item) const {
    const auto* fields = item.find("dict");
    const auto* length = item.find("raw_length");
    const auto* raw = item.find("data_base64");
    const auto* decoded = item.find("decoded_base64");
    for (const auto& [key, value] : *item.as_object()) {
      if (key != "dict" && key != "raw_length" && key != "data_base64" && key != "decoded_base64") {
        return invalid("Unknown stream field " + key);
      }
    }
    if ((raw && decoded) || (length && (!length->as_int() || *length->as_int() < 0))) {
      return invalid("Conflicting stream payloads or invalid raw_length");
    }
    // Snapshot any borrowed stream before another edit changes its indirect
    // length, source dictionary or object-stream owner.
    CosObject old;
    if (!fields || (!raw && !decoded)) {
      auto resolved = doc_.resolve_object(edit.ref);
      if (!resolved) {
        return resolved.error();
      }
      old = std::move(resolved.value());
    }
    const auto* prior = old.as_stream();
    CosDict dict;
    if (fields) {
      auto parsed = import_dict(*fields);
      if (!parsed) {
        return parsed.error();
      }
      dict = std::move(parsed.value());
    } else if (prior) {
      dict = prior->dict;
    } else {
      return invalid("A new stream needs a dictionary");
    }
    if (!raw && !decoded) {
      if (prior) {
        auto& copy = edit.payload.emplace().stream;
        copy = *prior;
        copy.dict = std::move(dict);
        return {};
      }
      if ((length && *length->as_int() != 0) ||
          (dict.contains("Length") && dict.get_int("Length") != 0)) {
        return invalid("Missing stream data, export with inline or decoded payloads");
      }
      edit.payload.emplace().stream.dict = std::move(dict);
      return {};
    }
    auto bytes = unbase64(decoded ? *decoded : *raw, doc_.limits());
    if (!bytes) {
      return bytes.error();
    }
    auto& payload = edit.payload.emplace();
    payload.stream.dict = std::move(dict);
    payload.stream.owned_data = std::move(bytes.value());
    payload.stream.raw_length = payload.stream.owned_data.size();
    payload.decoded = decoded != nullptr;
    return {};
  }

  Document& doc_;
  std::map<std::uint32_t, Edit> edits_;
};

Result<void> update_document_from_json(Document& doc, std::string_view json_text) {
  auto input = core::parse_json(json_text, doc.limits());
  if (!input) {
    return input.error();
  }
  // Document copies share immutable input and COS nodes. All replacements
  // allocate fresh nodes and the live document changes only at commit.
  Document staged = doc;
  auto status = JsonImporter(staged).apply(input.value(), false);
  if (!status) {
    return status.error();
  }
  doc = std::move(staged);
  return {};
}

Result<Document> create_document_from_json(std::string_view json_text, ParseOptions options,
                                           codec::CodecRegistry codecs) {
  auto input = core::parse_json(json_text, options.limits);
  if (!input) {
    return input.error();
  }
  auto doc = Document::create_empty(options, std::move(codecs));
  auto status = JsonImporter(doc).apply(input.value(), true, options.password);
  crypto::secure_zero(std::as_writable_bytes(std::span(options.password)));
  if (!status) {
    return status.error();
  }
  const auto report = Checker::check(doc);
  for (const auto& issue : report.issues) {
    if (issue.severity == CheckIssue::Severity::Error) {
      return Error{issue.code, 0, issue.message};
    }
  }
  return doc;
}

}  // namespace vellum::doc
