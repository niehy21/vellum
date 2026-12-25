#include "vellum/doc/signature.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <limits>
#include <map>
#include <set>
#include <string_view>
#include <utility>

#include "acroform_internal.hpp"
#include "cms.hpp"
#include "doc_util.hpp"
#include "vellum/doc/acroform.hpp"
#include "vellum/doc/pages.hpp"
#include "writer_internal.hpp"

namespace vellum::doc {
namespace {

using cos::CosArray;
using cos::CosDict;
using cos::CosObject;
using cos::CosRef;
using View = std::span<const std::byte>;
using Bytes = std::vector<std::byte>;

Error invalid(std::string message) {
  return {ErrorCode::SyntaxError, 0, std::move(message)};
}

bool supported(std::string_view sub_filter) {
  return sub_filter == "adbe.pkcs7.detached" || sub_filter == "ETSI.CAdES.detached" ||
         sub_filter == "adbe.pkcs7.sha1";
}

Result<void> check_signature(const Document& doc, const CosDict& dict, const detail::Trust& trust,
                             SignatureInfo& info) {
  info.filter = dict.get_name("Filter").value_or("");
  info.sub_filter = dict.get_name("SubFilter").value_or("");
  for (auto [key, dest] : {std::pair{"Name", &info.signer_name},
                           {"M", &info.signing_time},
                           {"Reason", &info.reason},
                           {"Location", &info.location}}) {
    auto text = detail::text_field(doc, dict, key);
    if (!text) {
      info.issues.push_back(text.error().message);
    } else if (text.value()) {
      *dest = std::move(*text.value());
    }
  }
  const auto* range = dict.get("ByteRange");
  if (!range || !range->is_array() || range->as_array()->elements.size() != 4) {
    return invalid("Expected four integers in /ByteRange");
  }
  for (std::size_t i = 0; i < 4; ++i) {
    auto value = range->as_array()->elements[i].as_int();
    if (!value || *value < 0) {
      return invalid("Invalid /ByteRange integer");
    }
    info.byte_range[i] = static_cast<std::uint64_t>(*value);
  }
  const auto file = doc.original_bytes();
  const auto [start, length, resume, tail] = info.byte_range;
  if (start != 0 || length >= resume || resume > file.size() || !tail ||
      tail > file.size() - resume) {
    return invalid("Invalid or overlapping /ByteRange segments");
  }

  // Match the actual token retained by the parser, including both delimiters.
  // A second, identical string elsewhere in this object is not interchangeable.
  const auto* contents = dict.get("Contents");
  const auto* token = contents ? contents->as_string() : nullptr;
  if (!token || !token->is_hex || token->token_offset != length) {
    return invalid("/ByteRange gap does not start at the /Contents hex string");
  }
  const auto offset = static_cast<std::size_t>(resume);
  cos::Lexer lexer(ByteReader(file.first(offset), token->token_offset),
                   {ParseMode::Strict, doc.limits()});
  auto actual = lexer.next_token();
  if (!actual || actual.value().kind != cos::TokenKind::HexString ||
      actual.value().text != token->bytes || !lexer.reader().at_eof() ||
      file[offset - 1] != std::byte{'>'}) {
    return invalid("/ByteRange gap does not match the exact /Contents token");
  }
  info.byte_range_valid = true;
  info.covers_whole_document = tail == file.size() - offset;
  if (!supported(info.sub_filter)) {
    return invalid("Unsupported signature /SubFilter");
  }
  return detail::verify_cms(std::as_bytes(std::span(token->bytes)), file.first(token->token_offset),
                            file.subspan(offset, static_cast<std::size_t>(tail)), doc.limits(),
                            trust, info);
}

// AcroForm supplies qualified names and inherited attributes. Also inspect
// standalone dictionaries (including document permissions and orphan fields).
class Signatures {
public:
  Signatures(const Document& doc, const detail::Trust& trust) : doc_(doc), trust_(trust) {}

