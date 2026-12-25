#include "vellum/doc/attachments.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <set>
#include <utility>

#include "doc_util.hpp"
#include "outline.hpp"
#include "utf8.hpp"
#include "vellum/doc/pages.hpp"
#include "xmp.hpp"

namespace vellum::doc {
namespace {

using cos::CosArray;
using cos::CosDict;
using cos::CosObject;
using cos::CosRef;
using detail::allocate;
using detail::append_utf8;
using detail::encode_text;
using detail::lookup;
using detail::optional_dict;
using detail::store_stream;
using detail::text_field;

Error invalid(std::string message) {
  return {ErrorCode::SyntaxError, 0, std::move(message)};
}

Error too_long() {
  return {ErrorCode::StringLimitExceeded, 0, "PDF text exceeds string byte limit"};
}

// ISO 32000 Annex D. PDFDocEncoding differs from Latin-1 in these ranges.
std::uint32_t pdf_codepoint(unsigned char byte) {
  constexpr char32_t accents[] = U"˘ˇˆ˙˝˛˚˜";
  constexpr char32_t symbols[] = U"\ufffd•†‡…—–ƒ⁄‹›−‰„“”‘’‚™ﬁﬂŁŒŠŸŽıłœšž\ufffd€";
  if (byte >= 0x18 && byte <= 0x1f) {
    return accents[byte - 0x18];
  }
  if (byte >= 0x7f && byte <= 0xa0) {
    return symbols[byte - 0x7f];
  }
  return byte == 0xad ? 0xfffdU : byte;
}

}  // namespace

Result<std::string> decode_text_string(std::string_view raw, std::size_t limit) {
  if (raw.size() > limit) {
    return too_long();
  }
  if (raw.starts_with("\xef\xbb\xbf")) {
    return std::string(raw.substr(3));
  }
  std::string result;
  const bool utf16 = raw.starts_with("\xfe\xff");
  if (utf16) {
    raw.remove_prefix(2);
    if (raw.size() % 2 != 0) {
      return invalid("Odd length UTF-16BE string");
    }
  }
  auto read_unit = [&]() -> std::uint32_t {
    const auto hi = static_cast<unsigned char>(raw[0]);
    const auto lo = static_cast<unsigned char>(raw[1]);
    raw.remove_prefix(2);
    return hi * 256U + lo;
  };
  while (!raw.empty()) {
    if (utf16) {
      auto cp = read_unit();
      if (cp >= 0xd800 && cp <= 0xdfff) {
        if (cp >= 0xdc00 || raw.empty()) {
          return invalid("Unpaired UTF-16BE surrogate");
        }
        const auto low = read_unit();
        if (low < 0xdc00 || low > 0xdfff) {
          return invalid("Invalid UTF-16BE surrogate pair");
        }
        cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
      }
      append_utf8(result, cp);
    } else {
      append_utf8(result, pdf_codepoint(static_cast<unsigned char>(raw.front())));
      raw.remove_prefix(1);
    }
    if (result.size() > limit) {
      return too_long();
    }
  }
  return result;
}

namespace detail {

// Write the shared ASCII subset literally and all other text as UTF-16BE with BOM.
Result<CosObject> encode_text(std::string_view text, std::size_t limit) {
  if (text.size() > limit) {
    return too_long();
  }
  if (std::ranges::all_of(text, [](char c) {
        const auto b = static_cast<unsigned char>(c);
        return b < 0x18 || (b >= 0x20 && b < 0x7f);
      })) {
    return CosObject::make_string(std::string(text));
  }
  std::string bytes = "\xfe\xff";
  auto emit = [&](std::uint32_t unit) {
    bytes += static_cast<char>(unit >> 8);
    bytes += static_cast<char>(unit & 255U);
  };
  while (!text.empty()) {
    auto scalar = next_scalar(text);
    if (!scalar) {
      return scalar.error();
    }
    auto cp = scalar.value();
    if (cp < 0x10000) {
      emit(cp);
    } else {
      cp -= 0x10000;
      emit(0xd800 + (cp >> 10));
      emit(0xdc00 + (cp & 0x3ff));
    }
    if (bytes.size() > limit) {
      return too_long();
    }
  }
  return CosObject::make_string(std::move(bytes), true);
}

Result<std::optional<std::string>> text_field(const Document& doc, const CosDict& dict,
                                              std::string_view key) {
  auto field = lookup(doc, dict, key);
  if (!field) {
    return field.error();
  }
  std::optional<std::string> result;
  if (const auto* string = field.value().as_string()) {
    auto text = decode_text_string(string->bytes, doc.limits().max_string_bytes);
    if (!text) {
      return text.error();
    }
    result = std::move(text.value());
  } else if (!field.value().is_null()) {
    return invalid("Expected PDF string in /" + std::string(key));
  }
  return result;
}

}  // namespace detail

namespace {

struct InfoField {
  const char* key;
  std::optional<std::string> DocumentMetadata::* member;
};

constexpr InfoField kInfoFields[] = {{"Title", &DocumentMetadata::title},
                                     {"Author", &DocumentMetadata::author},
                                     {"Subject", &DocumentMetadata::subject},
                                     {"Keywords", &DocumentMetadata::keywords},
                                     {"Creator", &DocumentMetadata::creator},
                                     {"Producer", &DocumentMetadata::producer},
                                     {"CreationDate", &DocumentMetadata::creation_date},
                                     {"ModDate", &DocumentMetadata::mod_date}};

bool standard_field(std::string_view key) {
  return key == "Trapped" ||
         std::ranges::any_of(kInfoFields, [key](const auto& field) { return key == field.key; });
}

bool valid_trapped(std::string_view value) {
  return value == "True" || value == "False" || value == "Unknown";
}

Error too_many_fields() {
  return {ErrorCode::ContainerLimitExceeded, 0, "Too many metadata fields"};
}

Result<CosDict> make_info(const Document& doc, const DocumentMetadata& metadata) {
  const auto& limits = doc.limits();
  if (metadata.custom.size() > limits.max_container_elements) {
    return too_many_fields();
  }
  CosDict info;
  for (const auto& field : kInfoFields) {
    if (const auto& value = metadata.*field.member) {
      auto encoded = encode_text(*value, limits.max_string_bytes);
      if (!encoded) {
        return encoded.error();
      }
      info.set(field.key, std::move(encoded.value()));
    }
  }
  if (metadata.trapped) {
    if (!valid_trapped(*metadata.trapped)) {
      return invalid("Invalid /Trapped value");
    }
    info.set("Trapped", CosObject::make_name(*metadata.trapped));
  }

  // Preserve private non-text entries, including indirect references. Build a
  // fresh dictionary so deleted strings disappear and custom rows retain order.
  auto old = optional_dict(doc, doc.trailer(), "Info");
  if (!old) {
    return old.error();
  }
  std::set<std::string_view> keys;
  for (const auto& entry : old.value().entries) {
    if (!standard_field(entry.key)) {
      auto resolved = doc.dereference(entry.value);
      if (!resolved) {
        return resolved.error();
      }
      if (!resolved.value().is_string() && !resolved.value().is_null()) {
        keys.insert(entry.key);
        info.entries.push_back(entry);
      }
    }
  }
  if (info.entries.size() > limits.max_container_elements - metadata.custom.size()) {
    return too_many_fields();
  }
  auto budget = limits.max_string_bytes;
  for (const auto& [key, text] : metadata.custom) {
    if (key.size() > budget) {
      return too_long();
    }
    if (key.empty() || key.find('\0') != key.npos || standard_field(key) ||
        !keys.insert(key).second) {
      return invalid("Invalid, reserved or duplicate custom property name");
    }
    budget -= key.size();
    auto encoded = encode_text(text, budget);
    if (!encoded) {
      return encoded.error();
    }
    budget -= std::max(encoded.value().as_string()->bytes.size(), text.size());
    info.entries.push_back({key, std::move(encoded.value())});
  }
  return info;
}

}  // namespace

Result<DocumentMetadata> detail::read_info(const Document& doc) {
  auto info = optional_dict(doc, doc.trailer(), "Info");
  if (!info) {
    return info.error();
  }
  if (info.value().entries.size() > doc.limits().max_container_elements) {
    return too_many_fields();
  }
  DocumentMetadata metadata;
  for (const auto& field : kInfoFields) {
    auto value = text_field(doc, info.value(), field.key);
    if (!value) {
      return value.error();
    }
    metadata.*field.member = std::move(value.value());
  }
  auto trapped = lookup(doc, info.value(), "Trapped");
  if (!trapped) {
    return trapped.error();
  }
  if (const auto* name = trapped.value().as_name(); name && valid_trapped(name->value)) {
    metadata.trapped = name->value;
  }
  auto budget = doc.limits().max_string_bytes;
  for (const auto& [key, object] : info.value().entries) {
    if (standard_field(key)) {
      continue;
    }
    auto resolved = doc.dereference(object);
    if (!resolved) {
      return resolved.error();
    }
    if (const auto* string = resolved.value().as_string()) {
      if (key.size() > budget) {
        return too_long();
      }
      budget -= key.size();
      auto text = decode_text_string(string->bytes, budget);
      if (!text) {
        return text.error();
      }
      budget -= std::max(string->bytes.size(), text.value().size());
      metadata.custom.emplace_back(key, std::move(text.value()));
    }
  }
  return metadata;
}

Result<DocumentMetadata> read_metadata(const Document& doc) {
  auto info = detail::read_info(doc);
  if (!info) {
    return info.error();
  }
  auto root = optional_dict(doc, doc.trailer(), "Root");
  if (!root) {
    return root.error();
  }
  auto language = text_field(doc, root.value(), "Lang");
  if (!language) {
    return language.error();
  }
  info.value().language = std::move(language.value());
  // A malformed optional packet should not make the PDF fields inaccessible.
  if (root.value().contains("Metadata")) {
    if (auto xml = read_xmp_metadata(doc); xml) {
      if (auto xmp = detail::parse_xmp(xml.value(), doc.limits())) {
        xmp->fill_missing(info.value());
      }
    }
  }
  return info;
}

Result<void> write_metadata(Document& doc, const DocumentMetadata& metadata, bool sync_xmp) {
  auto info = make_info(doc, metadata);
  if (!info) {
    return info.error();
  }
  auto root = optional_dict(doc, doc.trailer(), "Root");
  if (!root) {
    return root.error();
  }
  // The three destinations must change together, even if encoding or object
  // allocation fails after the first edit.
  Document staged = doc;
  auto object = CosObject::make_dict(std::move(info.value()));
  if (const auto* old = doc.trailer().get("Info"); old && old->as_ref()) {
    auto status = staged.replace_object(*old->as_ref(), std::move(object));
    if (!status) {
      return status.error();
    }
  } else {
    auto ref = allocate(staged, std::move(object));
    if (!ref) {
      return ref.error();
    }
    staged.set_trailer_entry("Info", CosObject(ref.value()));
  }
  const bool has_xmp = root.value().contains("Metadata");
  if (metadata.language || root.value().contains("Lang")) {
    if (metadata.language) {
      auto encoded = encode_text(*metadata.language, doc.limits().max_string_bytes);
      if (!encoded) {
        return encoded.error();
      }
      root.value().set("Lang", std::move(encoded.value()));
      if (root.value().entries.size() > doc.limits().max_container_elements) {
        return too_many_fields();
      }
    } else {
      detail::erase(root.value(), "Lang");
    }
    auto status = detail::replace_catalog(staged, std::move(root.value()));
    if (!status) {
      return status.error();
    }
  }
  if (sync_xmp && (has_xmp || metadata.create_xmp)) {
    auto xml = read_xmp_metadata(doc);
    if (!xml) {
      return xml.error();
    }
    auto packet = detail::sync_xmp_packet(xml.value(), metadata, doc.limits());
    if (!packet) {
      return packet.error();
    }
    auto status = write_xmp_metadata(staged, packet.value());
    if (!status) {
      return status.error();
    }
  }
  doc = std::move(staged);
  return {};
}

Result<std::string> read_xmp_metadata(const Document& doc) {
  auto root = detail::catalog(doc);
  if (!root) {
    return root.error();
  }
  auto metadata = lookup(doc, root.value(), "Metadata");
  if (!metadata) {
    return metadata.error();
  }
  if (metadata.value().is_null()) {
    return std::string{};
  }
  const auto* stream = metadata.value().as_stream();
  if (!stream) {
    return invalid("/Metadata must be a stream");
  }
  auto data = doc.decode_stream(*stream);
  if (!data) {
    return data.error();
  }
  if (data.value().empty()) {
    return std::string{};
  }
  return std::string(reinterpret_cast<const char*>(data.value().data()), data.value().size());
}

Result<void> write_xmp_metadata(Document& doc, std::string_view xml) {
  if (xml.size() > doc.limits().max_decompressed_bytes) {
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "XMP exceeds stream limit"};
  }
  auto root = detail::catalog(doc);
  if (!root) {
    return root.error();
  }
  CosDict metadata;
  const auto* previous = root.value().get("Metadata");
  std::optional<CosRef> stream_ref;
  if (previous && previous->is_ref()) {
    auto original = doc.resolve_object(*previous->as_ref());
    if (original && original.value().is_stream()) {
      metadata = original.value().as_stream()->dict;
      stream_ref = previous->as_ref();
    }
  }
  metadata.set("Type", CosObject::make_name("Metadata"));
  metadata.set("Subtype", CosObject::make_name("XML"));
  auto bytes = std::as_bytes(std::span(xml));
  if (stream_ref) {
    return doc.set_stream_data(*stream_ref, std::move(metadata), {bytes.begin(), bytes.end()},
                               false);
  }
  if (!previous && root.value().entries.size() >= doc.limits().max_container_elements) {
    return too_many_fields();
  }
  auto stream = store_stream(doc, std::move(metadata), {bytes.begin(), bytes.end()});
  if (!stream) {
    return stream.error();
  }
  root.value().set("Metadata", CosObject(stream.value()));
  return detail::replace_catalog(doc, std::move(root.value()));
}

