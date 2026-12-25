#include "vellum/doc/writer.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "object_crypto.hpp"
#include "vellum/doc/linearize.hpp"
#include "writer_internal.hpp"

namespace vellum::doc {
namespace writer_detail {

View bytes(std::string_view s) {
  return std::as_bytes(std::span(s));
}

CosObject integer(std::size_t n) {
  return CosObject::make_int(static_cast<std::int64_t>(n));
}

CosRef reference(std::uint32_t number, const XRefEntry& entry) {
  return {number,
          static_cast<std::uint16_t>(entry.type == XRefEntryType::Compressed ? 0 : entry.field2)};
}

std::optional<CosRef> ref_for(const CosDict& dict, std::string_view key) {
  const auto* value = dict.get(key);
  return value ? value->as_ref() : std::nullopt;
}

CosDict trailer_fields(const Document& doc) {
  auto dict = doc.trailer();
  const bool stream = dict.get_name("Type") == "XRef";
  std::erase_if(dict.entries, [stream](const auto& field) {
    const auto& key = field.key;
    return key == "Prev" || key == "XRefStm" || key == "Size" ||
           (stream && (key == "Type" || key == "Index" || key == "W" || key == "Length" ||
                       key == "Filter" || key == "DecodeParms" || key == "DL"));
  });
  return dict;
}

Result<void> check_catalog(const Document& doc) {
  if (const auto root = ref_for(doc.trailer(), "Root")) {
    auto catalog = doc.resolve_object(*root);
    if (!catalog) {
      return catalog.error();
    }
    if (catalog.value().as_dict()) {
      return {};
    }
  }
  return Error{ErrorCode::SyntaxError, 0, "Missing or invalid trailer /Root"};
}

// The permanent identifier survives edits. The revision identifier depends on
// the serialized body and trailer, including trailer-only edits. This is a file
// fingerprint, with no cryptographic role.
void update_id(CosDict& trailer, View body, const Rows& rows, bool deterministic) {
  std::uint64_t a = 14695981039346656037ULL;
  std::uint64_t b = 1099511628211ULL;
  if (!deterministic) {
    b ^= static_cast<std::uint64_t>(
        std::chrono::high_resolution_clock::now().time_since_epoch().count());
  }
  const auto mix = [&](View data) {
    for (const auto byte : data) {
      a = (a ^ std::to_integer<unsigned>(byte)) * 1099511628211ULL;
      b = (b ^ (a >> 32U)) * 1099511628211ULL;
    }
  };
  std::optional<std::string> permanent;
  if (const auto* first = detail::first_id(trailer.get("ID"))) {
    permanent = first->bytes;
  }
  std::erase_if(trailer.entries, [](const auto& field) { return field.key == "ID"; });
  mix(body);
  // Deletions have no object body in an incremental revision.
  for (const auto& [n, entry] : rows) {
    if (n && entry.type == XRefEntryType::Free) {
      mix(bytes(std::to_string(n) + " f\n"));
    }
  }
  mix(bytes(cos::serialize_object(CosObject::make_dict(trailer))));
  std::string revision;
  for (auto n : {a, b}) {
    for (unsigned i = 0; i < 8; ++i) {
      revision += static_cast<char>(n & 255U);
      n >>= 8U;
    }
  }
  if (!permanent) {
    permanent = revision;
  }
  trailer.set("ID", CosObject::make_array({{CosObject::make_string(std::move(*permanent), true),
                                            CosObject::make_string(std::move(revision), true)}}));
}

// Keep raw streams as lazy slices. A changed filter pipeline needs a new length
// and dictionary before tracing, so obsolete parameter references can be collected.
Result<CosObject> prepare(const Document& doc, CosRef ref, StreamCompressionMode mode) {
  auto result = doc.resolve_object(ref);
  if (!result || !result.value().as_stream() || mode == StreamCompressionMode::Preserve) {
    return result;
  }
  const auto& stream = *result.value().as_stream();
  const bool compress = mode == StreamCompressionMode::Compress;
  const auto type = stream.dict.get_name("Type");
  const bool encoded = stream.dict.contains("Filter");
  if (type == "XRef" || type == "ObjStm" || stream.dict.contains("F") ||
      (compress ? encoded : !encoded)) {
    return result;
  }

  CosStream changed;
  if (compress) {
    auto raw = doc.raw_stream_data(stream);
    if (!raw) {
      return raw.error();
    }
    auto compressed =
        doc.codecs().encode_pipeline(raw.value(), CosObject::make_name("FlateDecode"));
    if (!compressed) {
      return compressed.error();
    }
    changed.owned_data = std::move(compressed.value());
  } else {
    // A JPX image can carry its own bit depth, color profile and opacity.
    // Removing the filter alone would discard those parts of the image.
    auto final = doc.dereference(*stream.dict.get("Filter"));
    if (!final) {
      return final.error();
    }
    if (const auto* list = final.value().as_array(); list && !list->elements.empty()) {
      final = doc.dereference(list->elements.back());
      if (!final) {
        return final.error();
      }
    }
    if (const auto* name = final.value().as_name(); name && name->value == "JPXDecode") {
      return result;
    }
    auto decoded = doc.decode_stream(stream);
    if (!decoded) {
      // An unavailable codec must leave the encoded stream intact.
      if (decoded.error().code == ErrorCode::UnsupportedCodec) {
        return result;
      }
      return decoded.error();
    }
    changed.owned_data = std::move(decoded.value());
  }
  changed.dict = stream.dict;
  std::erase_if(changed.dict.entries, [](const auto& entry) {
    return entry.key == "Filter" || entry.key == "DecodeParms";
  });
  if (compress) {
    changed.dict.set("Filter", CosObject::make_name("FlateDecode"));
  } else if (const auto* filter = stream.dict.get("Filter");
             filter && detail::starts_with_crypt(*filter)) {
    // Changing compression must not change an explicit crypt filter.
    changed.dict.set("Filter", CosObject::make_name("Crypt"));
    if (const auto* params = stream.dict.get("DecodeParms")) {
      const auto* array = params->as_array();
      changed.dict.set("DecodeParms", array ? array->elements.front() : *params);
    }
  }
  changed.raw_length = changed.owned_data.size();
  changed.dict.set("Length", integer(changed.raw_length));
  return CosObject::make_stream(std::move(changed));
}

void Graph::enqueue(CosRef ref, bool referenced) {
  // The authenticated dictionary is emitted separately, including when garbage
  // collection is off. Never copy old password material into a decrypted file.
  if (ref == old_encrypt_) {
    rewrite_refs |= referenced;
    return;
  }
  const auto& entries = doc_.xref().entries;
  const auto it = entries.find(ref.obj_num);
  if (!ref.obj_num || it == entries.end() || it->second.type == XRefEntryType::Free ||
      reference(ref.obj_num, it->second) != ref) {
    rewrite_refs = true;
    return;
  }
  auto [node, inserted] = objects.try_emplace(ref);
  node->second.referenced |= referenced;
  if (inserted) {
    pending_.push_back(ref);
  }
}

// Only full rewrites follow references. Incremental validation stops at
// indirect boundaries so untouched objects can remain lazy.
template <typename Visit>
Result<void> scan(const CosObject& value, const SecurityLimits& limits, const Visit& visit,
                  std::size_t depth = 0) {
  const auto* array = value.as_array();
  const auto* dict = value.as_dict();
  if (const auto* stream = value.as_stream()) {
    if (depth != 0) {
      return Error{ErrorCode::SyntaxError, 0, "A PDF stream must be an indirect object"};
    }
    dict = &stream->dict;
  }
  if (array || dict) {
    if (depth >= limits.max_nesting_depth) {
      return Error{ErrorCode::NestingDepthExceeded, 0, "Object exceeds nesting limit"};
    }
    const auto count = array ? array->elements.size() : dict->entries.size();
    if (count > limits.max_container_elements) {
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many container elements"};
    }
    for (std::size_t i = 0; i < count; ++i) {
      if (dict && dict->entries[i].key.size() > limits.max_string_bytes) {
        return Error{ErrorCode::StringLimitExceeded, 0, "Dictionary key exceeds byte limit"};
      }
      auto status =
          scan(array ? array->elements[i] : dict->entries[i].value, limits, visit, depth + 1);
      if (!status) {
        return status.error();
      }
    }
  } else if (const auto ref = value.as_ref()) {
    visit(*ref);
  } else if ((value.as_string() && value.as_string()->bytes.size() > limits.max_string_bytes) ||
             (value.as_name() && value.as_name()->value.size() > limits.max_string_bytes)) {
    return Error{ErrorCode::StringLimitExceeded, 0, "String or name exceeds byte limit"};
  }
  return {};
}

Result<void> Graph::collect(const CosDict& trailer, const WriteOptions& opts) {
  const auto visit = [this](CosRef ref) { enqueue(ref, true); };
  auto status = scan(CosObject::make_dict(trailer), doc_.limits(), visit);
  if (!status) {
    return status.error();
  }
  if (!opts.garbage_collect) {
    for (const auto& [n, entry] : doc_.xref().entries) {
      if (entry.type != XRefEntryType::Free) {
        enqueue(reference(n, entry), false);
      }
    }
  }

  // Only direct containers recurse. Indirect cycles (e.g. /Parent and /Kids)
  // terminate at the visited map, independently of the length of the page tree.
  std::set<std::uint32_t> owners;
  std::vector<CosRef> obsolete;
  while (!pending_.empty()) {
    const auto ref = pending_.back();
    pending_.pop_back();
    const auto& entry = doc_.xref().entries.at(ref.obj_num);
    if (entry.type == XRefEntryType::Compressed) {
      owners.insert(static_cast<std::uint32_t>(entry.field1));
    }
    auto result = prepare(doc_, ref, opts.stream_compression);
    if (!result) {
      return result.error();
    }
    auto& value = objects.at(ref).value;
    value = std::move(result.value());
    if (const auto* stream = value.as_stream()) {
      const auto type = stream->dict.get_name("Type");
      if (type == "ObjStm" || type == "XRef") {
        // The old physical containers and offsets describe a different file.
        // Their live members have their own entries in the logical graph.
        if (type == "ObjStm") {
          owners.insert(ref.obj_num);
        }
        obsolete.push_back(ref);
        continue;
      }
      // A new /Length depends on compression and the target cipher. Make it
      // direct before tracing so no orphan length objects enter page hints.
      if (opts.linearize && ref_for(stream->dict, "Length")) {
        auto copy = *stream;
        copy.dict.set("Length", integer(copy.raw_length));
        value = CosObject::make_stream(std::move(copy));
      }
    }
    status = scan(value, doc_.limits(), visit);
    if (!status) {
      return status.error();
    }
  }
  for (const auto ref : obsolete) {
    rewrite_refs |= objects.at(ref).referenced;
    objects.erase(ref);
  }
  rewrite_refs |= opts.renumber_objects;
  if (opts.object_streams != ObjectStreamMode::Disable) {
    for (const auto n : owners) {
      const auto it = doc_.xref().entries.find(n);
      if (it == doc_.xref().entries.end() || it->second.type != XRefEntryType::InUse) {
        continue;
      }
      auto owner = doc_.resolve_object(reference(n, it->second));
      if (!owner) {
        return owner.error();
      }
      if (const auto* stream = owner.value().as_stream()) {
        if (const auto length = ref_for(stream->dict, "Length")) {
          excluded.insert(*length);
        }
      }
    }
  }
  for (auto& [ref, obj] : objects) {
    obj.output = opts.renumber_objects ? CosRef{static_cast<std::uint32_t>(size), 0} : ref;
    size = std::uint64_t{obj.output.obj_num} + 1;
  }
  return {};
}

Result<void> Graph::compact(const CosDict& trailer, std::map<CosRef, CosRef> aliases,
                            bool collect_orphans) {
  aliases_ = std::move(aliases);
  rewrite_refs = true;
  for (const auto& [ref, canonical] : aliases_) {
    objects.erase(ref);
  }
  if (collect_orphans) {
    for (auto& [ref, obj] : objects) {
      obj.referenced = false;
    }
    const auto visit = [this](CosRef ref) {
      if (const auto alias = aliases_.find(ref); alias != aliases_.end()) {
        ref = alias->second;
      }
      auto it = objects.find(ref);
      if (it != objects.end() && !std::exchange(it->second.referenced, true)) {
        pending_.push_back(ref);
      }
    };
    auto status = scan(CosObject::make_dict(trailer), doc_.limits(), visit);
    while (status && !pending_.empty()) {
      const auto ref = pending_.back();
      pending_.pop_back();
      status = scan(objects.at(ref).value, doc_.limits(), visit);
    }
    if (!status) {
      return status.error();
    }
    std::erase_if(objects, [](const auto& entry) { return !entry.second.referenced; });
  }
  size = 1;
  for (auto& [ref, obj] : objects) {
    obj.output = {static_cast<std::uint32_t>(size++), 0};
  }
  return {};
}

void Graph::rewrite(CosDict& dict) const {
  for (auto& entry : dict.entries) {
    rewrite(entry.value);
  }
}

void Graph::rewrite(CosObject& value) const {
  if (!rewrite_refs) {
    return;
  }
  if (const auto ref = value.as_ref()) {
    const auto alias = aliases_.find(*ref);
    const auto it = objects.find(alias == aliases_.end() ? *ref : alias->second);
    if (it == objects.end()) {
      value = CosObject::make_null();
    } else {
      const auto target = it->second.output;
      value = CosObject::make_ref(target.obj_num, target.gen_num);
    }
  } else if (const auto* array = value.as_array()) {
    auto copy = *array;
    for (auto& item : copy.elements) {
      rewrite(item);
    }
    value = CosObject::make_array(std::move(copy));
  } else if (const auto* dict = value.as_dict()) {
    auto copy = *dict;
    rewrite(copy);
    value = CosObject::make_dict(std::move(copy));
  }
}

// Both styles use the same ordered subsections. Sparse files and incremental
// updates never require a dense array proportional to the largest object ID.
template <typename Fn>
void sections(const Rows& rows, Fn fn) {
  auto first = rows.begin();
  while (first != rows.end()) {
    auto end = first;
    std::size_t count = 0;
    do {
      ++end;
      ++count;
    } while (end != rows.end() && end->first == first->first + count);
    fn(first, end, count);
    first = end;
  }
}

void big_endian(Bytes& out, std::uint64_t n, unsigned width) {
  while (width > 0) {
    out.push_back(static_cast<std::byte>((n >> (8U * --width)) & 255U));
  }
}

}  // namespace writer_detail

using namespace writer_detail;

Writer::Revision::Revision(const Document& doc, const WriteOptions& opts)
    : doc_(doc),
      opts_(opts),
      syntax_{opts.qdf_mode, opts.qdf_mode},
      trailer_(trailer_fields(doc)),
      rng_(opts.encrypt ? opts.encrypt->deterministic_seed : std::nullopt),
      security_(doc.security_.get()) {
  if (opts.qdf_mode) {
    opts_.object_streams = ObjectStreamMode::Disable;
    opts_.stream_compression = StreamCompressionMode::Uncompress;
  }
}

Result<std::uint32_t> Writer::Revision::allocate() {
  if (!std::in_range<std::uint32_t>(size_) || size_ >= doc_.limits().max_object_count) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "No room for structural PDF object"};
  }
  return static_cast<std::uint32_t>(size_++);
}

