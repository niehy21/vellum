#include "vellum/doc/optimizer.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <utility>

#include "../codec/area_sampling.hpp"
#include "../codec/codec_limits.hpp"
#include "doc_util.hpp"
#include "vellum/content/interpreter.hpp"
#include "vellum/crypto/primitives.hpp"
#include "vellum/doc/pages.hpp"
#include "writer_internal.hpp"

namespace vellum::doc {
namespace writer_detail {
namespace {

struct Extent {
  double width = 0;
  double height = 0;
};

// A structural sink deliberately visits every layer, even one currently
// invisible. Never size a shared image for just its first or smallest use.
class Placements final : public content::IContentSink {
public:
  std::map<CosRef, Extent> points;

  Result<void> scan(const Document& doc) {
    auto pages = resolve_pages(doc);
    if (!pages) {
      return pages.error();
    }
    for (const auto& page : pages.value()) {
      auto unit = detail::lookup(doc, page.dict, "UserUnit");
      if (!unit) {
        return unit.error();
      }
      unit_ = unit.value().as_number().value_or(1);
      if (!(unit_ > 0) || !std::isfinite(unit_)) {
        return Error{ErrorCode::SyntaxError, 0, "Invalid /UserUnit"};
      }
      budget_ = doc.limits().max_content_ops;
      auto status = content::ContentInterpreter::interpret_resolved_page(
          doc, page, *this, {.max_content_ops = budget_});
      if (!status) {
        return status.error();
      }
      if (page.dict.contains("Annots")) {
        status = appearances(doc, page.dict);
        if (!status) {
          return status.error();
        }
      }
    }
    return {};
  }

  void on_operator(const content::ContentOp&, const content::InterpreterState&) override {
    if (budget_) {
      --budget_;
    }
  }

  void on_xobject_image(std::string_view, CosRef ref, const CosStream&,
                        const content::InterpreterState& state) override {
    const auto& m = state.graphics.ctm;
    const double w = unit_ * std::hypot(m.a, m.b);
    const double h = unit_ * std::hypot(m.c, m.d);
    if (w > 0 && h > 0 && std::isfinite(w) && std::isfinite(h)) {
      auto& extent = points[ref];
      extent.width = std::max(w, extent.width);
      extent.height = std::max(h, extent.height);
    }
  }

private:
  double unit_ = 1;
  std::size_t budget_ = 0;