namespace {

// PDF name trees are ordered by the original string bytes. Preserve those bytes
// and untouched values, including references, when rewriting EmbeddedFiles.
using NameMap = detail::DestinationCache::Index;

struct NameTree {
  CosDict catalog;
  CosDict names;
  NameMap entries;
  std::size_t remaining_key_bytes;

  static Result<NameTree> read(const Document& doc, std::string_view key);
  Result<void> save_files(Document& doc);
};

Result<NameTree> NameTree::read(const Document& doc, std::string_view key) {
  auto root = detail::catalog(doc);
  if (!root) {
    return root.error();
  }
  auto names_dict = optional_dict(doc, root.value(), "Names");
  if (!names_dict) {
    return names_dict.error();
  }
  NameTree tree{
      std::move(root.value()), std::move(names_dict.value()), {}, doc.limits().max_string_bytes};
  const auto* start = tree.names.get(key);
  if (!start) {
    return tree;
  }

  // Resolved objects share immutable dictionary storage for this traversal.
  // This catches cycles through direct children and chains of indirect refs.
  std::set<const CosDict*> visited;
  auto walk = [&](auto&& self, const CosObject& node, std::size_t depth) -> Result<void> {
    if (depth > doc.limits().max_nesting_depth) {
      return Error{ErrorCode::NestingDepthExceeded, 0, "Name tree depth exceeded"};
    }
    auto object = doc.dereference(node);
    if (!object) {
      return object.error();
    }
    const auto* dict = object.value().as_dict();
    if (!dict) {
      return invalid("Invalid name tree node");
    }
    if (!visited.insert(dict).second) {
      return Error{ErrorCode::CycleDetected, 0, "Repeated node in name tree"};
    }
    if (visited.size() > doc.limits().max_object_count) {
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Name tree node limit exceeded"};
    }
    auto pairs = lookup(doc, *dict, "Names");
    if (!pairs) {
      return pairs.error();
    }
    if (!pairs.value().is_null()) {
      const auto* array = pairs.value().as_array();
      if (!array || array->elements.size() % 2 != 0) {
        return invalid("Expected alternating name tree keys and values");
      }
      const auto& items = array->elements;
      if (items.size() > doc.limits().max_container_elements ||
          items.size() / 2 > doc.limits().max_object_count - tree.entries.size()) {
        return Error{ErrorCode::ContainerLimitExceeded, 0, "Name tree entry limit exceeded"};
      }
      for (std::size_t i = 0; i < items.size(); i += 2) {
        auto name = doc.dereference(items[i]);
        if (!name) {
          return name.error();
        }
        const auto* string = name.value().as_string();
        if (!string) {
          return invalid("Expected string name tree key");
        }
        if (string->bytes.size() > tree.remaining_key_bytes) {
          return too_long();
        }
        tree.remaining_key_bytes -= string->bytes.size();
        if (!tree.entries.emplace(string->bytes, items[i + 1]).second) {
          return invalid("Duplicate name tree key");
        }
      }
    }
    auto kids = lookup(doc, *dict, "Kids");
    if (!kids) {
      return kids.error();
    }
    if (!kids.value().is_null()) {
      const auto* array = kids.value().as_array();
      if (!array) {
        return invalid("Expected name tree /Kids array");
      }
      if (array->elements.size() > doc.limits().max_container_elements) {
        return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many name tree children"};
      }
      for (const auto& kid : array->elements) {
        auto status = self(self, kid, depth + 1);
        if (!status) {
          return status.error();
        }
      }
    }
    return {};
  };
  auto status = walk(walk, *start, 0);
  if (!status) {
    return status.error();
  }
  return tree;
}

Result<void> NameTree::save_files(Document& doc) {
  if (entries.empty()) {
    detail::erase(names, "EmbeddedFiles");
  } else {
    if (entries.size() > doc.limits().max_container_elements / 2) {
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many embedded files"};
    }
    CosArray pairs;
    for (auto& [name, value] : entries) {
      pairs.elements.push_back(CosObject::make_string(name));
      pairs.elements.push_back(std::move(value));
    }
    CosDict leaf;
    leaf.set("Names", CosObject::make_array(std::move(pairs)));
    names.set("EmbeddedFiles", CosObject::make_dict(std::move(leaf)));
  }
  if (names.entries.empty()) {
    detail::erase(catalog, "Names");
  } else {
    catalog.set("Names", CosObject::make_dict(std::move(names)));
  }
  return detail::replace_catalog(doc, std::move(catalog));
}

Result<NameMap::iterator> find_file(NameMap& files, std::string_view key, std::size_t limit) {
  for (auto it = files.begin(); it != files.end(); ++it) {
    auto text = decode_text_string(it->first, limit);
    if (!text) {
      return text.error();
    }
    if (text.value() == key) {
      return it;
    }
  }
  return files.end();
}

struct File {
  CosObject spec;
  CosRef stream_ref;
  CosObject stream;
};

Result<File> load_file(const Document& doc, const CosObject& entry) {
  auto spec = doc.dereference(entry);
  if (!spec) {
    return spec.error();
  }
  const auto* dict = spec.value().as_dict();
  if (!dict) {
    return invalid("Invalid embedded file specification");
  }
  auto ef = optional_dict(doc, *dict, "EF");
  if (!ef) {
    return ef.error();
  }
  const auto* ref = ef.value().get("UF");
  if (!ref) {
    ref = ef.value().get("F");
  }
  if (!ref || !ref->is_ref()) {
    return invalid("Missing embedded file stream reference");
  }
  auto stream = doc.dereference(*ref);
  if (!stream) {
    return stream.error();
  }
  if (!stream.value().is_stream()) {
    return invalid("Invalid embedded file stream");
  }
  return File{std::move(spec.value()), *ref->as_ref(), std::move(stream.value())};
}

}  // namespace

