#include "vellum/doc/checker.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <set>
#include <string_view>
#include <unordered_set>
#include <utility>

#include "doc_util.hpp"
#include "object_crypto.hpp"

namespace vellum::doc {
namespace {

using cos::CosDict;
using cos::CosObject;
using cos::CosRef;
using Severity = CheckIssue::Severity;
using Owner = std::optional<CosRef>;

Owner reference(const CosDict& dict, std::string_view key) {
  const auto* value = dict.get(key);
  return value ? value->as_ref() : std::nullopt;
}

bool valid_box(const Document& doc, const CosObject& box) {
  const auto* array = box.as_array();
  if (!array || array->elements.size() != 4) {
    return false;
  }
  return std::ranges::all_of(array->elements, [&doc](const auto& item) {
    auto direct = doc.dereference(item);
    const auto number = direct ? direct.value().as_number() : std::nullopt;
    return number && std::isfinite(*number);
  });
}

// An unrelated edit clears the object cache. Compare the contents of the
// re-parsed /CF and named filter dictionaries, not their storage addresses.
bool same_parameter(const CosObject* actual, const CosObject* expected, unsigned levels = 2) {
  if (!actual || !expected) {
    return actual == expected;
  }
  if (actual->storage() == expected->storage()) {
    return true;
  }
  const auto* a = actual->as_dict();
  const auto* b = expected->as_dict();
  if (!levels || !a || !b || a->entries.size() != b->entries.size()) {
    return false;
  }
  std::map<std::string_view, const CosObject*> fields;
  for (const auto& [key, value] : b->entries) {
    fields.emplace(key, &value);
  }
  for (const auto& [key, value] : a->entries) {
    const auto it = fields.find(key);
    if (it == fields.end() || !same_parameter(&value, it->second, levels - 1)) {
      return false;
    }
  }
  return true;
}

}  // namespace

bool CheckReport::ok() const noexcept {
  return std::ranges::none_of(issues,
                              [](const auto& issue) { return issue.severity == Severity::Error; });
}

class Checker::Validation {
public:
  explicit Validation(const Document& doc) : doc_(doc) {}
  CheckReport run();

private:
  void issue(Owner ref, ErrorCode code, std::string message, Severity severity = Severity::Error);
  void failure(Owner ref, const Error& error);
  void check_file();
  void check_xref();
  void check_encryption();
  void check_pages();
  void enqueue(CosRef ref);
  void scan_dict(Owner owner, const CosDict& dict, bool reachable, std::size_t depth);
  void scan(Owner owner, const CosObject& value, bool reachable, std::size_t depth);
  void check_stream(CosRef ref, const cos::CosStream& stream);
  void check_object(CosRef ref, bool reachable);