  // Widget appearance dictionaries can contain different images in each
  // state, including states which are not currently selected.
  Result<void> appearances(const Document& doc, const CosDict& page) {
    auto annots = detail::lookup(doc, page, "Annots");
    if (!annots) {
      return annots.error();
    }
    const auto* array = annots.value().as_array();
    if (!array) {
      return {};
    }
    auto resources = detail::optional_dict(doc, page, "Resources");
    if (!resources) {
      return resources.error();
    }
    auto remaining = doc.limits().max_container_elements;
    for (const auto& item : array->elements) {
      auto annot = doc.dereference(item);
      if (!annot) {
        return annot.error();
      }
      const auto* dictionary = annot.value().as_dict();
      if (!dictionary || !dictionary->contains("AP")) {
        continue;
      }
      auto ap = detail::lookup(doc, *dictionary, "AP");
      auto rect = detail::lookup(doc, *dictionary, "Rect");
      if (!ap || !rect) {
        return !ap ? ap.error() : rect.error();
      }
      const auto* states = ap.value().as_dict();
      const auto* coords = rect.value().as_array();
      if (!states || !coords || coords->elements.size() != 4) {
        continue;
      }
      std::array<double, 4> xy{};
      for (std::size_t i = 0; i < 4; ++i) {
        auto value = doc.dereference(coords->elements[i]);
        if (!value) {
          return value.error();
        }
        xy[i] = value.value().as_number().value_or(0);
      }
      const content::Rect box{std::min(xy[0], xy[2]), std::min(xy[1], xy[3]),
                              std::max(xy[0], xy[2]), std::max(xy[1], xy[3])};
      if (box.empty()) {
        continue;
      }
      const auto visit = [&](const CosObject& form) -> Result<void> {
        if (!remaining) {
          return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many annotation appearances"};
        }
        --remaining;
        return content::ContentInterpreter::interpret_appearance(
            doc, form, resources.value(), box, 1, *this, {.max_content_ops = budget_});
      };
      for (const auto key : {"N", "R", "D"}) {
        const auto* state = states->get(key);
        if (!state) {
          continue;
        }
        auto direct = doc.dereference(*state);
        if (!direct) {
          return direct.error();
        }
        if (const auto* choices = direct.value().as_dict()) {
          for (const auto& entry : choices->entries) {
            if (auto status = visit(entry.value); !status) {
              return status.error();
            }
          }
        } else if (direct.value().is_stream()) {
          if (auto status = visit(*state); !status) {
            return status.error();
          }
        }
      }
    }
    return {};
  }
};

bool safe_filter(const CosObject& filter) {
  const auto* name = filter.as_name();
  if (!name) {
    return false;
  }
  const std::string_view n = name->value;
  // Preserve fax, JBIG2 and filters with explicit encryption, custom
  // semantics or embedded opacity / color data (including JPX).
  return n == "FlateDecode" || n == "Fl" || n == "LZWDecode" || n == "LZW" || n == "DCTDecode" ||
         n == "DCT" || n == "ASCIIHexDecode" || n == "AHx" || n == "ASCII85Decode" || n == "A85" ||
         n == "RunLengthDecode" || n == "RL";
}

Result<bool> eligible_image(const Document& doc, const CosDict& dict) {
  if (dict.contains("SMask") || dict.contains("Mask") || dict.contains("Matte") ||
      dict.contains("Alternates") || dict.contains("SMaskInData") || dict.contains("F") ||
      (dict.contains("ImageMask") && dict.get("ImageMask")->as_bool() != false)) {
    return false;
  }
  auto filters = detail::lookup(doc, dict, "Filter");
  if (!filters) {
    return filters.error();
  }
  if (const auto* list = filters.value().as_array()) {
    for (const auto& f : list->elements) {
      auto direct = doc.dereference(f);
      if (!direct) {
        return direct.error();
      }
      if (!safe_filter(direct.value())) {
        return false;
      }
    }
    return true;
  }
  return filters.value().is_null() || safe_filter(filters.value());
}

CosObject encoded_stream(CosDict dict, std::string filter, Bytes bytes) {
  detail::erase(dict, "DecodeParms");
  detail::erase(dict, "DL");
  dict.set("Filter", CosObject::make_name(std::move(filter)));
  dict.set("Length", integer(bytes.size()));
  return CosObject::make_stream({std::move(dict), 0, bytes.size(), std::move(bytes)});
}

template <unsigned Channels>
Result<Bytes> resize(const Bytes& samples, std::uint32_t w, std::uint32_t h, std::uint32_t target_w,
                     std::uint32_t target_h, std::size_t limit) {
  const auto size = static_cast<std::size_t>(target_w) * target_h * Channels;
  if (size > limit || target_w > (limit - size) / sizeof(codec::detail::OpaqueSum<Channels>)) {
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "Optimizer image filter limit exceeded"};
  }
  Bytes output(size);
  codec::detail::area_sample<Channels, false>(reinterpret_cast<const std::uint8_t*>(samples.data()),
                                              w, h, reinterpret_cast<std::uint8_t*>(output.data()),
                                              target_w, target_h, 0, 0, target_w, target_h);
  return output;
}

Result<void> process_image(Optimization& job, CosObject& object, Extent size) {
  const auto& doc = job.doc;
  const auto& stream = *object.as_stream();
  const auto& dict = stream.dict;
  auto eligible = eligible_image(doc, dict);
  if (!eligible) {
    return eligible.error();
  }
  if (!eligible.value()) {
    return {};
  }
  auto space = detail::lookup(doc, dict, "ColorSpace");
  if (!space) {
    return space.error();
  }
  const auto* name = space.value().as_name();
  if (!name ||
      (name->value != "DeviceGray" && name->value != "DeviceRGB" && name->value != "DeviceCMYK")) {
    return {};
  }
  const unsigned channels = name->value == "DeviceGray" ? 1 : name->value == "DeviceRGB" ? 3 : 4;
  auto bits = detail::lookup(doc, dict, "BitsPerComponent");
  if (!bits) {
    return bits.error();
  }
  if (bits.value().as_int() != 8) {
    return {};
  }
  auto width = detail::lookup(doc, dict, "Width");
  auto height = detail::lookup(doc, dict, "Height");
  if (!width || !height) {
    return !width ? width.error() : height.error();
  }
  const auto cols = width.value().as_int().value_or(0);
  const auto rows = height.value().as_int().value_or(0);
  if (cols <= 0 || rows <= 0 || !std::in_range<std::uint32_t>(cols) ||
      !std::in_range<std::uint32_t>(rows)) {
    return Error{ErrorCode::SyntaxError, 0, "Invalid image dimensions"};
  }
  const auto w = static_cast<std::uint32_t>(cols);
  const auto h = static_cast<std::uint32_t>(rows);
  const auto target = [&](std::uint32_t pixels, double points) {
    if (!job.options.max_image_dpi || points == 0) {
      return pixels;
    }
    const double cap = std::round(points * job.options.max_image_dpi / 72.0);
    return static_cast<std::uint32_t>(std::clamp(cap, 1.0, static_cast<double>(pixels)));
  };
  const auto tw = target(w, size.width);
  const auto th = target(h, size.height);
  const bool scaled = tw < w || th < h;
  // Keep CMYK components in device space, never quantize a black plane
  // as if it were alpha or convert the image to RGB.
  const bool jpeg = job.options.jpeg && channels != 4 && tw <= 65535 && th <= 65535;
  if (!scaled && !jpeg) {
    return {};
  }
  const auto limit = doc.limits().max_decompressed_bytes;
  if (w > limit / h / channels || w > std::numeric_limits<std::uint64_t>::max() / h / 256) {
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "Image exceeds optimizer byte limit"};
  }
  auto samples = doc.decode_stream(stream);
  if (!samples) {
    return samples.error();
  }
  if (samples.value().size() != static_cast<std::size_t>(w) * h * channels) {
    return Error{ErrorCode::CodecError, 0, "Image sample count does not match dimensions"};
  }
  if (scaled) {
    if (channels == 1) {
      samples = resize<1>(samples.value(), w, h, tw, th, limit);
    } else if (channels == 3) {
      samples = resize<3>(samples.value(), w, h, tw, th, limit);
    } else {
      samples = resize<4>(samples.value(), w, h, tw, th, limit);
    }
    if (!samples) {
      return samples.error();
    }
  }
  CosDict params;
  if (jpeg) {
    params.set("Columns", integer(tw));
    params.set("Rows", integer(th));
    params.set("Colors", integer(channels));
    params.set("Quality", CosObject::make_int(job.options.jpeg_quality));
  }
  auto parms = CosObject::make_dict(std::move(params));
  auto data = doc.codecs().encode_pipeline(samples.value(),
                                           CosObject::make_name(jpeg ? "DCTEncode" : "FlateDecode"),
                                           jpeg ? &parms : nullptr, limit);
  if (!data) {
    return data.error();
  }
  if (!scaled && data.value().size() >= stream.raw_length) {
    // Recompression without a size benefit only adds generation loss.
    return {};
  }
  if (samples.value().size() > codec::detail::output_limit(data.value().size(), doc.limits())) {
    return Error{ErrorCode::DecompressionLimitExceeded, 0,
                 "Resampled image exceeds expansion limit"};
  }
  auto result = dict;
  result.set("Width", integer(tw));
  result.set("Height", integer(th));
  object = encoded_stream(std::move(result), jpeg ? "DCTDecode" : "FlateDecode",
                          std::move(data).value());
  ++job.stats.images_reencoded;
  if (scaled) {
    ++job.stats.images_downsampled;
  }
  return {};
}

// Compare dictionaries independently of spelling, key order and the physical
// length field. A hash hit is only a candidate until both values match.
std::string descriptor(const CosStream& stream) {
  auto dict = stream.dict;
  detail::erase(dict, "Length");
  return cos::serialize_object(CosObject::make_dict(std::move(dict)), {.sort_dict_keys = true});
}

Result<std::map<CosRef, CosRef>> duplicates(const Document& doc, const Graph& graph,
                                            bool images_only) {
  std::multimap<std::array<std::byte, 32>, CosRef> index;
  std::map<CosRef, CosRef> aliases;
  for (const auto& [ref, obj] : graph.objects) {
    const auto* stream = obj.value.as_stream();
    if (!stream || stream->dict.contains("F") ||
        (images_only && stream->dict.get_name("Subtype") != "Image")) {
      continue;
    }
    auto data = doc.raw_stream_data(*stream);
    if (!data) {
      return data.error();
    }
    const auto dict = descriptor(*stream);
    const auto key = crypto::sha256(bytes(dict), data.value());
    const auto [start, end] = index.equal_range(key);
    for (auto match = start; match != end; ++match) {
      const auto& previous = *graph.objects.at(match->second).value.as_stream();
      auto other = doc.raw_stream_data(previous);
      if (!other) {
        return other.error();
      }
      if (std::ranges::equal(data.value(), other.value()) && dict == descriptor(previous)) {
        aliases.emplace(ref, match->second);
        break;
      }
    }
    if (!aliases.contains(ref)) {
      index.emplace(key, ref);
    }
  }
  return aliases;
}

// Restrict key removal to owners where the key is a PDF attribute. A
// /Resources /XObject dictionary can legally use names such as /Metadata.
void strip(CosObject& object, const OptimizeOptions& options) {
  const auto* stream = object.as_stream();
  const auto* dict = stream ? &stream->dict : object.as_dict();
  if (!dict) {
    return;
  }
  const auto type = dict->get_name("Type");
  const bool page = type == "Page";
  const bool container =
      page || type == "Catalog" || (stream && dict->get_name("Subtype") == "Form");
  const bool metadata = options.strip_metadata && dict->contains("Metadata") &&
                        (stream || type || dict->contains("Subtype"));
  const bool thumb = options.strip_thumbnails && page && dict->contains("Thumb");
  const bool piece = options.strip_piece_info && container && dict->contains("PieceInfo");
  if (!metadata && !thumb && !piece) {
    return;
  }
  auto copy = *dict;
  if (metadata) {
    detail::erase(copy, "Metadata");
  }
  if (thumb) {
    detail::erase(copy, "Thumb");
  }
  if (piece) {
    detail::erase(copy, "PieceInfo");
  }
  if (stream) {
    auto changed = *stream;
    changed.dict = std::move(copy);
    object = CosObject::make_stream(std::move(changed));
  } else {
    object = CosObject::make_dict(std::move(copy));
  }
}

Result<void> compress(const Document& doc, CosObject& object) {
  const auto& stream = *object.as_stream();
  if (stream.dict.contains("Filter") || stream.dict.contains("F") ||
      stream.dict.get_name("Type") == "Metadata" || stream.raw_length <= 24 ||
      stream.raw_length > doc.limits().max_decompressed_bytes) {
    return {};
  }
  auto raw = doc.raw_stream_data(stream);
  if (!raw) {
    return raw.error();
  }
  auto data = doc.codecs().encode_pipeline(raw.value(), CosObject::make_name("FlateDecode"));
  if (!data) {
    return data.error();
  }
  // Account for the additional filter entry. Tiny or incompressible
  // streams are smaller as direct bytes.
  if (data.value().size() + 21 < raw.value().size() &&
      raw.value().size() <= codec::detail::output_limit(data.value().size(), doc.limits())) {
    object = encoded_stream(stream.dict, "FlateDecode", std::move(data).value());
  }
  return {};
}

std::size_t logical_objects(const Document& doc) {
  std::set<std::uint32_t> containers;
  const auto& xref = doc.xref();
  std::set<std::size_t> offsets(xref.xref_offsets.begin(), xref.xref_offsets.end());
  const auto encrypt = ref_for(doc.trailer(), "Encrypt");
  std::size_t count = 0;
  for (const auto& [number, entry] : xref.entries) {
    if (entry.type == XRefEntryType::Free || (encrypt && encrypt->obj_num == number)) {
      continue;
    }
    ++count;
    if (entry.type == XRefEntryType::Compressed) {
      containers.insert(static_cast<std::uint32_t>(entry.field1));
    } else if (offsets.contains(entry.field1)) {
      containers.insert(number);
    }
  }
  return count - std::min(count, containers.size());
}

}  // namespace