Result<std::vector<AttachmentInfo>> list_attachments(const Document& doc) {
  auto files = NameTree::read(doc, "EmbeddedFiles");
  if (!files) {
    return files.error();
  }
  std::vector<AttachmentInfo> result;
  auto budget = doc.limits().max_string_bytes;
  auto decode_budget = doc.limits().max_decompressed_bytes;
  std::map<const cos::CosStream*, std::size_t> decoded_sizes;
  for (const auto& [name, entry] : files.value().entries) {
    auto key = decode_text_string(name, budget);
    if (!key) {
      return key.error();
    }
    auto file = load_file(doc, entry);
    if (!file) {
      return file.error();
    }
    const auto& spec = *file.value().spec.as_dict();
    const auto& stream = *file.value().stream.as_stream();
    auto filename = text_field(doc, spec, spec.contains("UF") ? "UF" : "F");
    auto description = text_field(doc, spec, "Desc");
    auto type = lookup(doc, stream.dict, "Subtype");
    auto params = optional_dict(doc, stream.dict, "Params");
    if (!filename || !description) {
      return !filename ? filename.error() : description.error();
    }
    if (!type || !params) {
      return !type ? type.error() : params.error();
    }
    auto size = lookup(doc, params.value(), "Size");
    if (!size) {
      return size.error();
    }
    AttachmentInfo info;
    info.key = std::move(key.value());
    info.filespec_ref = entry.as_ref().value_or(CosRef{});
    info.stream_ref = file.value().stream_ref;
    info.filename = filename.value() ? std::move(*filename.value()) : info.key;
    info.description = std::move(description.value());
    if (const auto* mime = type.value().as_name()) {
      info.mime_type = mime->value;
    }
    if (auto n = size.value().as_int(); n && std::in_range<std::size_t>(*n)) {
      info.size = static_cast<std::size_t>(*n);
    } else if (!stream.dict.contains("Filter")) {
      auto raw = doc.raw_stream_data(stream);
      if (!raw) {
        return raw.error();
      }
      info.size = raw.value().size();
    } else {
      // /Params is optional. Count decoded bytes just once per distinct
      // filtered stream, even if multiple name tree keys share it.
      auto [it, inserted] = decoded_sizes.try_emplace(&stream, 0);
      if (inserted) {
        auto decoded = doc.decode_stream(stream);
        if (!decoded) {
          if (decoded.error().code != ErrorCode::UnsupportedCodec) {
            return decoded.error();
          }
        } else {
          if (decoded.value().size() > decode_budget) {
            return Error{ErrorCode::DecompressionLimitExceeded, 0,
                         "Embedded file size discovery exceeds stream budget"};
          }
          it->second = decoded.value().size();
          decode_budget -= it->second;
        }
      }
      info.size = it->second;
    }
    for (auto length :
         {info.key.size(), info.filename.size(), info.description ? info.description->size() : 0,
          info.mime_type ? info.mime_type->size() : 0}) {
      if (length > budget) {
        return too_long();
      }
      budget -= length;
    }
    result.push_back(std::move(info));
  }
  return result;
}

