#include "vellum/doc/document.hpp"

#include <algorithm>
#include <set>
#include <string>
#include <unordered_set>
#include <utility>

#include "object_crypto.hpp"

namespace vellum::doc {

Result<Document> Document::open(std::span<const std::byte> data, ParseOptions options,
                                codec::CodecRegistry codecs) {
  auto header = cos::Parser::parse_header(data, options.mode);
  if (!header) {
    return header.error();
  }

  Document document(data, options, std::move(codecs));
  document.summary_.header = header.value();
  document.summary_.file_size = data.size();
  auto loaded = document.load_xref();
  if (!loaded) {
    return loaded.error();
  }
  auto authenticated = document.authenticate(options.password);
  crypto::secure_zero(std::as_writable_bytes(std::span(options.password)));
  if (!authenticated) {
    return authenticated.error();
  }
  return document;
}

Result<void> Document::authenticate(std::string_view password) {
  const auto* encrypt = trailer().get("Encrypt");
  if (!encrypt) {
    return {};
  }
  encrypt_ref_ = encrypt->as_ref();
  if (encrypt_ref_) {
    const auto* entry = live_entry(*encrypt_ref_);
    if (!entry || entry->type != XRefEntryType::InUse) {
      return Error{ErrorCode::SyntaxError, 0, "Invalid or compressed /Encrypt reference"};
    }
  }
  // XRef, the first file identifier and the encryption dictionary are read in
  // the clear. Install the handler only after verifying the password.
  auto object = encrypt_ref_ ? resolve_object(*encrypt_ref_) : Result<cos::CosObject>(*encrypt);
  if (!object) {
    return object.error();
  }
  const auto* dict = object.value().as_dict();
  if (!dict) {
    return Error{ErrorCode::SyntaxError, 0, "/Encrypt must be a dictionary"};
  }
  if (const auto* id = trailer().get("ID")) {
    original_id_ = *id;
  }
  const auto* id = detail::first_id(&original_id_);
  auto handler = StandardSecurityHandler::authenticate(
      *dict, id ? std::string_view(id->bytes) : std::string_view{}, password);
  if (!handler) {
    return handler.error();
  }
  security_ = std::make_shared<const StandardSecurityHandler>(std::move(handler.value()));
  return {};
}

Result<Document> Document::open_copy(std::vector<std::byte> data, ParseOptions options,
                                     codec::CodecRegistry codecs) {
  auto bytes = std::make_shared<const std::vector<std::byte>>(std::move(data));
  auto document = open(*bytes, std::move(options), std::move(codecs));
  if (document) {
    document.value().backing_ = std::move(bytes);
  }
  return document;
}

Document Document::create_empty(ParseOptions options, codec::CodecRegistry codecs) {
  Document document({}, options, std::move(codecs));
  document.summary_.header = {1, 4, 0};
  document.xref_.entries.emplace(0, XRefEntry{XRefEntryType::Free, 0, 65535});
  document.xref_.trailer.set("Size", cos::CosObject::make_int(1));
  return document;
}

std::vector<std::uint32_t> Document::object_numbers() const {
  std::vector<std::uint32_t> numbers;
  for (const auto& [number, entry] : xref_.entries) {
    if (entry.type != XRefEntryType::Free) {
      numbers.push_back(number);
    }
  }
  std::ranges::sort(numbers);
  return numbers;
}

const XRefEntry* Document::live_entry(cos::CosRef ref) const noexcept {
  const auto it = xref_.entries.find(ref.obj_num);
  if (ref.obj_num == 0 || it == xref_.entries.end() || it->second.type == XRefEntryType::Free) {
    return nullptr;
  }
  const auto& entry = it->second;
  const auto generation = entry.type == XRefEntryType::Compressed ? 0U : entry.field2;
  return ref.gen_num == generation ? &entry : nullptr;
}

void Document::mark_dirty(std::uint32_t number) {
  dirty_.insert(number);
  // Cached stream slices and decoded members may depend on an edited /Length,
  // filter parameter, or object stream via a chain of indirect references.
  objects_.clear();
  object_streams_.clear();
}

cos::CosRef Document::alloc_object(cos::CosObject value) {
  if (next_object_number_ == 0) {
    // Recovered files may have no /Size or an understated one. Include free
    // entries so that a stale reference cannot bind to a new object.
    next_object_number_ = 1;
    for (const auto& [number, entry] : xref_.entries) {
      next_object_number_ = std::max(next_object_number_, std::uint64_t{number} + 1);
    }
  }
  const auto size = trailer().get_int("Size");
  if (size && std::cmp_greater(*size, next_object_number_)) {
    next_object_number_ = static_cast<std::uint64_t>(*size);
  }
  if (!std::in_range<std::uint32_t>(next_object_number_) ||
      next_object_number_ >= limits().max_object_count) {
    diagnostics_.push_back({0, "Cannot allocate another PDF object within object number limits"});
    return {};
  }
  const auto number = static_cast<std::uint32_t>(next_object_number_++);
  xref_.entries.emplace(number, XRefEntry{XRefEntryType::InUse, 0, 0});
  modified_.emplace(number, std::move(value));
  mark_dirty(number);
  set_trailer_entry("Size",
                    cos::CosObject::make_int(static_cast<std::int64_t>(next_object_number_)));
  return {number, 0};
}

Result<void> Document::replace_object(cos::CosRef ref, cos::CosObject value) {
  if (!live_entry(ref)) {
    return Error{ErrorCode::NotFound, 0, "Cannot replace missing, free, or stale object"};
  }
  modified_.insert_or_assign(ref.obj_num, std::move(value));
  mark_dirty(ref.obj_num);
  return {};
}

Result<void> Document::delete_object(cos::CosRef ref) {
  if (!live_entry(ref)) {
    return Error{ErrorCode::NotFound, 0, "Cannot delete missing, free, or stale object"};
  }
  const auto generation = std::min(ref.gen_num + 1U, 65535U);
  xref_.entries[ref.obj_num] = {XRefEntryType::Free, 0, generation};
  modified_.erase(ref.obj_num);
  deleted_.insert(ref.obj_num);
  mark_dirty(ref.obj_num);
  return {};
}

void Document::set_trailer_entry(std::string key, cos::CosObject value) {
  xref_.trailer.set(std::move(key), std::move(value));
  trailer_dirty_ = true;
}

Result<void> Document::set_stream_data(cos::CosRef ref, cos::CosDict dict,
                                       std::vector<std::byte> data, bool is_encoded) {
  if (!std::in_range<std::int64_t>(data.size())) {
    return Error{ErrorCode::InvalidStreamLength, 0, "Stream length exceeds PDF integer range"};
  }
  // The replacement lives in the PDF, superseding external data and stale decoded lengths.
  std::erase_if(dict.entries, [is_encoded](const auto& field) {
    const auto& key = field.key;
    return key == "F" || key == "FFilter" || key == "FDecodeParms" || key == "DL" ||
           (!is_encoded && (key == "Filter" || key == "DecodeParms"));
  });
  dict.set("Length", cos::CosObject::make_int(static_cast<std::int64_t>(data.size())));
  return replace_object(
      ref, cos::CosObject::make_stream({std::move(dict), 0, data.size(), std::move(data)}));
}

// Each public call starts one traversal. Recursive /Length, filter and object-stream
// lookups share its active path, while only completed objects survive the call.
class Document::Resolver {
public:
  explicit Resolver(const Document& document) : doc_(document) {}