  const Document& doc_;
  CheckReport report_;
  std::unordered_set<std::uint32_t> reached_;
  std::vector<CosRef> pending_;
  std::set<std::uint64_t> hint_offsets_;
};

void Checker::Validation::issue(Owner ref, ErrorCode code, std::string message, Severity severity) {
  // A repeated bad reference can occur in every element of every array.
  auto& issues = report_.issues;
  if (issues.size() < doc_.limits().max_container_elements) {
    issues.push_back({severity, code, ref, std::move(message)});
  } else if (issues.size() == doc_.limits().max_container_elements) {
    issues.push_back({Severity::Error,
                      ErrorCode::ContainerLimitExceeded,
                      {},
                      "Too many structural issues to report"});
  }
}

void Checker::Validation::failure(Owner ref, const Error& error) {
  if (error.code == ErrorCode::UnsupportedCodec) {
    issue(ref, error.code, "Skipped decoding: " + error.message, Severity::Warning);
  } else {
    issue(ref, error.code, error.message);
  }
}

void Checker::Validation::enqueue(CosRef ref) {
  if (reached_.insert(ref.obj_num).second) {
    pending_.push_back(ref);
  }
}

void Checker::Validation::check_file() {
  const auto data = doc_.original_bytes();
  if (data.empty()) {
    return;  // Document::create_empty has no physical file yet.
  }
  const auto header = cos::Parser::parse_header(data, ParseMode::Strict);
  if (!header) {
    failure({}, header.error());
  } else {
    const auto& version = header.value();
    if (!((version.major == 1 && version.minor <= 7) ||
          (version.major == 2 && version.minor == 0))) {
      issue({}, ErrorCode::InvalidHeader, "Invalid PDF version in header");
    }
  }
  if (!doc_.xref().used_recovery_scan) {
    const auto start = cos::Parser::find_startxref(data, ParseMode::Strict);
    if (!start || doc_.xref().xref_offsets.empty() ||
        start.value() != doc_.xref().xref_offsets.front()) {
      issue({}, ErrorCode::SyntaxError, "Invalid final startxref");
    }
    auto end = data.size();
    while (end && cos::is_pdf_whitespace(std::to_integer<std::uint8_t>(data[end - 1]))) {
      --end;
    }
    if (end < 5 || !ByteReader(data, end - 5).starts_with("%%EOF")) {
      issue({}, ErrorCode::UnexpectedEof, "Missing final %%EOF marker");
    }
  }

  // This statistic records the marker only. Linearizer::inspect validates
  // the layout. The parameter dictionary and hints are roots by byte offset.
  cos::Parser parser(ByteReader(data.first(std::min<std::size_t>(1024, data.size()))),
                     {ParseMode::Strict, doc_.limits()});
  const auto first = parser.parse_indirect_object();
  const auto* dict = first ? first.value().value.as_dict() : nullptr;
  const auto* marker = dict ? dict->get("Linearized") : nullptr;
  if (!marker || marker->as_number() != 1) {
    return;
  }
  report_.stats.is_linearized = true;
  if (doc_.live_entry(first.value().ref)) {
    enqueue(first.value().ref);
  }
  const auto* hints = dict->get("H");
  if (const auto* array = hints ? hints->as_array() : nullptr) {
    for (std::size_t i = 0; i < array->elements.size(); i += 2) {
      const auto offset = array->elements[i].as_int();
      if (offset && *offset > 0) {
        hint_offsets_.insert(static_cast<std::uint64_t>(*offset));
      }
    }
  }
}

void Checker::Validation::check_xref() {
  const auto& xref = doc_.xref();
  const auto& entries = xref.entries;
  const auto zero = entries.find(0);
  if (!xref.used_recovery_scan &&
      (zero == entries.end() || zero->second.type != XRefEntryType::Free)) {
    issue({}, ErrorCode::SyntaxError, "XRef object zero must be free");
  } else if (!xref.has_xref_streams && zero != entries.end() && zero->second.field2 != 65535) {
    issue({}, ErrorCode::SyntaxError, "Invalid generation for classic XRef object zero");
  }
  std::uint32_t highest = 0;
  for (const auto& [number, entry] : entries) {
    highest = std::max(highest, number);
    if (entry.type == XRefEntryType::InUse) {
      if (hint_offsets_.contains(entry.field1)) {
        enqueue({number, static_cast<std::uint16_t>(entry.field2)});
      }
      continue;
    }
    if (entry.type == XRefEntryType::Free && !entry.field1) {
      continue;
    }
    const auto target = std::in_range<std::uint32_t>(entry.field1)
                            ? entries.find(static_cast<std::uint32_t>(entry.field1))
                            : entries.end();
    if (entry.type == XRefEntryType::Free) {
      if (target == entries.end() || target->second.type != XRefEntryType::Free ||
          target->first == number) {
        issue({}, ErrorCode::SyntaxError,
              "Invalid XRef free-list link at " + std::to_string(number));
      }
    } else if (target != entries.end() && target->second.type == XRefEntryType::InUse) {
      // Object stream containers need no explicit COS reference.
      enqueue({target->first, static_cast<std::uint16_t>(target->second.field2)});
    }
  }
  const auto size = doc_.trailer().get_int("Size");
  if (!size || *size != static_cast<std::int64_t>(highest) + 1) {
    issue({}, ErrorCode::SyntaxError, "Trailer /Size does not match XRef object numbers",
          xref.used_recovery_scan ? Severity::Warning : Severity::Error);
  }
  // A valid list terminates with zero. All other links were checked above.
  auto free = zero;
  for (std::size_t hops = 0; free != entries.end() && free->second.field1; ++hops) {
    if (hops == entries.size()) {
      issue({}, ErrorCode::CycleDetected, "Cycle in XRef free list");
      break;
    }
    if (free->second.type != XRefEntryType::Free ||
        !std::in_range<std::uint32_t>(free->second.field1)) {
      break;
    }
    free = entries.find(static_cast<std::uint32_t>(free->second.field1));
  }
}

void Checker::Validation::check_encryption() {
  const auto* encrypt = doc_.trailer().get("Encrypt");
  const auto ref = reference(doc_.trailer(), "Encrypt");
  if (!encrypt && !doc_.is_encrypted()) {
    return;
  }
  if (!encrypt || !doc_.security_ || ref != doc_.encrypt_ref_) {
    issue(ref, ErrorCode::UnsupportedEncryption, "Missing or unauthenticated /Encrypt dictionary");
    return;
  }
  const auto* id = doc_.trailer().get("ID");
  const auto* array = id ? id->as_array() : nullptr;
  const auto* original = detail::first_id(&doc_.original_id_);
  if (!array || array->elements.size() != 2 || !array->elements[0].is_string() ||
      !array->elements[1].is_string() || !original ||
      array->elements[0].as_string()->bytes != original->bytes) {
    issue({}, ErrorCode::SyntaxError, "Invalid or changed encrypted document /ID");
  }

  // Opening authenticates the Standard dictionary, including the revision,
  // key lengths and /Perms. Edits must still match that authenticated state.
  auto current = doc_.dereference(*encrypt);
  const auto* dict = current ? current.value().as_dict() : nullptr;
  if (!dict) {
    issue(ref, ErrorCode::SyntaxError, "Invalid /Encrypt dictionary");
    return;
  }
  for (const auto key : {"Filter", "V", "R", "Length", "O", "U", "OE", "UE", "P", "Perms",
                         "EncryptMetadata", "CF", "StmF", "StrF", "EFF"}) {
    const auto* value = dict->get(key);
    const auto* expected = doc_.security_->dictionary().get(key);
    if (!same_parameter(value, expected)) {
      issue(ref, ErrorCode::UnsupportedEncryption, std::string("Changed /Encrypt entry /") + key);
    }
  }
}

void Checker::Validation::scan_dict(Owner owner, const CosDict& dict, bool reachable,
                                    std::size_t depth) {
  if (dict.entries.size() > doc_.limits().max_container_elements) {
    issue(owner, ErrorCode::ContainerLimitExceeded, "Too many dictionary entries");
    return;
  }
  std::set<std::string_view> keys;
  for (const auto& [key, value] : dict.entries) {
    if (!keys.insert(key).second) {
      issue(owner, ErrorCode::SyntaxError, "Duplicate dictionary key /" + key, Severity::Warning);
    }
    scan(owner, value, reachable, depth + 1);
  }
}

void Checker::Validation::scan(Owner owner, const CosObject& value, bool reachable,
                               std::size_t depth) {
  if (depth > doc_.limits().max_nesting_depth) {
    issue(owner, ErrorCode::NestingDepthExceeded, "Direct object nesting too deep");
    return;
  }
  if (const auto ref = value.as_ref()) {
    // resolve_object intentionally returns PDF null for stale references.
    // Distinguish those from a live indirect object whose value is null.
    if (!doc_.live_entry(*ref)) {
      issue(owner, ErrorCode::NotFound,
            "Dangling reference to " + std::to_string(ref->obj_num) + " " +
                std::to_string(ref->gen_num) + " R");
    } else if (reachable) {
      enqueue(*ref);
    }
  } else if (const auto* array = value.as_array()) {
    if (array->elements.size() > doc_.limits().max_container_elements) {
      issue(owner, ErrorCode::ContainerLimitExceeded, "Too many array elements");
      return;
    }
    for (const auto& item : array->elements) {
      scan(owner, item, reachable, depth + 1);
    }
  } else if (const auto* dict = value.as_dict()) {
    scan_dict(owner, *dict, reachable, depth);
  } else if (const auto* stream = value.as_stream()) {
    if (depth != 0) {
      issue(owner, ErrorCode::SyntaxError, "Streams must be indirect objects");
    }
    scan_dict(owner, stream->dict, reachable, depth);
  }
}

void Checker::Validation::check_stream(CosRef ref, const cos::CosStream& stream) {
  ++report_.stats.stream_count;
  // Compare the declared size with the physical (possibly encrypted) slice,
  // never with the decrypted or decoded byte count.
  auto length = detail::lookup(doc_, stream.dict, "Length");
  const auto bytes = length ? length.value().as_int() : std::nullopt;
  if (!bytes || !std::cmp_equal(*bytes, stream.raw_length) ||
      (!stream.owned_data.empty() && stream.raw_length != stream.owned_data.size())) {
    issue(ref, ErrorCode::InvalidStreamLength, "Invalid stream /Length");
  } else if (!doc_.modified_objects().contains(ref.obj_num)) {
    // Lenient parsing may have skipped additional whitespace or comments.
    // At most one EOL may intervene before the endstream keyword.
    ByteReader tail(doc_.original_bytes(), stream.raw_offset);
    if (tail.skip(stream.raw_length)) {
      if (tail.peek() == '\r') {
        tail.skip(1);
      }
      if (tail.peek() == '\n') {
        tail.skip(1);
      }
      if (!tail.starts_with("endstream")) {
        issue(ref, ErrorCode::InvalidStreamLength, "Stream /Length does not match endstream");
      }
    }
  }
  // Both paths check raw slice bounds, decrypt, and apply the filter pipeline.
  if (stream.dict.get_name("Type") == "ObjStm") {
    auto status = doc_.validate_object_stream(ref);
    if (!status) {
      failure(ref, status.error());
    }
  } else {
    auto decoded = doc_.decode_stream(stream);
    if (!decoded) {
      failure(ref, decoded.error());
    }
  }
}

void Checker::Validation::check_object(CosRef ref, bool reachable) {
  // The resolver checks the exact object header or compressed owner/index.
  auto object = doc_.resolve_object(ref);
  if (!object) {
    failure(ref, object.error());
    return;
  }
  const auto& value = object.value();
  if (const auto* stream = value.as_stream()) {
    check_stream(ref, *stream);
    if (stream->dict.get_name("Type") == "XRef") {
      // An imported graph has no active physical xref stream. As with older
      // revisions on disk, its historical trailer may reference deleted objects.
      // Always validate the effective trailer separately.
      const auto& offsets = doc_.xref().xref_offsets;
      if (doc_.original_bytes().empty() ||
          (!doc_.modified_objects().contains(ref.obj_num) &&
           std::ranges::find(offsets, doc_.xref().entries.at(ref.obj_num).field1) != offsets.end())) {
        return;
      }
    }
  } else if (value.is_ref()) {
    auto target = doc_.dereference(CosObject(ref));
    if (!target) {
      failure(ref, target.error());
    }
  }
  scan(ref, value, reachable, 0);
  if (!reachable) {
    issue(ref, ErrorCode::None, "Unused indirect object", Severity::Warning);
  }
}

void Checker::Validation::check_pages() {
  const auto root = reference(doc_.trailer(), "Root");
  if (!root) {
    issue({}, ErrorCode::SyntaxError, "Missing or invalid trailer /Root reference");
    return;
  }
  const auto catalog = doc_.resolve_object(*root);
  const auto* dict = catalog ? catalog.value().as_dict() : nullptr;
  if (!dict || dict->get_name("Type") != "Catalog") {
    issue(root, ErrorCode::SyntaxError, "Trailer /Root must reference a /Catalog dictionary");
    return;
  }
  const auto pages = reference(*dict, "Pages");
  if (!pages) {
    issue(root, ErrorCode::SyntaxError, "Missing or invalid catalog /Pages reference");
    return;
  }
  // Post-order traversal counts actual descendants even when a child's
  // /Count is wrong. Keep only the current path's inherited state.
  struct Frame {
    CosRef ref;
    CosObject kids;
    std::optional<std::int64_t> count;
    std::size_t start;
    bool media;
    std::size_t next = 0;
  };
  std::vector<Frame> path;
  std::set<CosRef> seen;
  auto& total = report_.stats.page_count;
  auto enter = [&](CosRef ref) {
    if (path.size() > doc_.limits().max_nesting_depth) {
      issue(ref, ErrorCode::NestingDepthExceeded, "Page tree depth exceeded");
      return;
    }
    if (!seen.insert(ref).second) {
      issue(ref, ErrorCode::CycleDetected, "Cycle or repeated child in page tree /Kids");
      return;
    }
    auto object = doc_.resolve_object(ref);
    const auto* node = object ? object.value().as_dict() : nullptr;
    if (!node) {
      issue(ref, ErrorCode::SyntaxError, "Expected page tree dictionary");
      return;
    }
    if (path.empty() ? node->contains("Parent") : reference(*node, "Parent") != path.back().ref) {
      issue(ref, ErrorCode::SyntaxError, "Incorrect page tree /Parent reference");
    }
    bool media = !path.empty() && path.back().media;
    auto box = detail::lookup(doc_, *node, "MediaBox");
    if (!box || !box.value().is_null()) {
      media = box && valid_box(doc_, box.value());
      if (!media) {
        issue(ref, ErrorCode::SyntaxError, "Invalid /MediaBox coordinates");
      }
    }
    const auto type = node->get_name("Type");
    if (type == "Page" && !path.empty()) {
      ++total;
      if (!media && box && box.value().is_null()) {
        issue(ref, ErrorCode::SyntaxError, "Page has no direct or inherited /MediaBox");
      }
    } else if (type == "Pages") {
      auto kids = detail::lookup(doc_, *node, "Kids");
      const auto* array = kids ? kids.value().as_array() : nullptr;
      if (!array) {
        issue(ref, ErrorCode::SyntaxError, "Missing or invalid /Pages /Kids array");
        return;
      }
      if (array->elements.size() > doc_.limits().max_container_elements ||
          array->elements.size() > doc_.limits().max_object_count) {
        issue(ref, ErrorCode::ContainerLimitExceeded, "Page tree /Kids limit exceeded");
        return;
      }
      auto count = detail::lookup(doc_, *node, "Count");
      path.push_back({ref, std::move(kids.value()), count ? count.value().as_int() : std::nullopt,
                      total, media});
    } else {
      issue(ref, ErrorCode::SyntaxError, "Invalid /Type in page tree");
    }
  };
  enter(*pages);
  while (!path.empty()) {
    auto& frame = path.back();
    const auto& kids = frame.kids.as_array()->elements;
    if (frame.next == kids.size()) {
      const auto actual = total - frame.start;
      if (!frame.count || !std::cmp_equal(*frame.count, actual)) {
        issue(frame.ref, ErrorCode::SyntaxError,
              "Incorrect /Pages /Count, expected " + std::to_string(actual));
      }
      path.pop_back();
    } else if (seen.size() >= doc_.limits().max_object_count) {
      issue(frame.ref, ErrorCode::ContainerLimitExceeded, "Page tree object limit exceeded");
      break;
    } else if (const auto child = kids[frame.next++].as_ref()) {
      enter(*child);
    } else {
      issue(frame.ref, ErrorCode::SyntaxError, "Page tree /Kids must contain indirect references");
    }
  }
}

CheckReport Checker::Validation::run() {
  report_.stats.used_recovery_scan = doc_.xref().used_recovery_scan;
  report_.stats.is_encrypted = doc_.is_encrypted();
  check_file();
  check_xref();
  check_encryption();
  // Reachability follows all trailer entries, including /Info and /Encrypt.
  // Cycles such as /Parent and /Kids are normal in the general object graph.
  scan_dict({}, doc_.trailer(), true, 0);
  while (!pending_.empty()) {
    const auto ref = pending_.back();
    pending_.pop_back();
    check_object(ref, true);
  }
  const auto numbers = doc_.object_numbers();
  report_.stats.object_count = numbers.size();
  for (const auto number : numbers) {
    if (!reached_.contains(number)) {
      const auto& entry = doc_.xref().entries.at(number);
      const auto generation = entry.type == XRefEntryType::Compressed ? 0U : entry.field2;
      check_object({number, static_cast<std::uint16_t>(generation)}, false);
    }
  }
  check_pages();
  // Resolution is lazy, so include diagnostics only after visiting everything.
  for (const auto& diagnostic : doc_.diagnostics()) {
    issue({}, ErrorCode::SyntaxError,
          diagnostic.message + " (offset " + std::to_string(diagnostic.offset) + ")",
          Severity::Warning);
  }
  return std::move(report_);
}

CheckReport Checker::check(const Document& doc) {
  return Validation(doc).run();
}

}  // namespace vellum::doc