Result<std::vector<std::byte>> read_attachment(const Document& doc, std::string_view key) {
  auto files = NameTree::read(doc, "EmbeddedFiles");
  if (!files) {
    return files.error();
  }
  auto& entries = files.value().entries;
  auto match = find_file(entries, key, doc.limits().max_string_bytes);
  if (!match) {
    return match.error();
  }
  if (match.value() == entries.end()) {
    return Error{ErrorCode::NotFound, 0, "Attachment not found"};
  }
  auto file = load_file(doc, match.value()->second);
  if (!file) {
    return file.error();
  }
  return doc.decode_stream(*file.value().stream.as_stream());
}

Result<void> add_attachment(Document& doc, std::string key, std::string filename,
                            std::span<const std::byte> data, std::string_view mime_type,
                            std::string_view description) {
  if (key.empty() || filename.empty()) {
    return invalid("An attachment needs a key and a filename");
  }
  if (data.size() > doc.limits().max_decompressed_bytes ||
      !std::in_range<std::int64_t>(data.size())) {
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "Attachment exceeds stream limit"};
  }
  const auto limit = doc.limits().max_string_bytes;
  if (mime_type.size() > limit) {
    return too_long();
  }
  auto name = encode_text(key, limit);
  auto label = encode_text(filename, limit);
  auto desc = encode_text(description, limit);
  if (!name || !label || !desc) {
    return !name ? name.error() : !label ? label.error() : desc.error();
  }
  auto files = NameTree::read(doc, "EmbeddedFiles");
  if (!files) {
    return files.error();
  }
  auto& entries = files.value().entries;
  auto match = find_file(entries, key, limit);
  if (!match) {
    return match.error();
  }
  if (match.value() != entries.end()) {
    files.value().remaining_key_bytes += match.value()->first.size();
    entries.erase(match.value());
  }
  // Compare the actual serialized key against the same aggregate budget
  // used when reading the name tree, before allocating either new object.
  if (name.value().as_string()->bytes.size() > files.value().remaining_key_bytes) {
    return too_long();
  }
  if (entries.size() >= doc.limits().max_container_elements / 2) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many embedded files"};
  }

  auto filter = CosObject::make_name("FlateDecode");
  auto encoded = doc.codecs().encode_pipeline(data, filter);
  if (!encoded) {
    return encoded.error();
  }
  CosDict params;
  params.set("Size", CosObject::make_int(static_cast<std::int64_t>(data.size())));
  CosDict stream;
  stream.set("Type", CosObject::make_name("EmbeddedFile"));
  stream.set("Filter", std::move(filter));
  stream.set("Params", CosObject::make_dict(std::move(params)));
  if (!mime_type.empty()) {
    stream.set("Subtype", CosObject::make_name(std::string(mime_type)));
  }
  auto ref = store_stream(doc, std::move(stream), std::move(encoded.value()));
  if (!ref) {
    return ref.error();
  }
  CosDict ef;
  ef.set("F", CosObject(ref.value()));
  ef.set("UF", CosObject(ref.value()));
  CosDict spec;
  spec.set("Type", CosObject::make_name("Filespec"));
  spec.set("F", label.value());
  spec.set("UF", std::move(label.value()));
  spec.set("EF", CosObject::make_dict(std::move(ef)));
  if (!description.empty()) {
    spec.set("Desc", std::move(desc.value()));
  }
  auto spec_ref = allocate(doc, CosObject::make_dict(std::move(spec)));
  if (!spec_ref) {
    (void)doc.delete_object(ref.value());
    return spec_ref.error();
  }
  entries.emplace(name.value().as_string()->bytes, CosObject(spec_ref.value()));
  return files.value().save_files(doc);
}