  Result<cos::CosObject> resolve(cos::CosRef ref);
  Result<cos::CosObject> dereference(cos::CosObject object);
  Result<std::vector<std::byte>> decode(const cos::CosStream& stream,
                                        codec::ImageInfo* image = nullptr);
  Result<std::vector<std::byte>> apply_filters(const cos::CosDict& dict,
                                               std::span<const std::byte> bytes, bool encode,
                                               std::size_t offset = 0,
                                               codec::ImageInfo* image = nullptr);
  Result<const ObjectStream*> object_stream(cos::CosRef ref);

private:
  Result<cos::CosObject> read_indirect(cos::CosRef ref, std::uint64_t offset);
  Result<cos::CosObject> read_compressed(cos::CosRef ref, XRefEntry entry);
  Result<ObjectStream> parse_members(const cos::CosStream& stream);
  Result<cos::CosObject> filter_value(const cos::CosObject& value, bool parameters,
                                      const cos::CosObject* filters = nullptr);
  Result<cos::CosObject> jbig2_globals(const cos::CosObject& value);

  const Document& doc_;
  std::unordered_set<std::uint32_t> active_objects_;
  std::unordered_set<std::uint32_t> active_streams_;
  std::unordered_set<const cos::CosStream*> active_globals_;
  std::size_t globals_bytes_ = 0;
};

Result<cos::CosObject> Document::Resolver::resolve(cos::CosRef ref) {
  const auto* entry = doc_.live_entry(ref);
  if (!entry) {
    return cos::CosObject::make_null();
  }
  if (const auto edit = doc_.modified_.find(ref.obj_num); edit != doc_.modified_.end()) {
    return edit->second;
  }
  if (const auto cached = doc_.objects_.find(ref.obj_num); cached != doc_.objects_.end()) {
    return cached->second;
  }
  if (active_objects_.contains(ref.obj_num)) {
    return Error{ErrorCode::CycleDetected, 0,
                 "Circular object dependency at object " + std::to_string(ref.obj_num)};
  }
  if (active_objects_.size() > doc_.options_.limits.max_indirect_hops) {
    return Error{ErrorCode::NestingDepthExceeded, 0, "Too many nested object dependencies"};
  }

  active_objects_.insert(ref.obj_num);
  const bool compressed = entry->type == XRefEntryType::Compressed;
  auto object = compressed ? read_compressed(ref, *entry) : read_indirect(ref, entry->field1);
  active_objects_.erase(ref.obj_num);
  if (object && !compressed) {
    doc_.objects_.emplace(ref.obj_num, object.value());
  }
  return object;
}

Result<cos::CosObject> Document::Resolver::dereference(cos::CosObject object) {
  std::set<cos::CosRef> visited;
  while (const auto ref = object.as_ref()) {
    if (!visited.insert(*ref).second) {
      return Error{ErrorCode::CycleDetected, 0, "Circular chain of indirect references"};
    }
    if (visited.size() > doc_.options_.limits.max_indirect_hops) {
      return Error{ErrorCode::NestingDepthExceeded, 0, "Indirect reference hop limit exceeded"};
    }
    auto resolved = resolve(*ref);
    if (!resolved) {
      return resolved.error();
    }
    object = std::move(resolved.value());
  }
  return object;
}

Result<cos::CosObject> Document::Resolver::read_indirect(cos::CosRef ref, std::uint64_t offset) {
  if (offset >= doc_.data_.size()) {
    return Error{ErrorCode::SyntaxError, doc_.data_.size(), "Object offset outside file"};
  }
  const auto start = static_cast<std::size_t>(offset);
  if (start > 0 && cos::is_pdf_regular(std::to_integer<std::uint8_t>(doc_.data_[start - 1]))) {
    return Error{ErrorCode::SyntaxError, start, "Object offset inside a token"};
  }
  cos::Parser parser(ByteReader(doc_.data_, start), doc_.options_, &doc_.diagnostics_);
  auto result =
      parser.parse_indirect_object([this, start](cos::CosRef length) -> Result<std::int64_t> {
        auto value = dereference(cos::CosObject::make_ref(length.obj_num, length.gen_num));
        if (!value) {
          return value.error();
        }
        if (const auto size = value.value().as_int()) {
          return *size;
        }
        return Error{ErrorCode::InvalidStreamLength, start,
                     "Indirect /Length must resolve to an integer"};
      });
  if (!result) {
    return result.error();
  }
  if (result.value().ref != ref || result.value().byte_offset != start) {
    return Error{ErrorCode::SyntaxError, start, "XRef entry does not match object header"};
  }
  auto value = std::move(result.value().value);
  // Compressed members never pass through this path. Their container has
  // already been decrypted as one stream before parse_members runs.
  if (!doc_.security_ || doc_.encrypt_ref_ == ref) {
    return value;
  }
  if (const auto* stream = value.as_stream()) {
    if (stream->dict.get_name("Type") == "XRef") {
      return value;
    }
    auto copy = *stream;
    copy.source_ref = ref;
    auto status = detail::crypt_strings(copy.dict, ref, *doc_.security_);
    if (!status) {
      return status.error();
    }
    if (const auto* filter = copy.dict.get("Filter")) {
      auto filters = filter_value(*filter, false);
      if (!filters) {
        return filters.error();
      }
      if (detail::starts_with_crypt(filters.value())) {
        copy.dict.set("Filter", std::move(filters.value()));
        if (const auto* params = copy.dict.get("DecodeParms")) {
          auto parms = filter_value(*params, true);
          if (!parms) {
            return parms.error();
          }
          copy.dict.set("DecodeParms", std::move(parms.value()));
        }
      }
    }
    auto method = detail::stream_cipher(copy.dict, *doc_.security_);
    if (!method) {
      return method.error();
    }
    doc_.stream_sources_.try_emplace(StreamKey{ref, copy.raw_offset, copy.raw_length},
                                     StreamSource{method.value()});
    return cos::CosObject::make_stream(std::move(copy));
  }
  auto status = detail::crypt_strings(value, ref, *doc_.security_);
  if (!status) {
    return status.error();
  }
  return value;
}

Result<cos::CosObject> Document::Resolver::read_compressed(cos::CosRef ref, XRefEntry entry) {
  if (!std::in_range<std::uint32_t>(entry.field1)) {
    return Error{ErrorCode::SyntaxError, 0, "Object stream number out of range"};
  }
  const auto number = static_cast<std::uint32_t>(entry.field1);
  const auto owner = doc_.xref_.entries.find(number);
  if (owner == doc_.xref_.entries.end() || owner->second.type != XRefEntryType::InUse) {
    return Error{ErrorCode::SyntaxError, 0, "Object stream must have an in-use XRef entry"};
  }
  auto members = object_stream({number, static_cast<std::uint16_t>(owner->second.field2)});
  if (!members) {
    return members.error();
  }
  const auto index = entry.field2;
  if (index >= members.value()->size() || (*members.value())[index].first != ref.obj_num) {
    return Error{ErrorCode::SyntaxError, 0, "XRef index disagrees with object stream header"};
  }
  return (*members.value())[index].second;
}

Result<const Document::ObjectStream*> Document::Resolver::object_stream(cos::CosRef ref) {
  const auto entry = doc_.xref_.entries.find(ref.obj_num);
  if (entry == doc_.xref_.entries.end() || entry->second.type != XRefEntryType::InUse ||
      entry->second.field2 != ref.gen_num) {
    return Error{ErrorCode::SyntaxError, 0, "Invalid or compressed object stream reference"};
  }
  if (const auto cached = doc_.object_streams_.find(ref.obj_num);
      cached != doc_.object_streams_.end()) {
    return &cached->second;
  }
  if (!active_streams_.insert(ref.obj_num).second) {
    return Error{ErrorCode::CycleDetected, 0, "Circular /Extends or object stream dependency"};
  }
  if (active_streams_.size() - 1 > doc_.options_.limits.max_indirect_hops) {
    return Error{ErrorCode::NestingDepthExceeded, 0, "Object stream hop limit exceeded"};
  }

  auto object = resolve(ref);
  if (!object) {
    return object.error();
  }
  const auto* stream = object.value().as_stream();
  if (!stream || stream->dict.get_name("Type") != "ObjStm") {
    return Error{ErrorCode::SyntaxError, 0, "Expected a /Type /ObjStm stream"};
  }
  // /Extends establishes a collection. Each XRef index still addresses the
  // named stream's own header, never the concatenation of the collection.
  if (const auto* extends = stream->dict.get("Extends")) {
    const auto parent = extends->as_ref();
    if (!parent) {
      return Error{ErrorCode::SyntaxError, stream->raw_offset, "/Extends must be a reference"};
    }
    auto base = object_stream(*parent);
    if (!base) {
      return base.error();
    }
  }

  auto members = parse_members(*stream);
  if (!members) {
    return members.error();
  }
  active_streams_.erase(ref.obj_num);
  auto inserted = doc_.object_streams_.emplace(ref.obj_num, std::move(members.value()));
  return &inserted.first->second;
}

Result<Document::ObjectStream> Document::Resolver::parse_members(const cos::CosStream& stream) {
  const auto count = stream.dict.get_int("N");
  const auto first = stream.dict.get_int("First");
  if (!count || *count < 0 || !first || *first < 0) {
    return Error{ErrorCode::SyntaxError, stream.raw_offset, "Expected non-negative /N and /First"};
  }
  if (std::cmp_greater(*count, doc_.options_.limits.max_container_elements) ||
      std::cmp_greater(*count, doc_.options_.limits.max_object_count)) {
    return Error{ErrorCode::ContainerLimitExceeded, stream.raw_offset,
                 "Object stream /N too large"};
  }
  auto decoded = decode(stream);
  if (!decoded) {
    return decoded.error();
  }
  const std::span<const std::byte> data(decoded.value());
  if (std::cmp_greater(*first, data.size())) {
    return Error{ErrorCode::SyntaxError, stream.raw_offset, "Object stream /First outside data"};
  }
  const auto split = static_cast<std::size_t>(*first);
  const auto body = data.subspan(split);
  cos::Lexer header(ByteReader(data.first(split)), doc_.options_, &doc_.diagnostics_);
  std::vector<std::pair<std::uint32_t, std::size_t>> locations;
  std::unordered_set<std::uint32_t> numbers;
  for (std::int64_t i = 0; i < *count; ++i) {
    auto number = header.next_token();
    auto offset = header.next_token();
    if (!number || !offset) {
      return !number ? number.error() : offset.error();
    }
    const auto n = number.value().int_value;
    const auto pos = offset.value().int_value;
    if (number.value().kind != cos::TokenKind::Integer || n <= 0 ||
        !std::in_range<std::uint32_t>(n) || offset.value().kind != cos::TokenKind::Integer ||
        pos < 0 || std::cmp_greater_equal(pos, body.size()) ||
        (!locations.empty() && std::cmp_less_equal(pos, locations.back().second))) {
      return Error{ErrorCode::SyntaxError, stream.raw_offset, "Invalid object stream header pair"};
    }
    const auto id = static_cast<std::uint32_t>(n);
    if (!numbers.insert(id).second) {
      return Error{ErrorCode::SyntaxError, stream.raw_offset, "Duplicate object stream member"};
    }
    locations.emplace_back(id, static_cast<std::size_t>(pos));
  }
  header.skip_whitespace_and_comments();
  if (!header.reader().at_eof()) {
    return Error{ErrorCode::SyntaxError, stream.raw_offset, "Extra data in object stream header"};
  }

  ObjectStream members;
  members.reserve(locations.size());
  for (std::size_t i = 0; i < locations.size(); ++i) {
    const auto [number, begin] = locations[i];
    const auto end = i + 1 == locations.size() ? body.size() : locations[i + 1].second;
    // Bound every parse independently. A stream keyword or indirect wrapper
    // following a dictionary is trailing data, even in lenient mode.
    cos::Parser parser(ByteReader(body.subspan(begin, end - begin)), doc_.options_,
                       &doc_.diagnostics_);
    auto member = parser.parse_single_object();
    if (!member) {
      return member.error();
    }
    members.emplace_back(number, std::move(member.value()));
  }
  return members;
}

Result<cos::CosObject> Document::Resolver::jbig2_globals(const cos::CosObject& value) {
  const auto* stream = value.as_stream();
  if (!stream) {
    return Error{ErrorCode::SyntaxError, 0, "/JBIG2Globals must resolve to a stream"};
  }
  const auto& limits = doc_.limits();
  if (active_globals_.contains(stream)) {
    return Error{ErrorCode::CycleDetected, stream->raw_offset, "Circular /JBIG2Globals"};
  }
  if (active_globals_.size() >= std::min(limits.max_indirect_hops, limits.max_nesting_depth)) {
    return Error{ErrorCode::NestingDepthExceeded, stream->raw_offset, "Nested /JBIG2Globals"};
  }
  active_globals_.insert(stream);
  auto data = decode(*stream);
  active_globals_.erase(stream);
  if (!data) {
    return data.error();
  }
  if (data.value().size() > limits.max_decompressed_bytes - globals_bytes_) {
    return Error{ErrorCode::DecompressionLimitExceeded, stream->raw_offset,
                 "JBIG2 globals exceed byte limit"};
  }
  globals_bytes_ += data.value().size();
  std::string bytes(data.value().size(), '\0');
  std::ranges::copy(data.value(), std::as_writable_bytes(std::span(bytes)).begin());
  return cos::CosObject::make_string(std::move(bytes));
}

Result<cos::CosObject> Document::Resolver::filter_value(const cos::CosObject& value,
                                                        bool parameters,
                                                        const cos::CosObject* filters) {
  auto resolved = dereference(value);
  if (!resolved) {
    return resolved.error();
  }
  // Keep parameter dictionaries in the object cache unchanged. A codec sees
  // direct values even when e.g. /Columns is itself an indirect reference.
  std::unordered_map<const cos::CosDict*, cos::CosObject> resolved_dicts;
  decltype(resolved_dicts) jbig2_dicts;
  std::size_t string_budget = doc_.options_.limits.max_string_bytes;
  auto normalize = [&](cos::CosObject& item, std::size_t index) -> Result<void> {
    if (!parameters) {
      const auto* name = item.as_name();
      if (!name) {
        return Error{ErrorCode::SyntaxError, 0, "Expected filter name"};
      }
      if (name->value.size() > string_budget) {
        return Error{ErrorCode::StringLimitExceeded, 0, "Filter names exceed byte budget"};
      }
      string_budget -= name->value.size();
      return {};
    }
    if (item.is_null()) {
      return {};
    }
    const auto* dict = item.as_dict();
    if (!dict) {
      return Error{ErrorCode::SyntaxError, 0, "Expected filter parameters dictionary"};
    }
    const auto* stage = filters;
    if (filters && filters->as_array()) {
      const auto& names = filters->as_array()->elements;
      stage = index < names.size() ? &names[index] : nullptr;
    }
    const bool jbig2 = stage && stage->as_name() && stage->as_name()->value == "JBIG2Decode" &&
                       dict->contains("JBIG2Globals");
    auto& cache = jbig2 ? jbig2_dicts : resolved_dicts;
    if (const auto it = cache.find(dict); it != cache.end()) {
      item = it->second;
      return {};
    }
    if (jbig2 || std::ranges::any_of(dict->entries,
                                     [](const auto& field) { return field.value.is_ref(); })) {
      auto copy = *dict;
      for (auto& field : copy.entries) {
        if (field.value.is_ref()) {
          auto direct = dereference(field.value);
          if (!direct) {
            return direct.error();
          }
          // Names and strings are stored by value. Repeated references to a
          // single large string must not multiply its allocation without bound.
          const auto* name = direct.value().as_name();
          const auto* string = direct.value().as_string();
          const auto size = name ? name->value.size() : string ? string->bytes.size() : 0;
          if (size > string_budget) {
            return Error{ErrorCode::StringLimitExceeded, 0, "Filter parameters exceed byte budget"};
          }
          string_budget -= size;
          field.value = std::move(direct.value());
        }
        if (jbig2 && field.key == "JBIG2Globals") {
          auto globals = jbig2_globals(field.value);
          if (!globals) {
            return globals.error();
          }
          field.value = std::move(globals.value());
        }
      }
      item = cos::CosObject::make_dict(std::move(copy));
    }
    cache.emplace(dict, item);
    return {};
  };
  if (const auto* array = resolved.value().as_array()) {
    cos::CosArray result;
    for (const auto& item : array->elements) {
      auto element = dereference(item);
      if (!element) {
        return element.error();
      }
      auto valid = normalize(element.value(), result.elements.size());
      if (!valid) {
        return valid.error();
      }
      result.elements.push_back(std::move(element.value()));
    }
    return cos::CosObject::make_array(std::move(result));
  }
  auto valid = normalize(resolved.value(), 0);
  if (!valid) {
    return valid.error();
  }
  return resolved;
}

Result<std::span<const std::byte>> Document::raw_stream_data(const cos::CosStream& stream) const {
  if (!stream.owned_data.empty()) {
    return std::span<const std::byte>(stream.owned_data);
  }
  auto slice = ByteReader(data_).slice(stream.raw_offset, stream.raw_length);
  if (!slice) {
    return Error{ErrorCode::InvalidStreamLength, stream.raw_offset, "Stream outside file"};
  }
  if (!security_ || !stream.source_ref.obj_num) {
    return *slice;
  }
  const auto it = stream_sources_.find({stream.source_ref, stream.raw_offset, stream.raw_length});
  if (it == stream_sources_.end()) {
    return Error{ErrorCode::InvalidStreamLength, stream.raw_offset,
                 "Unknown encrypted stream slice"};
  }
  auto& source = it->second;
  if (source.method == CipherMethod::Identity) {
    return *slice;
  }
  if (source.decrypted) {
    return std::span<const std::byte>(*source.decrypted);
  }
  // Allow an AES IV and a full padding block in addition to the payload.
  const auto limit = limits().max_decompressed_bytes;
  if (slice->size() > limit && slice->size() - limit > 32) {
    return Error{ErrorCode::DecompressionLimitExceeded, stream.raw_offset,
                 "Encrypted stream exceeds byte limit"};
  }
  auto plain = security_->decrypt(stream.source_ref, source.method, *slice);
  if (!plain) {
    return plain.error();
  }
  if (plain.value().size() > limit) {
    return Error{ErrorCode::DecompressionLimitExceeded, stream.raw_offset,
                 "Decrypted stream exceeds byte limit"};
  }
  source.decrypted = std::make_shared<const std::vector<std::byte>>(std::move(plain.value()));
  return std::span<const std::byte>(*source.decrypted);
}

Result<std::vector<std::byte>> Document::Resolver::decode(const cos::CosStream& stream,
                                                          codec::ImageInfo* image) {
  if (image)
    *image = {};
  const auto bytes = doc_.raw_stream_data(stream);
  if (!bytes) {
    return bytes.error();
  }
  return apply_filters(stream.dict, bytes.value(), false, stream.raw_offset, image);
}

// Use the same indirect parameters and crypt-filter handling in both directions.
// The writer handles encryption separately, after the filter pipeline.
Result<std::vector<std::byte>> Document::Resolver::apply_filters(const cos::CosDict& dict,
                                                                 std::span<const std::byte> bytes,
                                                                 bool encode, std::size_t offset,
                                                                 codec::ImageInfo* image) {
  const auto* filter = dict.get("Filter");
  const auto* params = dict.get("DecodeParms");
  cos::CosDict pipeline;
  if (filter && detail::starts_with_crypt(*filter)) {
    pipeline = dict;
    auto status = detail::remove_crypt_filter(pipeline, doc_.security_.get());
    if (!status) {
      return status.error();
    }
    filter = pipeline.get("Filter");
    params = pipeline.get("DecodeParms");
  }
  if (!filter) {
    if (bytes.size() > doc_.limits().max_decompressed_bytes) {
      return Error{ErrorCode::DecompressionLimitExceeded, offset,
                   "Unfiltered stream exceeds byte limit"};
    }
    return std::vector<std::byte>(bytes.begin(), bytes.end());
  }
  auto filters = filter_value(*filter, false);
  if (!filters) {
    return filters.error();
  }
  cos::CosObject parms;
  if (params) {
    auto resolved = filter_value(*params, true, encode ? nullptr : &filters.value());
    if (!resolved) {
      return resolved.error();
    }
    parms = std::move(resolved.value());
  }
  if (encode) {
    return doc_.codecs_.encode_pipeline(bytes, filters.value(), &parms,
                                        doc_.limits().max_decompressed_bytes);
  }
  return doc_.codecs_.decode_pipeline(bytes, filters.value(), &parms, doc_.limits(), image);
}

Result<std::vector<std::byte>> Document::encode_stream(const cos::CosDict& dict,
                                                       std::span<const std::byte> decoded) const {
  return Resolver(*this).apply_filters(dict, decoded, true);
}

Result<cos::CosObject> Document::resolve_object(cos::CosRef ref) const {
  return Resolver(*this).resolve(ref);
}

Result<void> Document::validate_object_stream(cos::CosRef ref) const {
  // Parse even containers with no surviving type-2 entries. A later revision
  // can replace or delete individual members, so only live indices must agree.
  auto members = Resolver(*this).object_stream(ref);
  if (!members) {
    return members.error();
  }
  for (std::size_t i = 0; i < members.value()->size(); ++i) {
    const auto number = (*members.value())[i].first;
    const auto entry = xref_.entries.find(number);
    if (entry == xref_.entries.end()) {
      // Imported graphs contain live objects only. A deleted member can
      // remain in a historical object stream without a corresponding free row.
      if (!data_.empty() && !xref_.used_recovery_scan) {
        return Error{ErrorCode::NotFound, 0,
                     "Object stream member missing from XRef: " + std::to_string(number)};
      }
    } else if (entry->second.type == XRefEntryType::Compressed &&
               entry->second.field1 == ref.obj_num && entry->second.field2 != i) {
      return Error{ErrorCode::SyntaxError, 0, "Object stream header disagrees with XRef index"};
    }
  }
  return {};
}

Result<cos::CosObject> Document::dereference(const cos::CosObject& obj) const {
  return Resolver(*this).dereference(obj);
}

Result<std::vector<std::byte>> Document::decode_stream(const cos::CosStream& stream,
                                                       codec::ImageInfo* image) const {
  return Resolver(*this).decode(stream, image);
}

}  // namespace vellum::doc