void Writer::Revision::begin(CosRef ref) {
  rows_[ref.obj_num] = {XRefEntryType::InUse, out_.size(), ref.gen_num};
  append(std::to_string(ref.obj_num) + " " + std::to_string(ref.gen_num) + " obj\n");
}

Result<void> Writer::Revision::configure_security(bool incremental) {
  if (opts_.encrypt && opts_.decrypt) {
    return Error{ErrorCode::UnsupportedEncryption, 0, "Conflicting encrypt and decrypt options"};
  }
  if (incremental && (opts_.encrypt || (security_ && opts_.decrypt))) {
    return Error{ErrorCode::UnsupportedEncryption, 0,
                 "Changing file encryption requires a full rewrite"};
  }
  if (!security_ && trailer_.contains("Encrypt")) {
    return Error{ErrorCode::UnsupportedEncryption, 0, "Use WriteOptions to set encryption"};
  }
  if (incremental && security_) {
    if (doc_.encrypt_ref_) {
      if (doc_.dirty_objects().contains(doc_.encrypt_ref_->obj_num) ||
          ref_for(trailer_, "Encrypt") != doc_.encrypt_ref_) {
        return Error{ErrorCode::UnsupportedEncryption, 0, "Cannot edit /Encrypt incrementally"};
      }
    } else {
      trailer_.set("Encrypt", CosObject::make_dict(security_->dictionary()));
    }
  } else {
    std::erase_if(trailer_.entries, [](const auto& entry) { return entry.key == "Encrypt"; });
  }
  if (opts_.decrypt) {
    security_ = nullptr;
  } else if (opts_.encrypt) {
    // Legacy file keys depend on the permanent ID, so establish it before
    // encrypting the first object. The second ID is filled in by finish().
    const auto* id = detail::first_id(trailer_.get("ID"));
    if (!id || id->bytes.empty()) {
      std::string random_id(16, '\0');
      auto generated = rng_.fill(std::as_writable_bytes(std::span(random_id)));
      if (!generated) {
        return generated.error();
      }
      trailer_.set("ID",
                   CosObject::make_array({{CosObject::make_string(std::move(random_id), true)}}));
      id = detail::first_id(trailer_.get("ID"));
    }
    auto created = StandardSecurityHandler::create(*opts_.encrypt, id->bytes, rng_);
    crypto::secure_zero(std::as_writable_bytes(std::span(opts_.encrypt->user_password)));
    crypto::secure_zero(std::as_writable_bytes(std::span(opts_.encrypt->owner_password)));
    if (!created) {
      return created.error();
    }
    new_security_.emplace(std::move(created.value()));
    security_ = &*new_security_;
    opts_.deterministic_id |= opts_.encrypt->deterministic_seed.has_value();
  } else if (security_) {
    // Preserve the exact identifier used during authentication, even when a
    // caller edited the trailer. An absent legacy ID was hashed as zero bytes.
    if (detail::first_id(&doc_.original_id_)) {
      trailer_.set("ID", doc_.original_id_);
    } else if (security_->info().R <= 4) {
      trailer_.set("ID", CosObject::make_array({{CosObject::make_string("", true)}}));
    }
  }
  return {};
}