Result<bool> remove_attachment(Document& doc, std::string_view key) {
  auto files = NameTree::read(doc, "EmbeddedFiles");
  if (!files) {
    return files.error();
  }
  auto& entries = files.value().entries;
  auto match = find_file(entries, key, doc.limits().max_string_bytes);
  if (!match) {
    return match.error();
  }
  if (match.value() == entries.end()) {
    return false;
  }
  entries.erase(match.value());
  auto saved = files.value().save_files(doc);
  if (!saved) {
    return saved.error();
  }
  return true;
}

namespace {

// PDF operand order is shared by local links and outlines. In particular
// /FitR specifies the bottom edge *before* the top edge.
struct DestinationFormat {
  FitMode mode;
  const char* name;
  std::array<std::optional<double> Destination::*, 4> operands;
};

constexpr DestinationFormat kDestinations[] = {
    {FitMode::Fit, "Fit", {}},
    {FitMode::XYZ, "XYZ", {&Destination::left, &Destination::top, &Destination::zoom}},
    {FitMode::FitH, "FitH", {&Destination::top}},
    {FitMode::FitV, "FitV", {&Destination::left}},
    {FitMode::FitR,
     "FitR",
     {&Destination::left, &Destination::bottom, &Destination::right, &Destination::top}},
    {FitMode::FitB, "FitB", {}},
    {FitMode::FitBH, "FitBH", {&Destination::top}},
    {FitMode::FitBV, "FitBV", {&Destination::left}},
};

bool valid_rectangle(const Destination& dest) {
  return dest.left && dest.right && dest.bottom && dest.top && *dest.left < *dest.right &&
         *dest.bottom < *dest.top;
}

Result<CosObject> named_destination(const Document& doc, const CosObject& key,
                                    detail::DestinationCache& cache) {
  const auto* name = key.as_name();
  auto& index = name ? cache.legacy : cache.names;
  if (!index) {
    if (name) {
      auto root = detail::catalog(doc);
      if (!root) {
        return root.error();
      }
      auto legacy = optional_dict(doc, root.value(), "Dests");
      if (!legacy) {
        return legacy.error();
      }
      index.emplace();
      for (auto& entry : legacy.value().entries) {
        index->insert_or_assign(std::move(entry.key), std::move(entry.value));
      }
    } else {
      auto dests = NameTree::read(doc, "Dests");
      if (!dests) {
        return dests.error();
      }
      index = std::move(dests.value().entries);
    }
  }
  auto it = index->find(name ? name->value : key.as_string()->bytes);
  if (it == index->end()) {
    return CosObject{};
  }
  auto target = doc.dereference(it->second);
  if (!target) {
    return target.error();
  }
  if (const auto* dict = target.value().as_dict()) {
    return lookup(doc, *dict, "D");
  }
  return target;
}

}  // namespace