  Result<std::vector<SignatureInfo>> read() {
    auto fields = detail::signature_fields(doc_);
    if (!fields) {
      return fields.error();
    }
    for (auto& field : fields.value()) {
      if (auto result = add(field.value, std::move(field.name)); !result) {
        return result.error();
      }
    }
    for (auto number : doc_.object_numbers()) {
      const auto& entry = doc_.xref().entries.at(number);
      const auto gen = entry.type == XRefEntryType::Compressed ? 0U : entry.field2;
      auto value = doc_.resolve_object({number, static_cast<std::uint16_t>(gen)});
      if (!value) {
        return value.error();
      }
      if (auto result = scan(value.value(), 0); !result) {
        return result.error();
      }
    }
    return std::move(infos_);
  }

private:
  Result<void> add(const CosObject& value, std::string name) {
    const auto* dict = value.as_dict();
    if (dict) {
      auto [it, inserted] = seen_.try_emplace(dict, infos_.size());
      if (!inserted) {
        if (infos_[it->second].field_name.empty()) {
          infos_[it->second].field_name = std::move(name);
        }
        return {};
      }
    }
    if (infos_.size() >= doc_.limits().max_container_elements) {
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many PDF signatures"};
    }
    auto& info = infos_.emplace_back();
    info.field_name = std::move(name);
    if (!dict) {
      info.issues.emplace_back(value.is_null() ? "Unsigned signature field"
                                               : "Invalid signature field /V");
    } else if (auto status = check_signature(doc_, *dict, trust_, info); !status) {
      info.issues.push_back(status.error().message);
    }
    return {};
  }

  Result<void> scan(const CosObject& value, std::size_t depth) {
    if (depth > doc_.limits().max_nesting_depth) {
      return Error{ErrorCode::NestingDepthExceeded, 0, "Signature scan nesting limit exceeded"};
    }
    if (const auto* dict = value.as_dict()) {
      if (dict->get_name("Type") == "Sig") {
        return add(value, {});
      }
      if (dict->get_name("FT") == "Sig" && dict->contains("V")) {
        auto sig = detail::lookup(doc_, *dict, "V");
        if (!sig) {
          return sig.error();
        }
        if (sig.value().is_dict()) {
          auto name = detail::text_field(doc_, *dict, "T");
          if (!name) {
            return name.error();
          }
          if (auto status = add(sig.value(), name.value().value_or("")); !status) {
            return status;
          }
        }
      }
      for (const auto& entry : dict->entries) {
        if (entry.value.is_dict() || entry.value.is_array()) {
          if (auto status = scan(entry.value, depth + 1); !status) {
            return status;
          }
        }
      }
    } else if (const auto* array = value.as_array()) {
      for (const auto& element : array->elements) {
        if (element.is_dict() || element.is_array()) {
          if (auto status = scan(element, depth + 1); !status) {
            return status;
          }
        }
      }
    }
    return {};
  }