Result<void> Writer::Revision::stream_object(CosRef ref, CosDict dict, View payload) {
  Bytes ciphertext;
  if (doc_.is_encrypted() && (opts_.decrypt || opts_.encrypt)) {
    auto removed = detail::remove_crypt_filter(dict, doc_.security_.get());
    if (!removed) {
      return removed.error();
    }
  }
  if (security_ && dict.get_name("Type") != "XRef") {
    auto method = detail::stream_cipher(dict, *security_);
    if (!method) {
      return method.error();
    }
    auto status = detail::crypt_strings(dict, ref, *security_, &rng_);
    if (!status) {
      return status.error();
    }
    if (method.value() != CipherMethod::Identity) {
      auto encrypted = security_->encrypt(ref, method.value(), payload, rng_);
      if (!encrypted) {
        return encrypted.error();
      }
      ciphertext = std::move(encrypted.value());
      payload = ciphertext;
      dict.set("Length", integer(payload.size()));
    }
  }
  if (!ref_for(dict, "Length")) {
    dict.set("Length", integer(payload.size()));
  }
  begin(ref);
  append(cos::serialize_object(CosObject::make_dict(std::move(dict)), syntax_));
  append("\nstream\n");
  if (!payload.empty()) {
    out_.insert(out_.end(), payload.begin(), payload.end());
  }
  append("\nendstream\nendobj\n");
  return {};
}