Result<CosObject> detail::outline_destination(const Document& doc, const CosDict& item,
                                              DestinationCache* cache) {
  auto dest = lookup(doc, item, "Dest");
  if (!dest) {
    return dest.error();
  }
  if (dest.value().is_null()) {
    auto action = optional_dict(doc, item, "A");
    if (!action) {
      return action.error();
    }
    auto type = lookup(doc, action.value(), "S");
    if (!type) {
      return type.error();
    }
    if (!type.value().is_name() || type.value().as_name()->value != "GoTo") {
      return CosObject{};
    }
    dest = lookup(doc, action.value(), "D");
    if (!dest) {
      return dest.error();
    }
  }
  if (dest.value().is_name() || dest.value().is_string()) {
    DestinationCache local;
    dest = named_destination(doc, dest.value(), cache ? *cache : local);
    if (!dest) {
      return dest.error();
    }
  }
  if (!dest.value().is_array()) {
    return CosObject{};
  }
  return dest;
}

Result<std::optional<Destination>> detail::DestinationCache::read(const Document& doc,
                                                                  const CosDict& item,
                                                                  std::span<const PageInfo> pages) {
  auto object = outline_destination(doc, item, this);
  if (!object) {
    return object.error();
  }
  const auto* array = object.value().as_array();
  if (!array || array->elements.empty()) {
    return std::optional<Destination>{};
  }
  if (indices.empty()) {
    // Annotation inspection already walked the page tree. Outlines need a
    // page index only when a local destination is encountered.
    auto index_pages = [&](std::span<const PageInfo> list) {
      for (const auto& page : list) {
        indices.emplace(page.ref, page.index);
      }
    };
    if (pages.empty()) {
      auto list = list_pages(doc);
      if (!list) {
        return list.error();
      }
      index_pages(list.value());
    } else {
      index_pages(pages);
    }
  }

  const auto& values = array->elements;
  Destination dest;
  if (const auto ref = values.front().as_ref()) {
    const auto it = indices.find(*ref);
    if (it == indices.end()) {
      return std::optional<Destination>{};
    }
    dest.page = it->second;
  } else if (auto n = values.front().as_int(); n && *n >= 0 && std::cmp_less(*n, indices.size())) {
    dest.page = static_cast<std::size_t>(*n);
  } else {
    return std::optional<Destination>{};
  }

  // Retain the page-only target even for an unrecognized view or a damaged
  // rectangle. Missing and null /XYZ operands must remain distinguishable from 0.
  if (values.size() > 1) {
    auto mode = doc.dereference(values[1]);
    if (!mode) {
      return mode.error();
    }
    const auto* name = mode.value().as_name();
    for (const auto& format : kDestinations) {
      if (!name || name->value != format.name) {
        continue;
      }
      dest.mode = format.mode;
      std::size_t i = 2;
      for (auto member : format.operands) {
        if (!member || i == values.size()) {
          break;
        }
        auto value = doc.dereference(values[i++]);
        if (!value) {
          return value.error();
        }
        if (auto number = value.value().as_number(); number && std::isfinite(*number)) {
          dest.*member = *number;
        }
      }
      break;
    }
  }
  if (dest.mode == FitMode::FitR && !valid_rectangle(dest)) {
    dest = Destination{.page = dest.page};
  }
  return std::optional{dest};
}