Result<void> Optimization::apply(Graph& graph, CosDict& trailer, bool collect) {
  if (options.strip_metadata) {
    detail::erase(trailer, "Info");
  }
  bool images = false;
  std::set<CosRef> masks;
  for (const auto& [ref, obj] : graph.objects) {
    const auto* stream = obj.value.as_stream();
    if (!stream || stream->dict.get_name("Subtype") != "Image") {
      continue;
    }
    images = true;
    for (const auto key : {"Mask", "SMask"}) {
      if (auto mask = ref_for(stream->dict, key)) {
        masks.insert(*mask);
      }
    }
  }

  Placements placements;
  if (images && options.max_image_dpi) {
    if (auto status = placements.scan(doc); !status) {
      return status.error();
    }
  }
  // Group exact copies before filtering. Otherwise a logo painted at
  // different scales on two pages would produce two independent encodings
  // and lose the chance to share the same highest-resolution stream.
  std::map<CosRef, CosRef> aliases;
  if (images && options.deduplicate && (options.max_image_dpi || options.jpeg)) {
    auto matches = duplicates(doc, graph, true);
    if (!matches) {
      return matches.error();
    }
    aliases = std::move(matches).value();
    for (const auto& [ref, target] : aliases) {
      auto& canonical = placements.points[target];
      const auto size = placements.points[ref];
      canonical.width = std::max(canonical.width, size.width);
      canonical.height = std::max(canonical.height, size.height);
      if (masks.contains(ref)) {
        masks.insert(target);
      }
      graph.objects.erase(ref);
    }
  }
  for (auto& [ref, obj] : graph.objects) {
    auto& object = obj.value;
    strip(object, options);
    const auto* stream = object.as_stream();
    if (!stream) {
      continue;
    }
    if (stream->dict.get_name("Subtype") == "Image" && !masks.contains(ref)) {
      const auto it = placements.points.find(ref);
      const auto extent = it != placements.points.end() ? it->second : Extent{};
      if (auto status = process_image(*this, object, extent); !status) {
        return status.error();
      }
    }
    if (auto status = compress(doc, object); !status) {
      return status.error();
    }
    if (const auto& current = *object.as_stream(); ref_for(current.dict, "Length")) {
      auto copy = current;
      copy.dict.set("Length", integer(copy.raw_length));
      object = CosObject::make_stream(std::move(copy));
    }
  }
  if (options.deduplicate) {
    auto matches = duplicates(doc, graph, false);
    if (!matches) {
      return matches.error();
    }
    // Two distinct source images may also become identical after resizing.
    // Collapse any new alias chains before the writer rewrites references.
    for (auto& [ref, target] : aliases) {
      if (auto it = matches.value().find(target); it != matches.value().end()) {
        target = it->second;
      }
    }
    aliases.merge(matches.value());
    stats.streams_deduplicated = aliases.size();
  }
  if (auto status = graph.compact(trailer, std::move(aliases), collect); !status) {
    return status.error();
  }
  const auto before = logical_objects(doc);
  stats.objects_removed = before - std::min(before, graph.objects.size());
  return {};
}