Result<void> Writer::Revision::emit(CosRef ref, CosObject value, const Graph* graph) {
  if (const auto* stream = value.as_stream()) {
    auto raw = doc_.raw_stream_data(*stream);
    if (!raw) {
      return raw.error();
    }
    auto dict = stream->dict;
    if (const auto length = ref_for(dict, "Length")) {
      auto n = doc_.resolve_object(*length);
      if (!n) {
        return n.error();
      }
      if (n.value().as_int() != static_cast<std::int64_t>(raw.value().size())) {
        dict.set("Length", integer(raw.value().size()));
      }
    }
    if (graph) {
      graph->rewrite(dict);
    }
    auto status = stream_object(ref, std::move(dict), raw.value());
    if (!status) {
      return status.error();
    }
  } else {
    if (graph) {
      graph->rewrite(value);
    }
    if (security_) {
      auto status = detail::crypt_strings(value, ref, *security_, &rng_);
      if (!status) {
        return status.error();
      }
    }
    begin(ref);
    append(cos::serialize_object(value, syntax_));
    append("\nendobj\n");
  }
  if (opts_.qdf_mode) {
    append("\n");
  }
  return {};
}

Result<bool> Writer::Revision::reuse(std::uint32_t owner, std::span<Object*> members) {
  if (doc_.dirty_objects().contains(owner) || std::ranges::any_of(members, [&](const Object* obj) {
        return doc_.dirty_objects().contains(obj->output.obj_num);
      })) {
    return false;
  }
  auto original = doc_.resolve_object(reference(owner, doc_.xref().entries.at(owner)));
  if (!original) {
    return original.error();
  }
  const auto* stream = original.value().as_stream();
  // Reuse only self-contained dictionaries and complete groups. Otherwise old
  // member definitions could survive a deletion or leak through collection.
  if (!stream || stream->dict.get_int("N") != static_cast<std::int64_t>(members.size())) {
    return false;
  }
  bool indirect = false;
  auto status = scan(original.value(), doc_.limits(), [&](CosRef) { indirect = true; });
  if (!status || indirect) {
    return false;
  }
  auto number = allocate();
  if (!number) {
    return number.error();
  }
  for (const auto* member : members) {
    const auto n = member->output.obj_num;
    rows_[n] = {XRefEntryType::Compressed, number.value(), doc_.xref().entries.at(n).field2};
  }
  status = emit({number.value(), 0}, std::move(original.value()));
  if (!status) {
    return status.error();
  }
  return true;
}

