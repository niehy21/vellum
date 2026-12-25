#include <algorithm>
#include <bit>
#include <map>
#include <utility>
#include <variant>

#include "codec_limits.hpp"
#include "jbig2_symbols.hpp"
#include "vellum/codec/codec.hpp"

namespace vellum::codec {
namespace jbig2 {
namespace {

using Patterns = std::vector<Bitmap>;
using Segment = std::variant<std::monostate, Bitmap, Patterns, Dictionary, Huffman>;

struct Inputs : References {
  const Bitmap* reference = nullptr;
  const Patterns* patterns = nullptr;
};

Bitmap bitmap_data(Reader& in, Budget& budget, Coordinate w, Coordinate h, bool mmr,
                   const Template& coding) {
  Bitmap bitmap(budget, w, h);
  if (mmr) {
    bitmap.mmr(in);
  } else {
    MQ mq(arithmetic_data(in.rest()));
    Contexts stats;
    generic(bitmap, coding, mq, stats);
  }
  return bitmap;
}

Patterns pattern_dictionary(Reader& in, Budget& budget) {
  const unsigned flags = in.u8();
  require(flags < 8 && (!(flags & 1) || flags == 1), "Invalid JBIG2 pattern flags");
  const int w = in.u8(), h = in.u8();
  const Coordinate count = static_cast<Coordinate>(in.u32()) + 1;
  check_limit(std::cmp_less_equal(count, budget.elements), "Too many JBIG2 patterns");
  budget.objects(static_cast<std::size_t>(count));
  Template coding{flags >> 1};
  coding.at[0] = {-w, 0};
  const auto collective = bitmap_data(in, budget, w * count, h, (flags & 1) != 0, coding);
  Patterns patterns;
  for (Coordinate i = 0; i < count; ++i) {
    patterns.push_back(collective.crop(budget, i * w, 0, w, h));
  }
  return patterns;
}

Bitmap halftone(Reader& in, Budget& budget, Coordinate w, Coordinate h, const Patterns& patterns) {
  const unsigned flags = in.u8(), op = (flags >> 4) & 7;
  const bool mmr = (flags & 1) != 0;
  require(op <= 4 && !(mmr && (flags & 14)), "Invalid JBIG2 halftone flags");
  Template coding{(flags >> 1) & 3};
  if (coding.index >= 2) {
    coding.at[0] = {2, -1};
  }
  const Coordinate cols = in.u32(), rows = in.u32(), gx = in.i32(), gy = in.i32();
  const Coordinate rx = in.u16(), ry = in.u16();
  check_limit(cols && rows &&
                  std::cmp_less_equal(cols, budget.instances / static_cast<std::uint64_t>(rows)),
              "JBIG2 halftone grid too large");
  budget.instances -= static_cast<std::size_t>(cols * rows);
  const auto point = [&](Coordinate i, Coordinate j) {
    return std::pair{(gx + j * ry + i * rx) >> 8, (gy + j * rx - i * ry) >> 8};
  };
  Bitmap out(budget, w, h, (flags & 128) != 0);
  Bitmap skip;
  if (flags & 8) {
    skip = Bitmap(budget, cols, rows);
    for (Coordinate j = 0; j < rows; ++j) {
      for (Coordinate i = 0; i < cols; ++i) {
        const auto [x, y] = point(i, j);
        if (x >= w || y >= h || x + patterns.front().width <= 0 ||
            y + patterns.front().height <= 0) {
          skip.set(i, j, 1);
        }
      }
    }
  }
  // Annex C: one continuous arithmetic stream, or one EOFB per MMR plane.
  // Decode from the most significant bit down and undo Gray coding in place.
  const auto depth = std::bit_width(patterns.size() - 1);
  std::vector<Bitmap> planes;
  std::optional<MQ> mq;
  if (!mmr && depth) {
    mq.emplace(arithmetic_data(in.rest()));
  }
  Contexts stats;
  for (int bit = 0; bit < depth; ++bit) {
    Bitmap plane(budget, cols, rows);
    if (mmr) {
      plane.mmr(in, true);
    } else {
      generic(plane, coding, *mq, stats, skip.width ? &skip : nullptr);
    }
    if (!planes.empty()) {
      for (std::size_t i = 0; i < plane.data.size(); ++i) {
        plane.data[i] ^= planes.back().data[i];
      }
    }
    planes.push_back(std::move(plane));
  }
  for (Coordinate j = 0; j < rows; ++j) {
    for (Coordinate i = 0; i < cols; ++i) {
      if (skip.pixel(i, j)) {
        continue;
      }
      std::size_t index = 0;
      for (const auto& plane : planes) {
        index = (index << 1) | plane.pixel(i, j);
      }
      require(index < patterns.size(), "Invalid JBIG2 pattern index");
      const auto [x, y] = point(i, j);
      out.combine(budget, patterns[index], x, y, op);
    }
  }
  return out;
}

// 7.2.7 and 7.4.6.4. Skip the fixed header and AT coordinates before
// scanning. In particular zeroes inside region dimensions are not markers.
Bytes unknown_region(Reader& in, std::uint32_t& rows) {
  Reader probe(in.rest());
  probe.take(17);
  const auto flags = probe.u8();
  const bool mmr = (flags & 1) != 0;
  if (!mmr) {
    probe.take((flags & 6) ? 2 : 8);
  }
  const auto payload = probe.rest();
  std::uint32_t suffix = 0;
  for (std::size_t i = 0; i < payload.size(); ++i) {
    // Some PDF producers omit the redundant row-count trailer when the
    // declared height is exact. Only accept a byte-padded T.6 EOFB at the
    // end of the stream or directly before an end-of-stripe/page segment.
    if (mmr) {
      suffix = (suffix << 8) | std::to_integer<unsigned>(payload[i]);
      const int padding = std::countr_zero(suffix);
      if (padding < 8 && i >= 2 && ((suffix >> padding) & 0xffffff) == 0x001001) {
        const auto tail = payload.subspan(i + 1);
        if (tail.empty() || (tail.size() >= 11 && Reader(tail).u32() != 0 &&
                             ((std::to_integer<unsigned>(tail[4]) & 63) == 49 ||
                              (std::to_integer<unsigned>(tail[4]) & 63) == 50) &&
                             tail[5] == std::byte{0})) {
          return in.take(probe.position() + i + 1);
        }
      }
    }
    if (i == 0) {
      continue;
    }
    if (payload[i - 1] == (mmr ? std::byte{0} : std::byte{255}) &&
        payload[i] == (mmr ? std::byte{0} : std::byte{172})) {
      const auto region = in.take(probe.position() + i + 1);
      rows = in.u32();
      require(rows != 0, "Empty JBIG2 unknown-length region");
      return region;
    }
  }
  throw Error{ErrorCode::CodecError, in.position(), "Missing JBIG2 region terminator"};
}

class Decoder {
public:
  Decoder(const SecurityLimits& limits, std::size_t ceiling)
      : budget_(limits),
        ceiling_(ceiling),
        max_segments_(std::min(limits.max_container_elements, limits.max_object_count)) {}