  const Document& doc_;
  const detail::Trust& trust_;
  std::map<const CosDict*, std::size_t> seen_;
  std::vector<SignatureInfo> infos_;
};

std::string utc_text(std::chrono::sys_seconds time) {
  using namespace std::chrono;
  const auto date = floor<days>(time);
  const year_month_day ymd(date);
  const hh_mm_ss clock(time - date);
  auto digits = [](auto number, std::size_t width = 2) {
    const auto text = std::to_string(number);
    return std::string(width - std::min(text.size(), width), '0') + text;
  };
  return digits(int(ymd.year()), 4) + digits(unsigned(ymd.month())) + digits(unsigned(ymd.day())) +
         digits(clock.hours().count()) + digits(clock.minutes().count()) +
         digits(clock.seconds().count()) + "Z";
}

// /M retains the supplied local date. CMS signingTime is always in UTC.
Result<std::string> signing_time(std::string_view text) {
  using namespace std::chrono;
  if (text.empty()) {
    return utc_text(floor<seconds>(system_clock::now()));
  }
  if (text.starts_with("D:")) {
    text.remove_prefix(2);
  }
  if (text.size() < 14) {
    return invalid("Expected a full PDF signing date");
  }
  auto read = [&](std::size_t pos, std::size_t size = 2) {
    unsigned result = 0;
    const auto* first = text.data() + pos;
    const auto parsed = std::from_chars(first, first + size, result);
    return parsed.ec == std::errc{} && parsed.ptr == first + size ? result : 99999U;
  };
  const auto y = read(0, 4), m = read(4), d = read(6), h = read(8), min = read(10), s = read(12);
  if (y < 1 || y > 9999 || m > 12 || d > 31 || h > 23 || min > 59 || s > 59) {
    return invalid("Invalid PDF signing time");
  }
  const year_month_day date{year(static_cast<int>(y)), month(m), day(d)};
  if (!date.ok()) {
    return invalid("Invalid PDF signing date");
  }
  auto time = sys_days(date) + hours(h) + minutes(min) + seconds(s);
  const auto zone = text.substr(14);
  if (!zone.empty() && zone != "Z") {
    if ((zone.size() != 7 && zone.size() != 6) || (zone.front() != '+' && zone.front() != '-') ||
        zone[3] != '\'' || (zone.size() == 7 && zone[6] != '\'') || read(15) > 23 ||
        read(18) > 59) {
      return invalid("Invalid PDF signing time zone");
    }
    const auto delta = hours(read(15)) + minutes(read(18));
    time += zone.front() == '+' ? -delta : delta;
  }
  const auto result = utc_text(time);
  if (result.size() != 15 || result.starts_with("0000")) {
    return invalid("UTC year out of range");
  }
  return result;
}

Result<void> append_ref(Document& doc, CosDict& parent, std::string key, CosRef ref) {
  auto value = detail::lookup(doc, parent, key);
  if (!value) {
    return value.error();
  }
  const auto* original = value.value().as_array();
  if (!original && !value.value().is_null()) {
    return invalid("Expected array in /" + key);
  }
  CosArray array = original ? *original : CosArray{};
  if (array.elements.size() >= doc.limits().max_container_elements) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many entries in /" + key};
  }
  array.elements.emplace_back(ref);
  auto updated = CosObject::make_array(std::move(array));
  if (const auto* old = parent.get(key); old && old->is_ref()) {
    return doc.replace_object(*old->as_ref(), std::move(updated));
  }
  parent.set(std::move(key), std::move(updated));
  return {};
}

Result<void> add_widget(Document& doc, CosRef signature, const SignOptions& opts,
                        std::string_view common_name, std::string_view utc) {
  auto page = resolve_page(doc, opts.visible ? opts.visible->page_index : 0);
  const auto& requested = opts.field_name;
  if (!page) {
    return page.error();
  }
  const auto page_ref = page.value().info.ref;
  auto fields = list_form_fields(doc);
  if (!fields) {
    return fields.error();
  }
  std::set<std::string_view> names;
  for (const auto& field : fields.value()) {
    names.insert(field.qualified_name);
  }
  std::string name = requested;
  for (std::size_t suffix = 2; names.contains(name); ++suffix) {
    name = (requested == "Signature1" ? "Signature" : requested + "_") + std::to_string(suffix);
  }
  auto title = detail::encode_text(name, doc.limits().max_string_bytes);
  if (!title) {
    return title.error();
  }
  CosDict widget;
  widget.set("Type", CosObject::make_name("Annot"));
  widget.set("Subtype", CosObject::make_name("Widget"));
  widget.set("FT", CosObject::make_name("Sig"));
  widget.set("T", std::move(title.value()));
  widget.set("V", CosObject(signature));
  widget.set("P", CosObject(page_ref));
  widget.set("F", CosObject::make_int(132));  // Print, Locked
  if (opts.visible) {
    const auto box = page.value().info.crop_box.value_or(page.value().info.media_box);
    const auto [x0, y0, x1, y1] = opts.visible->rect;
    if (x0 < box.x0 || y0 < box.y0 || x1 > box.x1 || y1 > box.y1)
      return invalid("Signature rectangle outside visible page");
    auto appearance =
        detail::signature_appearance(doc, widget, page.value().info.rotate, opts, common_name, utc);
    if (!appearance)
      return appearance.error();
  } else {
    widget.set("Rect", CosObject::make_array({std::vector<CosObject>(4, CosObject::make_int(0))}));
  }
  auto ref = detail::allocate(doc, CosObject::make_dict(std::move(widget)));
  if (!ref) {
    return ref.error();
  }
  auto original = doc.resolve_object(page_ref);
  if (!original || !original.value().is_dict()) {
    return invalid("Expected an indirect signature page");
  }
  auto leaf = *original.value().as_dict();
  auto status = append_ref(doc, leaf, "Annots", ref.value());
  if (!status) {
    return status.error();
  }
  status = doc.replace_object(page_ref, CosObject::make_dict(std::move(leaf)));
  if (!status) {
    return status.error();
  }

  auto catalog = detail::catalog(doc);
  if (!catalog) {
    return catalog.error();
  }
  auto form = detail::optional_dict(doc, catalog.value(), "AcroForm");
  if (!form) {
    return form.error();
  }
  status = append_ref(doc, form.value(), "Fields", ref.value());
  if (!status) {
    return status.error();
  }
  auto flags = detail::lookup(doc, form.value(), "SigFlags");
  if (!flags) {
    return flags.error();
  }
  form.value().set("SigFlags", CosObject::make_int(flags.value().as_int().value_or(0) | 3));
  auto updated = CosObject::make_dict(std::move(form.value()));
  if (const auto* old = catalog.value().get("AcroForm"); old && old->is_ref()) {
    return doc.replace_object(*old->as_ref(), std::move(updated));
  }
  catalog.value().set("AcroForm", std::move(updated));
  return detail::replace_catalog(doc, std::move(catalog.value()));
}

constexpr std::int64_t kPlaceholder = std::numeric_limits<std::int64_t>::max();

Result<CosRef> make_signature(Document& doc, const SignOptions& opts, const std::string& utc,
                              const std::string& common_name) {
  CosDict sig;
  sig.set("Type", CosObject::make_name("Sig"));
  sig.set("Filter", CosObject::make_name("Adobe.PPKLite"));
  sig.set("SubFilter", CosObject::make_name(opts.sub_filter));
  const auto placeholder = CosObject::make_int(kPlaceholder);
  sig.set("ByteRange",
          CosObject::make_array({{CosObject::make_int(0), placeholder, placeholder, placeholder}}));
  sig.set("Contents", CosObject::make_string(std::string(opts.signature_slot_bytes, '\0'), true));
  sig.set("M", CosObject::make_string(opts.signing_time.starts_with("D:") ? opts.signing_time
                                                                          : "D:" + utc));
  for (auto [key, value] :
       {std::pair{"Name", opts.signer_name.empty() ? &common_name : &opts.signer_name},
        {"Reason", &opts.reason},
        {"Location", &opts.location}}) {
    if (value->empty()) {
      continue;
    }
    auto text = detail::encode_text(*value, doc.limits().max_string_bytes);
    if (!text) {
      return text.error();
    }
    sig.set(key, std::move(text.value()));
  }
  return detail::allocate(doc, CosObject::make_dict(std::move(sig)));
}

struct Slot {
  std::size_t begin, end;
};

Result<Slot> patch_ranges(Bytes& file, std::size_t object_offset, CosRef ref, std::size_t capacity,
                          const SecurityLimits& limits) {
  // Use the writer's own xref row and parse just the freshly emitted object.
  cos::Parser parser(ByteReader(file, object_offset), {ParseMode::Strict, limits});
  auto object = parser.parse_indirect_object();
  if (!object || object.value().ref != ref || !object.value().value.is_dict()) {
    return invalid("Cannot locate the new signature dictionary");
  }
  const auto& dict = *object.value().value.as_dict();
  const auto* contents = dict.get("Contents");
  const auto* token = contents ? contents->as_string() : nullptr;
  if (!token || !token->is_hex || token->bytes.size() != capacity ||
      token->token_offset < object_offset || token->token_offset >= file.size()) {
    return invalid("Missing signature slot");
  }
  const auto begin = token->token_offset;
  if (file.size() - begin < 2 || capacity > (file.size() - begin - 2) / 2) {
    return invalid("Truncated signature slot");
  }
  const auto end = begin + capacity * 2 + 2;
  if (file[end - 1] != std::byte{'>'}) {
    return invalid("Invalid signature slot");
  }
  const auto marker = std::to_string(kPlaceholder);
  const auto placeholder = "[0 " + marker + " " + marker + " " + marker + "]";
  auto* data = reinterpret_cast<char*>(file.data());
  const auto prefix = std::string_view(data + object_offset, begin - object_offset);
  const auto pos = prefix.find(placeholder);
  if (pos == prefix.npos) {
    return invalid("Missing /ByteRange placeholder");
  }
  auto* dest = data + object_offset + pos + 3;
  for (const auto value : {begin, end, file.size() - end}) {
    auto* last = dest + marker.size();
    auto converted = std::to_chars(dest, last, value);
    if (converted.ec != std::errc{}) {
      return invalid("Signature byte offset exceeds PDF integer range");
    }
    std::fill(converted.ptr, last, ' ');
    dest = last + 1;
  }
  return Slot{begin, end};
}

}  // namespace