Result<void> Writer::Revision::pack(std::span<Object*> members) {
  // Limit the decoded size as well as /N. A single large direct object can
  // still be written outside the object stream without a decoding penalty.
  const auto limit = doc_.limits().max_decompressed_bytes;
  while (!members.empty()) {
    std::string header;
    std::string body;
    std::size_t count = 0;
    for (const auto* member : members) {
      const auto n = member->output.obj_num;
      const auto pair = std::to_string(n) + " " + std::to_string(body.size()) + "\n";
      const auto value = cos::serialize_object(member->value);
      if (pair.size() + value.size() + 1 > limit - header.size() - body.size()) {
        if (count == 0) {
          auto status = emit(member->output, member->value);
          if (!status) {
            return status.error();
          }
          members = members.subspan(1);
        }
        break;
      }
      header += pair;
      body += value;
      body += '\n';
      ++count;
    }
    if (count) {
      auto number = allocate();
      if (!number) {
        return number.error();
      }
      auto status = write_group(number.value(), members.first(count), std::move(header), body);
      if (!status) {
        return status.error();
      }
      members = members.subspan(count);
    }
  }
  return {};
}

Result<void> Writer::Revision::write_group(std::uint32_t number, std::span<Object*> members,
                                           std::string header, std::string_view body) {
  for (std::size_t i = 0; i < members.size(); ++i) {
    const auto n = members[i]->output.obj_num;
    rows_[n] = {XRefEntryType::Compressed, number, static_cast<std::uint32_t>(i)};
  }
  CosDict dict;
  dict.set("Type", CosObject::make_name("ObjStm"));
  dict.set("N", integer(members.size()));
  dict.set("First", integer(header.size()));
  header += body;
  if (opts_.stream_compression == StreamCompressionMode::Uncompress) {
    return stream_object({number, 0}, std::move(dict), bytes(header));
  }
  auto filter = CosObject::make_name("FlateDecode");
  auto encoded = doc_.codecs().encode_pipeline(bytes(header), filter);
  if (!encoded) {
    return encoded.error();
  }
  dict.set("Filter", std::move(filter));
  return stream_object({number, 0}, std::move(dict), encoded.value());
}