  void parse(Bytes bytes, bool globals);
  std::vector<std::byte> finish();

private:
  Inputs references(Reader& in, std::uint32_t number);
  void page_info(Reader& in);
  void grow(Coordinate height);
  Segment region(Reader& in, unsigned type, const Inputs& refs, std::uint32_t actual_rows);
  Budget budget_;
  std::size_t ceiling_, max_segments_;
  std::map<std::uint32_t, Segment> segments_;
  Bitmap page_;
  std::uint32_t page_number_ = 0;
  unsigned flags_ = 0;
  Coordinate stripe_end_ = 0;
  bool unknown_ = false, ended_ = false;
};

Inputs Decoder::references(Reader& in, std::uint32_t number) {
  const unsigned first = in.u8();
  unsigned count = first >> 5;
  if (count == 7) {
    count = ((first & 31) << 24) | in.bits(24);
    in.take(count / 8 + 1);
  } else {
    require(count <= 4, "Reserved JBIG2 reference count");
  }
  budget_.objects(count);
  Inputs refs;
  for (unsigned i = 0; i < count; ++i) {
    const auto target = in.bits(number <= 256 ? 8 : number <= 65536 ? 16 : 32);
    const auto it = segments_.find(target);
    require(target < number && it != segments_.end(), "Missing JBIG2 segment reference");
    const auto& resource = it->second;
    if (const auto* dict = std::get_if<Dictionary>(&resource)) {
      refs.dictionaries.push_back(dict);
    } else if (const auto* table = std::get_if<Huffman>(&resource)) {
      refs.tables.push_back(table);
    } else if (const auto* bitmap = std::get_if<Bitmap>(&resource)) {
      require(!refs.reference, "Multiple JBIG2 refinement references");
      refs.reference = bitmap;
    } else if (const auto* patterns = std::get_if<Patterns>(&resource)) {
      require(!refs.patterns, "Multiple JBIG2 pattern references");
      refs.patterns = patterns;
    }
  }
  return refs;
}

void Decoder::grow(Coordinate height) {
  check_limit(height > 0 && std::cmp_less_equal(height, ceiling_ / page_.stride()),
              "JBIG2 page exceeds decoded byte limit");
  page_.grow(budget_, height, (flags_ & 4) != 0);
}

void Decoder::page_info(Reader& in) {
  page_.width = in.u32();
  const auto height = in.u32();
  require(page_.width && height, "Empty JBIG2 page");
  in.take(8);  // X and Y resolution
  flags_ = in.u8();
  const auto striping = in.u16();
  unknown_ = height == UINT32_MAX;
  require(!in.remaining() && !(flags_ & 128) && (!unknown_ || (striping & 0x8000)),
          "Invalid JBIG2 page information");
  if (!unknown_) {
    grow(height);
  }
}

Segment Decoder::region(Reader& in, unsigned type, const Inputs& refs, std::uint32_t actual_rows) {
  const Coordinate w = in.u32(), declared = in.u32(), x = in.u32(), y = in.u32();
  const unsigned op = in.u8();
  require(op <= 4 && actual_rows <= declared, "Invalid JBIG2 region header");
  const auto h = actual_rows ? actual_rows : declared;
  const bool immediate = (type & 2) != 0;
  if (immediate) {
    require(y >= stripe_end_, "JBIG2 region overlaps a closed stripe");
    if (unknown_) {
      grow(y + h);
    }
  }
  Bitmap bitmap;
  switch (type & ~3U) {
    case 4:
      bitmap = decode_text(in, budget_, refs, w, h);
      break;
    case 20:
      require(refs.patterns, "Missing JBIG2 pattern dictionary");
      bitmap = halftone(in, budget_, w, h, *refs.patterns);
      break;
    case 36: {
      const unsigned flags = in.u8();
      const bool mmr = (flags & 1) != 0;
      require(flags < 16 && (!mmr || flags == 1), "Invalid JBIG2 generic flags");
      Template coding{(flags >> 1) & 3, (flags & 8) != 0};
      if (!mmr) {
        coding.read_at(in);
      }
      bitmap = bitmap_data(in, budget_, w, h, mmr, coding);
      break;
    }
    case 40: {
      const unsigned flags = in.u8();
      require(flags < 4, "Invalid JBIG2 refinement flags");
      Template coding{flags & 1, (flags & 2) != 0};
      coding.read_at(in, true);
      MQ mq(arithmetic_data(in.rest()));
      Contexts stats;
      bitmap = Bitmap(budget_, w, h);
      if (refs.reference) {
        refine(bitmap, coding, mq, stats, *refs.reference);
      } else {
        auto reference = page_.crop(budget_, x, y, w, h);
        refine(bitmap, coding, mq, stats, reference);
      }
      break;
    }
    default:
      throw Error{ErrorCode::CodecError, 0, "Invalid JBIG2 region type"};
  }
  if (!immediate) {
    return bitmap;
  }
  const bool page_refinement = type >= 40 && !refs.reference;
  const auto combination = page_refinement ? 4U : (flags_ & 64) ? op : (flags_ >> 3) & 3;
  page_.combine(budget_, bitmap, x, y, combination);
  return {};
}

void Decoder::parse(Bytes bytes, bool globals) {
  Reader stream(bytes);
  while (stream.remaining()) {
    check_limit(segments_.size() < max_segments_, "Too many JBIG2 segments");
    const auto number = stream.u32();
    const unsigned flags = stream.u8(), type = flags & 63;
    const auto refs = references(stream, number);
    const auto page = stream.bits((flags & 64) ? 32 : 8);
    const auto length = stream.u32();
    require(!globals || !page, "Page data in JBIG2 globals");
    // Some embedded encoders leave the final page association on EOF.
    require(!page || ((!ended_ || type == 51) && (!page_number_ || page_number_ == page)),
            "Unexpected JBIG2 page");
    require(length != UINT32_MAX || type == 38, "Invalid unknown JBIG2 segment length");
    std::uint32_t rows = 0;
    Reader in(length == UINT32_MAX ? unknown_region(stream, rows) : stream.take(length));
    const auto [it, inserted] = segments_.try_emplace(number);
    require(inserted, "Duplicate JBIG2 segment number");
    auto& result = it->second;
    switch (type) {
      case 0:
        result = decode_dictionary(in, budget_, refs);
        break;
      case 16:
        result = pattern_dictionary(in, budget_);
        break;
      case 4:
      case 6:
      case 7:
      case 20:
      case 22:
      case 23:
      case 36:
      case 38:
      case 39:
      case 40:
      case 42:
      case 43:
        require(page && page == page_number_, "JBIG2 region without page");
        result = region(in, type, refs, rows);
        break;
      case 48:
        require(page && !page_number_, "Invalid JBIG2 page association");
        page_number_ = page;
        page_info(in);
        break;
      case 49:
        require(!length && page && page == page_number_, "Invalid JBIG2 end of page");
        ended_ = true;
        break;
      case 50: {
        const auto end = static_cast<Coordinate>(in.u32()) + 1;
        require(length == 4 && page && page == page_number_ && end > stripe_end_ &&
                    (unknown_ ? end >= page_.height : end <= page_.height),
                "Invalid JBIG2 stripe end");
        if (unknown_) {
          grow(end);
        }
        stripe_end_ = end;
        break;
      }
      case 51:
        require(!length && (!page || page == page_number_) && !stream.remaining(),
                "Invalid JBIG2 end of file");
        break;
      case 53: {
        auto table =
            Huffman::custom(in, std::min(budget_.elements, budget_.bytes / sizeof(Coordinate)));
        budget_.charge(table.storage());
        result = std::move(table);
        break;
      }
      case 52:
      case 62:
        break;  // Profile and extension payloads are length-delimited.
      default:
        throw Error{ErrorCode::CodecError, stream.position(), "Unsupported JBIG2 segment type"};
    }
  }
}

std::vector<std::byte> Decoder::finish() {
  require(page_.height > 0, "Missing JBIG2 page");
  // ISO 32000-1 7.4.7. Normalize padding before switching to DeviceGray.
  if (page_.width % 8) {
    const auto mask = std::byte{255} << (8 - page_.width % 8);
    for (auto i = page_.stride() - 1; i < page_.data.size(); i += page_.stride()) {
      page_.data[i] &= mask;
    }
  }
  for (auto& byte : page_.data) {
    byte = ~byte;
  }
  return std::move(page_.data);
}

class Codec final : public ICodec {
public:
  std::string_view name() const noexcept override { return "JBIG2Decode"; }

  Result<std::vector<std::byte>> decode(Bytes input, const cos::CosDict* params,
                                        const SecurityLimits& limits) const override {
    try {
      Decoder decoder(limits, detail::output_limit(input.size(), limits));
      if (const auto* globals = params ? params->get("JBIG2Globals") : nullptr) {
        const auto* data = globals->as_string();
        require(data, "Unresolved JBIG2 globals");
        check_limit(data->bytes.size() <= limits.max_decompressed_bytes, "JBIG2 globals too large");
        decoder.parse(std::as_bytes(std::span(data->bytes)), true);
      }
      decoder.parse(input, false);
      return decoder.finish();
    } catch (const Error& error) {
      return error;
    }
  }
};

}  // namespace
}  // namespace jbig2

std::shared_ptr<const ICodec> make_jbig2_codec() {
  return std::make_shared<jbig2::Codec>();
}

}  // namespace vellum::codec