Result<std::vector<SignatureInfo>> SignatureVerifier::verify_all(const Document& doc,
                                                                 const VerifyOptions& options) {
  using namespace std::chrono;
  detail::Trust trust{
      {}, options.use_os_trust, floor<seconds>(system_clock::now()).time_since_epoch().count()};
  if (!options.trust_anchors_pem.empty()) {
    auto anchors = detail::certificate_bundle(options.trust_anchors_pem, doc.limits());
    if (!anchors)
      return anchors.error();
    trust.anchors = std::move(anchors.value());
  }
  return Signatures(doc, trust).read();
}

SignOptions::~SignOptions() {
  for (auto* secret : {&key_pem_or_der, &password, &pkcs12})
    crypto::secure_zero(std::as_writable_bytes(std::span(*secret)));
}

Result<Bytes> SignatureSigner::sign_incremental(const Document& doc, const SignOptions& opts) {
  if (!supported(opts.sub_filter)) {
    return invalid("Unsupported signature /SubFilter");
  }
  if (opts.field_name.empty() || opts.field_name.find('.') != std::string::npos) {
    return invalid("Expected a nonempty partial signature field name without periods");
  }
  if (!opts.signature_slot_bytes || opts.signature_slot_bytes > doc.limits().max_string_bytes ||
      opts.signature_slot_bytes > (Bytes{}.max_size() - 2) / 2) {
    return Error{ErrorCode::StringLimitExceeded, 0, "Invalid signature slot size"};
  }
  auto utc = signing_time(opts.signing_time);
  if (!utc) {
    return utc.error();
  }
  auto identity = detail::signing_identity(opts, doc.limits());
  if (!identity)
    return identity.error();
  Document staged = doc;
  auto sig = make_signature(staged, opts, utc.value(), identity.value().leaf.subject_cn);
  if (!sig) {
    return sig.error();
  }
  auto status =
      add_widget(staged, sig.value(), opts, identity.value().leaf.subject_cn, utc.value());
  if (!status) {
    return status.error();
  }

  Writer::Revision revision(staged, {});
  auto output = revision.incremental();
  if (!output) {
    return output.error();
  }
  const auto offset = revision.object_offset(sig.value());
  if (!offset || *offset < doc.original_bytes().size()) {
    return invalid("Missing signature xref entry");
  }
  auto& file = output.value();
  auto slot = patch_ranges(file, *offset, sig.value(), opts.signature_slot_bytes, doc.limits());
  if (!slot) {
    return slot.error();
  }
  const auto [begin, end] = slot.value();
  auto cms = detail::sign_cms(View(file).first(begin), View(file).subspan(end), identity.value(),
                              opts, utc.value(), doc.limits());
  if (!cms) {
    return cms.error();
  }
  if (cms.value().size() > opts.signature_slot_bytes) {
    return Error{ErrorCode::StringLimitExceeded, begin, "CMS signature exceeds /Contents slot"};
  }
  constexpr std::string_view hex = "0123456789ABCDEF";
  auto pos = begin + 1;
  for (auto byte : cms.value()) {
    const auto octet = std::to_integer<unsigned>(byte);
    file[pos++] = static_cast<std::byte>(hex[octet >> 4U]);
    file[pos++] = static_cast<std::byte>(hex[octet & 15U]);
  }
  return std::move(output.value());
}

}  // namespace vellum::doc