namespace writer_detail {

bool eligible(CosRef ref, const CosObject& value, const Graph& graph) {
  if (value.is_stream() || ref.gen_num != 0 || graph.excluded.contains(ref)) {
    return false;
  }
  const auto* dict = value.as_dict();
  return !dict || (!dict->contains("Linearized") && dict->get_name("Type") != "XRef" &&
                   dict->get_name("Type") != "Sig" && dict->get_name("Type") != "DocTimeStamp" &&
                   dict->get_name("Type") != "ObjStm");
}

std::pair<int, int> minimum_version(const EncryptionInfo& info) {
  switch (info.R) {
    case 6:
      return {2, 0};
    case 5:
      return {1, 7};
    case 4:
      return {1, info.stream_method == CipherMethod::AESV2 ||
                         info.string_method == CipherMethod::AESV2 ||
                         info.embedded_file_method == CipherMethod::AESV2
                     ? 6
                     : 5};
    default:
      return {1, 4};
  }
}

// AES-256 revision 5 was introduced in Adobe's PDF 1.7 extension level 3.
Result<void> declare_r5(const Document& doc, CosObject& root) {
  auto catalog = *root.as_dict();
  CosDict extensions;
  if (const auto* existing = catalog.get("Extensions")) {
    auto value = doc.dereference(*existing);
    if (!value) {
      return value.error();
    }
    if (const auto* dict = value.value().as_dict()) {
      extensions = *dict;
    }
  }
  if (const auto* adbe = extensions.get("ADBE")) {
    const auto value = doc.dereference(*adbe);
    if (!value) {
      return value.error();
    }
    if (const auto* dict = value.value().as_dict(); dict && dict->get_int("ExtensionLevel") >= 3) {
      return {};
    }
  }
  CosDict extension;
  extension.set("BaseVersion", CosObject::make_name("1.7"));
  extension.set("ExtensionLevel", integer(3));
  extensions.set("ADBE", CosObject::make_dict(std::move(extension)));
  catalog.set("Extensions", CosObject::make_dict(std::move(extensions)));
  root = CosObject::make_dict(std::move(catalog));
  return {};
}

}  // namespace writer_detail