Result<Bytes> Optimization::run(const WriteOptions& write) {
  return Writer::Revision(doc, write).full(false, this);
}

}  // namespace writer_detail

Result<OptimizeResult> optimize_document(const Document& doc, const OptimizeOptions& options) {
  if (options.max_image_dpi < 0 || options.jpeg_quality < 50 || options.jpeg_quality > 95) {
    return Error{ErrorCode::SyntaxError, 0,
                 "Optimization requires nonnegative DPI and JPEG quality between 50 and 95"};
  }
  OptimizeResult result;
  if (doc.original_bytes().empty() || !doc.dirty_objects().empty() || doc.trailer_dirty()) {
    // Measure the current revision, including edits which haven't yet been saved.
    auto baseline = Writer::write(doc);
    if (!baseline) {
      return baseline.error();
    }
    result.stats.before_bytes = baseline.value().size();
  } else {
    result.stats.before_bytes = doc.original_bytes().size();
  }
  WriteOptions write;
  write.garbage_collect = options.garbage_collect || options.strip_metadata ||
                          options.strip_piece_info || options.strip_thumbnails;
  write.object_streams =
      options.object_streams ? ObjectStreamMode::Generate : ObjectStreamMode::Disable;
  writer_detail::Optimization pass{doc, options, result.stats};
  auto output = pass.run(write);
  if (!output) {
    return output.error();
  }
  result.bytes = std::move(output).value();
  result.stats.after_bytes = result.bytes.size();
  return result;
}

}  // namespace vellum::doc