Result<CosObject> detail::destination_array(const Destination& dest,
                                            std::span<const PageInfo> pages) {
  if (dest.page >= pages.size()) {
    return Error{ErrorCode::NotFound, 0, "Page index out of range"};
  }
  const auto format = std::ranges::find(kDestinations, dest.mode, &DestinationFormat::mode);
  if (format == std::end(kDestinations) || (dest.mode == FitMode::FitR && !valid_rectangle(dest)) ||
      (dest.mode == FitMode::XYZ && dest.zoom && *dest.zoom < 0)) {
    return invalid("Invalid link destination");
  }
  CosArray array{{CosObject(pages[dest.page].ref), CosObject::make_name(format->name)}};
  for (auto member : format->operands) {
    if (!member) {
      break;
    }
    const auto& value = dest.*member;
    if (value && !std::isfinite(*value)) {
      return invalid("Invalid link destination");
    }
    array.elements.push_back(value ? CosObject::make_real(*value) : CosObject{});
  }
  return CosObject::make_array(std::move(array));
}

Result<std::vector<OutlineItem>> read_outlines(const Document& doc) {
  auto root = detail::catalog(doc);
  if (!root) {
    return root.error();
  }
  auto outlines = optional_dict(doc, root.value(), "Outlines");
  if (!outlines) {
    return outlines.error();
  }
  if (!outlines.value().contains("First")) {
    return std::vector<OutlineItem>{};
  }

  std::set<const CosDict*> visited;
  detail::DestinationCache destinations;
  auto budget = doc.limits().max_string_bytes;
  auto read_level = [&](auto&& self, const CosDict& parent,
                        std::size_t depth) -> Result<std::vector<OutlineItem>> {
    if (depth > doc.limits().max_nesting_depth) {
      return Error{ErrorCode::NestingDepthExceeded, 0, "Outline depth exceeded"};
    }
    std::vector<OutlineItem> items;
    auto current = lookup(doc, parent, "First");
    // Sibling chains can be very long. Only descend recursively into children.
    while (true) {
      if (!current) {
        return current.error();
      }
      if (current.value().is_null()) {
        return items;
      }
      const auto* dict = current.value().as_dict();
      if (!dict) {
        return invalid("Invalid outline item");
      }
      if (!visited.insert(dict).second) {
        return Error{ErrorCode::CycleDetected, 0, "Repeated outline /First or /Next node"};
      }
      if (visited.size() > doc.limits().max_object_count ||
          items.size() >= doc.limits().max_container_elements) {
        return Error{ErrorCode::ContainerLimitExceeded, 0, "Outline item limit exceeded"};
      }
      OutlineItem item;
      auto title = text_field(doc, *dict, "Title");
      if (!title) {
        return title.error();
      }
      if (title.value()) {
        if (title.value()->size() > budget) {
          return too_long();
        }
        budget -= title.value()->size();
        item.title = std::move(*title.value());
      }
      auto dest = destinations.read(doc, *dict);
      if (!dest) {
        return dest.error();
      }
      item.destination = dest.value();
      if (item.destination) {
        item.target_page = item.destination->page;
      }
      if (dict->contains("First")) {
        auto children = self(self, *dict, depth + 1);
        if (!children) {
          return children.error();
        }
        item.children = std::move(children.value());
      }
      items.push_back(std::move(item));
      current = lookup(doc, *dict, "Next");
    }
  };
  return read_level(read_level, outlines.value(), 0);
}

}  // namespace vellum::doc