Result<Bytes> Writer::Revision::full(bool linearize, Optimization* optimization) {
  if (doc_.clean_rewrite_required_ && !opts_.garbage_collect) {
    return Error{ErrorCode::SyntaxError, 0, "This edit requires garbage collection"};
  }
  opts_.linearize = linearize;
  opts_.renumber_objects |= linearize;
  if (const auto valid = check_catalog(doc_); !valid) {
    return valid.error();
  }
  const bool generate = opts_.object_streams == ObjectStreamMode::Generate;
  const bool modern = generate || (opts_.object_streams == ObjectStreamMode::Preserve &&
                                   doc_.xref().has_xref_streams);
  const auto batch = std::min(opts_.max_objects_per_objstm, doc_.limits().max_container_elements);
  if (modern && batch == 0) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Object stream capacity must be positive"};
  }
  if (opts_.min_pdf_major < 0 || opts_.min_pdf_major > 9 || opts_.min_pdf_minor < 0 ||
      opts_.min_pdf_minor > 9) {
    return Error{ErrorCode::InvalidHeader, 0, "PDF version requires single decimal digits"};
  }
  auto status = configure_security(false);
  if (!status) {
    return status.error();
  }
  const auto& header = doc_.summary().header;
  const auto [major, minor] =
      std::max({std::pair{header.major, header.minor},
                security_ ? minimum_version(security_->info()) : std::pair{1, 4},
                std::pair{opts_.min_pdf_major, opts_.min_pdf_minor}, std::pair{1, modern ? 5 : 4}});
  append("%PDF-" + std::to_string(major) + "." + std::to_string(minor) + "\n%\xE2\xE3\xCF\xD3\n");
  if (opts_.qdf_mode) {
    append("% QDF-like readable layout\n\n");
  }

  Graph graph(doc_, doc_.encrypt_ref_);
  status = graph.collect(trailer_, opts_);
  if (!status) {
    return status.error();
  }
  if (optimization) {
    status = optimization->apply(graph, trailer_, opts_.garbage_collect);
    if (!status) {
      return status.error();
    }
  }
  size_ = graph.size;
  const auto root = *ref_for(trailer_, "Root");
  if (!graph.objects.contains(root)) {
    return Error{ErrorCode::SyntaxError, 0, "Invalid catalog reference"};
  }
  if (security_) {
    graph.excluded.insert(root);
    if (security_->info().R == 5 && major == 1) {
      status = declare_r5(doc_, graph.objects.at(root).value);
      if (!status) {
        return status.error();
      }
    }
  }
  if (opts_.linearize) {
    return linearized(graph, modern, batch);
  }
  graph.rewrite(trailer_);
  std::map<std::uint64_t, std::vector<Object*>> groups;
  for (auto& [source, obj] : graph.objects) {
    const auto& entry = doc_.xref().entries.at(source.obj_num);
    if (modern && (generate || entry.type == XRefEntryType::Compressed) &&
        eligible(source, obj.value, graph)) {
      // Preserve keeps the old groups separate. Generate batches in object order.
      graph.rewrite(obj.value);
      groups[generate ? 0 : entry.field1].push_back(&obj);
      continue;
    }
    if (opts_.qdf_mode) {
      append("%% Original object ID: " + std::to_string(source.obj_num) + " " +
             std::to_string(source.gen_num) + "\n");
    }
    status = emit(obj.output, std::move(obj.value), &graph);
    if (!status) {
      return status.error();
    }
  }
  for (auto& [owner, members] : groups) {
    if (owner && !graph.rewrite_refs && members.size() <= batch &&
        opts_.stream_compression == StreamCompressionMode::Preserve) {
      auto reused = reuse(static_cast<std::uint32_t>(owner), members);
      if (!reused) {
        return reused.error();
      }
      if (reused.value()) {
        continue;
      }
    }
    auto rest = std::span(members);
    while (!rest.empty()) {
      const auto count = std::min(batch, rest.size());
      status = pack(rest.first(count));
      if (!status) {
        return status.error();
      }
      rest = rest.subspan(count);
    }
  }
  if (security_) {
    auto number = allocate();
    if (!number) {
      return number.error();
    }
    trailer_.set("Encrypt", CosObject::make_ref(number.value(), 0));
    begin({number.value(), 0});
    append(cos::serialize_object(CosObject::make_dict(security_->dictionary()), syntax_));
    append("\nendobj\n");
  }
  return finish(modern);
}

Result<Bytes> Writer::Revision::incremental() {
  if (doc_.clean_rewrite_required_) {
    return Error{ErrorCode::SyntaxError, 0, "This edit requires a full rewrite"};
  }
  auto configured = configure_security(true);
  if (!configured) {
    return configured.error();
  }
  const auto original = doc_.original_bytes();
  const auto prev = doc_.summary().startxref_offset;
  if (original.empty() || prev >= original.size() || doc_.xref().used_recovery_scan) {
    return Error{ErrorCode::SyntaxError, prev, "Incremental write needs a valid original xref"};
  }
  out_.assign(original.begin(), original.end());
  if (doc_.dirty_objects().empty() && !doc_.trailer_dirty()) {
    return std::move(out_);
  }
  if (const auto valid = check_catalog(doc_); !valid) {
    return valid.error();
  }
  if (out_.back() != std::byte{'\n'}) {
    append("\n");
  }
  if (const auto n = doc_.trailer().get_int("Size"); n && *n > 0) {
    size_ = static_cast<std::uint64_t>(*n);
  }
  for (const auto& [n, entry] : doc_.xref().entries) {
    size_ = std::max(size_, std::uint64_t{n} + 1);
    if (entry.type == XRefEntryType::Compressed && !doc_.dirty_objects().contains(n) &&
        doc_.dirty_objects().contains(static_cast<std::uint32_t>(entry.field1))) {
      return Error{ErrorCode::SyntaxError, prev,
                   "An unchanged object still needs the edited object stream"};
    }
  }
  trailer_.set("Prev", integer(prev));
  const auto skip = [](CosRef) {};
  auto status = scan(CosObject::make_dict(trailer_), doc_.limits(), skip);
  if (!status) {
    return status.error();
  }
  for (const auto n : doc_.dirty_objects()) {
    const auto& entry = doc_.xref().entries.at(n);
    if (entry.type == XRefEntryType::Free) {
      rows_[n] = entry;
      continue;
    }
    const auto ref = reference(n, entry);
    auto value = prepare(doc_, ref, opts_.stream_compression);
    if (!value) {
      return value.error();
    }
    status = scan(value.value(), doc_.limits(), skip);
    if (!status) {
      return status.error();
    }
    status = emit(ref, std::move(value.value()));
    if (!status) {
      return status.error();
    }
  }
  // A hybrid's primary section is classic even when a supplement is binary.
  return finish(!ByteReader(original, prev).starts_with("xref"));
}

