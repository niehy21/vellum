#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "doc_util.hpp"
#include "pdfa_fonts.hpp"
#include "vellum/content/content_stream.hpp"
#include "vellum/doc/attachments.hpp"
#include "vellum/doc/pdfa.hpp"
#include "vellum/doc/writer.hpp"
#include "xmp.hpp"

namespace vellum::doc {
namespace {

using cos::CosArray;
using cos::CosDict;
using cos::CosObject;
using cos::CosRef;
using Bytes = std::vector<std::byte>;
using View = std::span<const std::byte>;

// ICC v2.1 matrix/TRC display profile. The media white point is the native
// sRGB D65 white. The PCS illuminant and Bradford-adapted RGB colorants are
// D50. The three channels share one sampled IEC 61966-2-1 transfer curve.
Bytes srgb_profile() {
  constexpr std::uint32_t count = 9;
  Bytes data(132 + count * 12);
  auto u16 = [&](std::size_t pos, std::uint32_t n) {
    data[pos] = static_cast<std::byte>(n >> 8);
    data[pos + 1] = static_cast<std::byte>(n & 255);
  };
  auto u32 = [&](std::size_t pos, std::uint32_t n) {
    u16(pos, n >> 16);
    u16(pos + 2, n & 65535);
  };
  auto put = [&](std::size_t pos, std::string_view text) {
    std::ranges::copy(std::as_bytes(std::span(text)), data.data() + pos);
  };
  auto xyz = [&](std::size_t pos, double x, double y, double z) {
    for (double value : {x, y, z}) {
      u32(pos, static_cast<std::uint32_t>(std::lround(value * 65536.0)));
      pos += 4;
    }
  };
  u32(8, 0x02100000);
  put(12, "mntrRGB XYZ ");
  u16(24, 2026);
  u16(26, 1);
  u16(28, 1);
  put(36, "acsp");
  xyz(68, 0.9642, 1.0, 0.8249);
  u32(128, count);
  std::size_t index = 132;
  auto record = [&](std::string_view name, std::size_t start, std::size_t size) {
    put(index, name);
    u32(index + 4, static_cast<std::uint32_t>(start));
    u32(index + 8, static_cast<std::uint32_t>(size));
    index += 12;
  };
  auto tag = [&](std::string_view name, std::string_view type, std::size_t size) {
    const auto pos = data.size();
    record(name, pos, size);
    data.resize(pos + ((size + 3) & ~std::size_t{3}));
    put(pos, type);
    return pos + 8;
  };
  constexpr std::string_view label = "sRGB IEC61966-2.1";
  // textDescriptionType includes the empty Unicode and ScriptCode records.
  auto desc = tag("desc", "desc", 12 + label.size() + 1 + 8 + 70);
  u32(desc, static_cast<std::uint32_t>(label.size() + 1));
  put(desc + 4, label);
  constexpr std::string_view copyright = "Public domain";
  put(tag("cprt", "text", 8 + copyright.size() + 1), copyright);
  xyz(tag("wtpt", "XYZ ", 20), 0.95047, 1, 1.08883);
  xyz(tag("rXYZ", "XYZ ", 20), 0.4360747, 0.2225045, 0.0139322);
  xyz(tag("gXYZ", "XYZ ", 20), 0.3850649, 0.7168786, 0.0971045);
  xyz(tag("bXYZ", "XYZ ", 20), 0.1430804, 0.0606169, 0.7141733);
  constexpr std::uint32_t samples = 1024;
  constexpr auto length = 12 + 2 * samples;
  auto curve = tag("rTRC", "curv", length);
  record("gTRC", curve - 8, length);
  record("bTRC", curve - 8, length);
  u32(curve, samples);
  for (std::uint32_t i = 0; i < samples; ++i) {
    const double x = static_cast<double>(i) / (samples - 1);
    const double y = x <= 0.04045 ? x / 12.92 : std::pow((x + 0.055) / 1.055, 2.4);
    u16(curve + 4 + i * 2, static_cast<std::uint32_t>(std::lround(y * 65535)));
  }
  u32(0, static_cast<std::uint32_t>(data.size()));
  return data;
}

Result<void> set_intent(Document& draft) {
  auto root = detail::catalog(draft);
  if (!root)
    return root.error();
  CosDict profile;
  profile.set("N", CosObject::make_int(3));
  auto icc = detail::store_stream(draft, std::move(profile), srgb_profile());
  if (!icc)
    return icc.error();
  CosDict intent;
  intent.set("Type", CosObject::make_name("OutputIntent"));
  intent.set("S", CosObject::make_name("GTS_PDFA1"));
  intent.set("OutputConditionIdentifier", CosObject::make_string("sRGB IEC61966-2.1"));
  intent.set("Info", CosObject::make_string("sRGB IEC61966-2.1"));
  intent.set("DestOutputProfile", CosObject(icc.value()));
  auto ref = detail::allocate(draft, CosObject::make_dict(std::move(intent)));
  if (!ref)
    return ref.error();
  root.value().set("OutputIntents", CosObject::make_array({{CosObject(ref.value())}}));
  root.value().set("Version", CosObject::make_name("1.7"));
  return detail::replace_catalog(draft, std::move(root.value()));
}

Result<void> set_xmp(Document& draft) {
  auto metadata = read_metadata(draft);
  if (!metadata)
    return metadata.error();
  auto& fields = metadata.value();
  if (!fields.producer)
    fields.producer = "Vellum";
  auto old = read_xmp_metadata(draft);
  std::string_view xml;
  if (old && old.value().find("http://www.w3.org/1999/02/22-rdf-syntax-ns#") != std::string::npos &&
      detail::parse_xmp(old.value(), draft.limits()))
    xml = old.value();
  // Prefer the document's existing RDF packet, including namespace aliases,
  // private schemas, alternate languages and XMP-only standard fields.
  auto packet = detail::sync_xmp_packet(xml, fields, draft.limits(), true);
  if (!packet)
    return packet.error();
  if (packet.value().find("<?xpacket") == std::string::npos) {
    auto& body = packet.value();
    if (body.starts_with("\xef\xbb\xbf"))
      body.erase(0, 3);
    if (body.starts_with("<?xml ") && body.find("?>") != std::string::npos)
      body.erase(0, body.find("?>") + 2);
    body.insert(0, "<?xpacket begin=\"\xef\xbb\xbf\" id=\"W5M0MpCehiHzreSzNTczkc9d\"?>\n");
    body += "\n<?xpacket end=\"w\"?>";
  }
  if (auto status = write_metadata(draft, fields, false); !status)
    return status.error();
  return write_xmp_metadata(draft, packet.value());
}

Result<Bytes> flate(const Document& doc, View data) {
  return doc.codecs().encode_pipeline(data, CosObject::make_name("FlateDecode"), nullptr,
                                      doc.limits().max_decompressed_bytes);
}

// Decode only through the last LZW stage. A downstream DCT/JPX or fax
// codestream (and its DecodeParms) must survive byte for byte.
Result<bool> transcode(const Document& doc, CosDict& dict, View raw, Bytes& encoded) {
  auto filter = detail::lookup(doc, dict, "Filter");
  if (!filter)
    return filter.error();
  if (filter.value().is_null())
    return false;
  CosArray stages;
  if (const auto* array = filter.value().as_array())
    stages = *array;
  else
    stages.elements.push_back(filter.value());
  std::size_t cut = 0;
  for (std::size_t i = 0; i < stages.elements.size(); ++i) {
    auto value = doc.dereference(stages.elements[i]);
    if (!value)
      return value.error();
    if (const auto* name = value.value().as_name();
        name && (name->value == "LZWDecode" || name->value == "LZW"))
      cut = i + 1;
  }
  if (!cut)
    return false;
  auto params = detail::lookup(doc, dict, "DecodeParms");
  if (!params)
    return params.error();
  CosArray arguments;
  if (const auto* array = params.value().as_array())
    arguments = *array;
  else if (params.value().is_null())
    arguments.elements.resize(stages.elements.size());
  else
    arguments.elements.push_back(params.value());
  if (arguments.elements.size() != stages.elements.size())
    return Error{ErrorCode::SyntaxError, 0, "Misaligned /DecodeParms in LZW stream"};

  auto tail = [&](CosArray& array, CosObject first) {
    CosArray out;
    out.elements.push_back(std::move(first));
    for (auto i = cut; i < array.elements.size(); ++i)
      out.elements.push_back(std::move(array.elements[i]));
    array.elements.resize(cut);
    return out;
  };
  auto filters = tail(stages, CosObject::make_name("FlateDecode"));
  auto remaining = tail(arguments, {});
  CosDict prefix;
  prefix.set("Filter", CosObject::make_array(std::move(stages)));
  prefix.set("DecodeParms", CosObject::make_array(std::move(arguments)));
  auto plain = doc.decode_stream({std::move(prefix), 0, raw.size(), {raw.begin(), raw.end()}});
  if (!plain)
    return plain.error();
  auto result = flate(doc, plain.value());
  if (!result)
    return result.error();
  encoded = std::move(result.value());
  if (filters.elements.size() == 1) {
    dict.set("Filter", std::move(filters.elements.front()));
    detail::erase(dict, "DecodeParms");
  } else {
    dict.set("Filter", CosObject::make_array(std::move(filters)));
    dict.set("DecodeParms", CosObject::make_array(std::move(remaining)));
  }
  dict.set("Length", CosObject::make_int(static_cast<std::int64_t>(encoded.size())));
  return true;
}

Result<bool> transcode_inline(const Document& source, Bytes& content) {
  auto ops = content::parse_content_stream(content, {ParseMode::Strict, source.limits()},
                                           &source.codecs());
  if (!ops)
    return ops.error();
  bool modified = false;
  for (auto& op : ops.value()) {
    if (auto& image = op.inline_image) {
      Bytes encoded;
      auto changed = transcode(source, image->dict, image->raw_data, encoded);
      if (!changed)
        return changed.error();
      if (changed.value()) {
        image->raw_data = std::move(encoded);
        modified = true;
      }
    }
  }
  if (modified) {
    const auto text = content::serialize_content_ops(ops.value());
    if (text.size() > source.limits().max_decompressed_bytes)
      return Error{ErrorCode::DecompressionLimitExceeded, 0,
                   "Rewritten content exceeds byte limit"};
    const auto view = std::as_bytes(std::span(text));
    content.assign(view.begin(), view.end());
  }
  return modified;
}

class Rewrite {
public:
  Rewrite(const Document& source, Document& draft, const detail::FontReplacements& fonts)
      : source_(source), draft_(draft), fonts_(fonts) {}
  Result<void> run();

private:
  Result<bool> remove(const CosObject& value) const;
  Result<void> clean(CosObject& value, std::size_t depth = 0) const;
  Result<void> dictionary(CosDict& dict, std::size_t depth) const;
  Result<void> stream(CosRef ref, const cos::CosStream& input);
  Result<void> page(const ResolvedPage& page);
  const Document& source_;
  Document& draft_;
  const detail::FontReplacements& fonts_;
};

// Drop references to prohibited actions as well as their direct equivalents.
// Keeping the action with /S removed leaves a malformed trigger. A full
// garbage-collecting rewrite then discards orphaned scripts and file specs.
Result<bool> Rewrite::remove(const CosObject& value) const {
  auto target = source_.dereference(value);
  if (!target)
    return target.error();
  const auto* dict = target.value().as_dict();
  if (!dict)
    return false;
  if (dict->contains("JS"))
    return true;
  auto action = detail::lookup(source_, *dict, "S");
  if (!action)
    return action.error();
  const auto* name = action.value().as_name();
  if (!name)
    return false;
  const auto& kind = name->value;
  return kind == "JavaScript" || kind == "Launch" || kind == "Sound" || kind == "Movie" ||
         kind == "ResetForm" || kind == "ImportData" || kind == "Hide";
}

Result<void> Rewrite::dictionary(CosDict& dict, std::size_t depth) const {
  CosDict kept;
  kept.entries.reserve(dict.entries.size());
  for (auto& field : dict.entries) {
    if (field.key == "JavaScript" || field.key == "JS")
      continue;
    auto drop = remove(field.value);
    if (!drop)
      return drop.error();
    if (drop.value())
      continue;
    if (auto result = clean(field.value, depth + 1); !result)
      return result.error();
    kept.entries.push_back(std::move(field));
  }
  dict = std::move(kept);
  return {};
}

Result<void> Rewrite::clean(CosObject& value, std::size_t depth) const {
  if (depth > source_.limits().max_nesting_depth)
    return Error{ErrorCode::NestingDepthExceeded, 0, "PDF/A object nesting limit exceeded"};
  if (const auto* dict = value.as_dict()) {
    if (auto it = fonts_.find(dict); it != fonts_.end()) {
      value = it->second;
      return {};
    }
    auto copy = *dict;
    if (auto status = dictionary(copy, depth); !status)
      return status.error();
    value = CosObject::make_dict(std::move(copy));
  } else if (const auto* array = value.as_array()) {
    CosArray kept;
    kept.elements.reserve(array->elements.size());
    for (auto element : array->elements) {
      auto drop = remove(element);
      if (!drop)
        return drop.error();
      if (!drop.value()) {
        if (auto result = clean(element, depth + 1); !result)
          return result.error();
        kept.elements.push_back(std::move(element));
      }
    }
    value = CosObject::make_array(std::move(kept));
  }
  return {};
}

Result<void> Rewrite::stream(CosRef ref, const cos::CosStream& input) {
  auto copy = input;
  auto& dict = copy.dict;
  if (auto result = dictionary(dict, 0); !result)
    return result.error();
  if (!dict.contains("F")) {
    if (dict.get_name("Subtype") == "Form" || dict.get_int("PatternType") == 1) {
      auto data = source_.decode_stream(input);
      if (!data)
        return data.error();
      auto changed = transcode_inline(source_, data.value());
      if (!changed)
        return changed.error();
      if (changed.value()) {
        auto encoded = flate(source_, data.value());
        if (!encoded)
          return encoded.error();
        dict.set("Filter", CosObject::make_name("FlateDecode"));
        detail::erase(dict, "DecodeParms");
        return draft_.set_stream_data(ref, std::move(dict), std::move(encoded.value()), true);
      }
    }
    auto raw = source_.raw_stream_data(input);
    if (!raw)
      return raw.error();
    Bytes encoded;
    auto changed = transcode(source_, dict, raw.value(), encoded);
    if (!changed)
      return changed.error();
    if (changed.value())
      return draft_.set_stream_data(ref, std::move(dict), std::move(encoded), true);
  }
  return draft_.replace_object(ref, CosObject::make_stream(std::move(copy)));
}

// Page content can be split in the middle of a graphics operation. Parse
// the same concatenated stream as the interpreter. Replace only affected
// pages, without changing streams shared by other pages.
Result<void> Rewrite::page(const ResolvedPage& page) {
  auto bytes = page_content_bytes(source_, page.dict);
  if (!bytes)
    return bytes.error();
  auto changed = transcode_inline(source_, bytes.value());
  if (!changed)
    return changed.error();
  if (!changed.value())
    return {};
  auto encoded = flate(source_, bytes.value());
  if (!encoded)
    return encoded.error();
  CosDict dict;
  dict.set("Filter", CosObject::make_name("FlateDecode"));
  auto ref = detail::store_stream(draft_, std::move(dict), std::move(encoded.value()));
  if (!ref)
    return ref.error();
  auto target = draft_.resolve_object(page.info.ref);
  if (!target)
    return target.error();
  auto updated = *target.value().as_dict();
  updated.set("Contents", CosObject(ref.value()));
  return draft_.replace_object(page.info.ref, CosObject::make_dict(std::move(updated)));
}

Result<void> Rewrite::run() {
  for (auto number : source_.object_numbers()) {
    const auto& entry = source_.xref().entries.at(number);
    const CosRef ref{number, static_cast<std::uint16_t>(entry.field2)};
    auto object = source_.resolve_object(ref);
    if (!object)
      return object.error();
    if (const auto* input = object.value().as_stream()) {
      if (auto status = stream(ref, *input); !status)
        return status.error();
    } else {
      if (auto status = clean(object.value()); !status)
        return status.error();
      if (auto status = draft_.replace_object(ref, std::move(object.value())); !status)
        return status.error();
    }
  }
  auto pages = resolve_pages(source_);
  if (!pages)
    return pages.error();
  for (const auto& item : pages.value()) {
    if (auto status = page(item); !status)
      return status.error();
  }
  return {};
}

Result<Document> rewrite(const Document& doc) {
  WriteOptions options;
  options.object_streams = ObjectStreamMode::Disable;
  options.min_pdf_major = 1;
  options.min_pdf_minor = 7;
  options.decrypt = true;
  auto bytes = Writer::write(doc, options);
  if (!bytes)
    return bytes.error();
  return Document::open_copy(std::move(bytes.value()), {ParseMode::Strict, doc.limits()},
                             doc.codecs());
}

}  // namespace

Result<PdfAReport> convert_to_pdfa2b(Document& doc) {
  // Flatten object streams and remove encryption and prior revisions before
  // inspecting the effective graph. Keep the immutable input for references
  // and stream slices until the edited document has passed a strict reopen.
  auto source = rewrite(doc);
  if (!source)
    return source.error();
  auto draft = source.value();
  std::vector<CheckIssue> issues;
  const auto& header = source.value().summary().header;
  if (header.major != 1 || header.minor != 7) {
    issues.push_back({CheckIssue::Severity::Error,
                      ErrorCode::InvalidHeader,
                      {},
                      "[pdfa.version] Cannot safely downgrade a newer PDF version to 1.7"});
  }
  auto fonts = detail::archival_fonts(source.value(), draft, issues);
  if (!fonts)
    return fonts.error();
  if (auto status = Rewrite(source.value(), draft, fonts.value()).run(); !status)
    return status.error();
  if (auto status = set_intent(draft); !status)
    return status.error();
  if (auto status = set_xmp(draft); !status)
    return status.error();
  auto final = rewrite(draft);
  if (!final)
    return final.error();
  auto report = check_pdfa(final.value(), PdfAProfile::PdfA2b);
  if (!issues.empty()) {
    report.compliant = false;
    report.issues.insert(report.issues.begin(), issues.begin(), issues.end());
  }
  if (report.compliant)
    doc = std::move(final.value());
  return report;
}

}  // namespace vellum::doc