Result<void> Writer::Revision::classic() {
  if (std::cmp_greater(out_.size(), 9'999'999'999ULL)) {
    return Error{ErrorCode::ContainerLimitExceeded, out_.size(),
                 "Classic xref offset exceeds ten digits"};
  }
  append("xref\n");
  sections(rows_, [this](auto it, auto end, std::size_t count) {
    append(std::to_string(it->first) + " " + std::to_string(count) + "\n");
    for (; it != end; ++it) {
      const auto& entry = it->second;
      const auto offset = std::to_string(entry.field1);
      const auto generation = std::to_string(entry.field2);
      append(std::string(10 - offset.size(), '0') + offset + " " +
             std::string(5 - generation.size(), '0') + generation +
             (entry.type == XRefEntryType::InUse ? " n \n" : " f \n"));
    }
  });
  append("trailer\n");
  append(cos::serialize_object(CosObject::make_dict(std::move(trailer_)), syntax_));
  append("\n");
  return {};
}

Result<void> Writer::Revision::binary(std::uint32_t number, bool fixed_size) {
  // Include this stream's own location in the rows before encoding them.
  rows_[number] = {XRefEntryType::InUse, out_.size(), 0};
  const unsigned w1 = !fixed_size && std::in_range<std::uint32_t>(out_.size()) ? 4U : 8U;
  const bool wide_index =
      std::ranges::any_of(rows_, [](const auto& pair) { return pair.second.field2 > 65535; });
  const unsigned w2 = wide_index ? 4U : 2U;
  // Flate first expands to the predictor rows, including one PNG tag per row.
  if (rows_.size() > doc_.limits().max_decompressed_bytes / (2U + w1 + w2)) {
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "Xref stream exceeds decode limit"};
  }
  CosArray index;
  sections(rows_, [&](auto it, auto, std::size_t count) {
    index.elements.push_back(integer(it->first));
    index.elements.push_back(integer(count));
  });
  if (index.elements.size() > doc_.limits().max_container_elements) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many xref subsections"};
  }
  Bytes data;
  data.reserve(rows_.size() * (1U + w1 + w2));
  for (const auto& [n, row] : rows_) {
    data.push_back(static_cast<std::byte>(row.type));
    big_endian(data, row.field1, w1);
    big_endian(data, row.field2, w2);
  }
  trailer_.set("Type", CosObject::make_name("XRef"));
  trailer_.set("W", CosObject::make_array({{integer(1), integer(w1), integer(w2)}}));
  trailer_.set("Index", CosObject::make_array(std::move(index)));
  if (fixed_size) {
    // Part 3 precedes the objects it indexes. Fixed-width, unfiltered rows
    // make its size independent of the final object and hint stream offsets.
    return stream_object({number, 0}, std::move(trailer_), data);
  }
  CosDict params;
  params.set("Predictor", integer(12));
  params.set("Columns", integer(1 + w1 + w2));
  auto parms = CosObject::make_dict(std::move(params));
  auto filter = CosObject::make_name("FlateDecode");
  auto compressed = doc_.codecs().encode_pipeline(data, filter, &parms);
  if (!compressed) {
    return compressed.error();
  }
  trailer_.set("Filter", std::move(filter));
  trailer_.set("DecodeParms", std::move(parms));
  trailer_.set("Length", integer(compressed.value().size()));
  return stream_object({number, 0}, std::move(trailer_), compressed.value());
}

Result<Bytes> Writer::Revision::finish(bool modern) {
  const auto offset = out_.size();
  std::uint32_t number = 0;
  if (modern) {
    auto next = allocate();
    if (!next) {
      return next.error();
    }
    number = next.value();
  }
  if (size_ > doc_.limits().max_object_count) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Trailer /Size exceeds object limit"};
  }
  trailer_.set("Size", CosObject::make_int(static_cast<std::int64_t>(size_)));
  update_id(trailer_, out_, rows_, opts_.deterministic_id);
  auto status = modern ? binary(number) : classic();
  if (!status) {
    return status.error();
  }
  append("startxref\n" + std::to_string(offset) + "\n%%EOF\n");
  return std::move(out_);
}

Result<std::vector<std::byte>> Writer::write(const Document& doc, const WriteOptions& opts) {
  if (opts.linearize) {
    return Linearizer::write_linearized(doc, opts);
  }
  return Revision(doc, opts).full();
}

Result<std::vector<std::byte>> Writer::write_incremental(const Document& doc,
                                                         const WriteOptions& opts) {
  if (opts.linearize) {
    return Error{ErrorCode::SyntaxError, 0, "Linearization requires a full rewrite"};
  }
  return Revision(doc, opts).incremental();
}

}  // namespace vellum::doc
