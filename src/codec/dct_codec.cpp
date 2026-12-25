#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <numbers>
#include <optional>
#include <utility>

#include "dct_encode.hpp"
#include "framed_codec.hpp"
#include "jpeg_header.hpp"
#include "jpeg_tables.hpp"
#include "vellum/codec/codec.hpp"
#include "vellum/core/byte_reader.hpp"

namespace vellum::codec {
namespace {

using Bytes = std::span<const std::byte>;
using Buffer = std::vector<std::byte>;
using Block = std::array<std::int16_t, 64>;
using Quant = std::array<unsigned, 64>;
using Samples = std::array<double, 64>;

unsigned octet(Bytes bytes, std::size_t i) {
  return std::to_integer<unsigned>(bytes[i]);
}

unsigned word(Bytes bytes, std::size_t i) {
  return (octet(bytes, i) << 8) | octet(bytes, i + 1);
}

unsigned ceil_div(unsigned n, unsigned d) {
  return (n + d - 1) / d;
}

unsigned sample(double x) {
  return static_cast<unsigned>(std::clamp(x + 0.5, 0.0, 255.0));
}

Result<int> color_transform(const cos::CosDict* parms) {
  if (parms && parms->contains("ColorTransform")) {
    const auto value = parms->get_int("ColorTransform");
    if (value != 0 && value != 1) {
      return Error{ErrorCode::CodecError, 0, "JPEG /ColorTransform must be 0 or 1"};
    }
    return static_cast<int>(*value);
  }
  return -1;
}

struct Transform {
  // Arai, Agui and Nakajima factorization. Fold the two sets of
  // sqrt(2)*cos(k*pi/16) factors and the 1/8 normalization into DQT once.
  static Samples inverse_scale(const Quant& q) {
    Samples factors;
    for (unsigned i = 0; i < factors.size(); ++i) {
      factors[i] = q[i] * jpeg::kAanScale[i / 8] * jpeg::kAanScale[i % 8] / 8;
    }
    return factors;
  }

  static void butterfly(double* p, unsigned stride) {
    const double sum04 = p[0] + p[4 * stride], diff04 = p[0] - p[4 * stride];
    const double sum26 = p[2 * stride] + p[6 * stride];
    const double rot26 = std::numbers::sqrt2 * (p[2 * stride] - p[6 * stride]) - sum26;
    const double e0 = sum04 + sum26, e1 = diff04 + rot26;
    const double e2 = diff04 - rot26, e3 = sum04 - sum26;

    const double sum17 = p[stride] + p[7 * stride], diff17 = p[stride] - p[7 * stride];
    const double sum35 = p[3 * stride] + p[5 * stride];
    const double diff35 = p[3 * stride] - p[5 * stride];
    const double rotation = 1.8477590650225735 * (diff17 - diff35);
    const double o0 = sum17 + sum35;
    const double o1 = 2.613125929752753 * diff35 + rotation - o0;
    const double o2 = std::numbers::sqrt2 * (sum17 - sum35) - o1;
    const double o3 = rotation - 1.082392200292394 * diff17 - o2;

    p[0] = e0 + o0;
    p[stride] = e1 + o1;
    p[2 * stride] = e2 + o2;
    p[3 * stride] = e3 + o3;
    p[4 * stride] = e3 - o3;
    p[5 * stride] = e2 - o2;
    p[6 * stride] = e1 - o1;
    p[7 * stride] = e0 - o0;
  }

  static Samples inverse(const Block& block, const Samples& factors) {
    Samples out;
    for (unsigned i = 0; i < out.size(); ++i) {
      out[i] = block[i] * factors[i];
    }
    for (unsigned y = 0; y < 8; ++y) {
      butterfly(out.data() + 8 * y, 1);
    }
    for (unsigned x = 0; x < 8; ++x) {
      butterfly(out.data() + x, 8);
    }
    return out;
  }
};

// A marker is consumed only at a byte boundary, never by the Huffman reader.
unsigned marker(ByteReader& reader) {
  if (reader.read_byte() != 0xff) {
    return 0;
  }
  while (reader.peek() == 0xff) {
    reader.skip(1);
  }
  return reader.read_byte().value_or(0);
}

void skip_entropy(ByteReader& reader) {
  while (!reader.at_eof()) {
    const auto* current = reader.data().data() + reader.position();
    const auto* prefix =
        static_cast<const std::byte*>(std::memchr(current, 0xff, reader.remaining()));
    if (!prefix) {
      reader.seek(reader.size());
      return;
    }
    reader.skip(static_cast<std::size_t>(prefix - current));
    const auto start = reader.position();
    const unsigned code = marker(reader);
    if (code != 0 && (code < 0xd0 || code > 0xd7)) {
      reader.seek(start);
      return;
    }
  }
}

struct Entropy {
  ByteReader& reader;
  std::uint64_t buffer = 0;
  unsigned bits = 0;
  bool failed = false;

  // Refill with at most 15 bits pending. Keep marker prefixes at the byte
  // cursor, even when a short Huffman code ends just before a restart.
  void refill(unsigned count) {
    if (reader.remaining() >= 4) {
      const auto* p = reader.data().data() + reader.position();
      const auto chunk = (std::to_integer<std::uint32_t>(p[0]) << 24) |
                         (std::to_integer<std::uint32_t>(p[1]) << 16) |
                         (std::to_integer<std::uint32_t>(p[2]) << 8) |
                         std::to_integer<std::uint32_t>(p[3]);
      // Test for a zero byte in the complement of the word.
      if (!((~chunk - 0x01010101U) & chunk & 0x80808080U)) {
        buffer = (buffer << 32) | chunk;
        bits += 32;
        reader.skip(4);
        return;
      }
    }
    while (bits < count) {
      const auto next = reader.peek();
      if (!next || (*next == 0xff && reader.peek_at(1) != 0)) {
        break;
      }
      reader.skip(*next == 0xff ? 2U : 1U);
      buffer = (buffer << 8) | *next;
      bits += 8;
    }
  }

  // Zero padding may select a short primary entry, but never consume bits
  // that were not actually in the entropy segment.
  unsigned peek(unsigned count) {
    if (bits < count) [[unlikely]] {
      refill(count);
      if (bits < count) {
        return static_cast<unsigned>(buffer << (count - bits)) & ((1U << count) - 1U);
      }
    }
    return static_cast<unsigned>(buffer >> (bits - count)) & ((1U << count) - 1U);
  }

  unsigned get(unsigned count) {
    const auto value = peek(count);
    if (bits < count) [[unlikely]] {
      failed = true;
      return 0;
    }
    bits -= count;
    return value;
  }

  static int extend(int value, unsigned size) {
    return value < (1 << (size - 1)) ? value - ((1 << size) - 1) : value;
  }

  int receive(unsigned size) { return size ? extend(static_cast<int>(get(size)), size) : 0; }
};

// Canonical Huffman codes. Each length occupies a contiguous code interval
// and a contiguous slice of the DHT symbol list (T.81 Annex C).
struct Huffman {
  static constexpr unsigned width = 10;
  struct Entry {
    std::uint8_t symbol;
    std::uint8_t length;
    std::int16_t coefficient;
  };
  struct Range {
    unsigned first;
    unsigned count;
    unsigned offset;
  };
  std::array<Range, 16> ranges{};
  std::array<Entry, 1U << width> primary{};
  Bytes symbols;

  bool read(ByteReader& segment, bool decoding) {
    const auto counts = segment.read_slice(16);
    if (!counts) {
      return false;
    }
    unsigned code = 0;
    unsigned offset = 0;
    for (unsigned i = 0; i < 16; ++i) {
      const unsigned count = octet(*counts, i);
      ranges[i] = {code, count, offset};
      offset += count;
      code += count;
      // JPEG reserves the all-ones code for fill bits.
      if (code >= (1U << (i + 1)) || offset > 256) {
        return false;
      }
      code *= 2;
    }
    symbols = segment.read_slice(offset).value_or(Bytes{});
    if (!decoding || symbols.empty()) {
      return !symbols.empty();
    }
    primary.fill({});
    for (unsigned i = 0; i < width; ++i) {
      const auto& range = ranges[i];
      const auto copies = 1U << (width - i - 1);
      for (unsigned j = 0; j < range.count; ++j) {
        const auto symbol = std::to_integer<std::uint8_t>(symbols[range.offset + j]);
        const unsigned size = symbol & 15U;
        for (unsigned suffix = 0; suffix < copies; ++suffix) {
          auto& entry = primary[(range.first + j) * copies + suffix];
          entry = {symbol, static_cast<std::uint8_t>(i + 1), 0};
          // Fuse AC magnitude bits when they also fit the primary lookup.
          // A valid nonzero magnitude never sign-extends to zero.
          if (size && i + 1 + size <= width) {
            const int magnitude = static_cast<int>(suffix >> (width - i - 1 - size));
            entry.coefficient = static_cast<std::int16_t>(Entropy::extend(magnitude, size));
          }
        }
      }
    }
    return true;
  }

  Entry decode(Entropy& bits) const {
    const auto entry = primary[bits.peek(width)];
    if (entry.length && entry.length <= bits.bits) {
      bits.bits -= entry.length;
      return entry;
    }
    return decode_long(bits);
  }

  Entry decode_long(Entropy& bits) const {
    const auto prefix = bits.peek(16);
    for (unsigned n = width + 1; n <= 16 && n <= bits.bits; ++n) {
      const auto& range = ranges[n - 1];
      const auto index = (prefix >> (16 - n)) - range.first;
      if (index < range.count) {
        bits.bits -= n;
        return {std::to_integer<std::uint8_t>(symbols[range.offset + index]),
                static_cast<std::uint8_t>(n), 0};
      }
    }
    bits.failed = true;
    return {};
  }
};

struct Component {
  unsigned id = 0, h = 0, v = 0, table = 0;
  unsigned columns = 0, rows = 0;
  Samples factors{};
  // Successive approximation low bit for each previously transmitted band.
  std::array<int, 64> low{};
  std::vector<Block> blocks;
};

struct Selector {
  unsigned index = 0;
  const Huffman* dc = nullptr;
  const Huffman* ac = nullptr;
  int predictor = 0;
};

bool store_coefficient(std::int16_t& dest, int value) {
  if (!std::in_range<std::int16_t>(value)) {
    return false;
  }
  dest = static_cast<std::int16_t>(value);
  return true;
}

struct Scan {
  std::array<Selector, 4> selectors{};
  unsigned count = 0, start = 0, end = 0, high = 0, low = 0;
  unsigned eob_run = 0;

  // F.2 and G.1 share the same run/size syntax. Only progressive scans
  // may suppress the ends of several blocks with a single EOBRUN.
  bool initial_ac(Entropy& bits, Block& block, const Huffman& table, unsigned precision) {
    if (eob_run) {
      --eob_run;
      return true;
    }
    unsigned k = std::max(1U, start);
    while (k <= end) {
      const auto entry = table.decode(bits);
      const unsigned run = entry.symbol >> 4;
      const unsigned size = entry.symbol & 15U;
      if (size) {
        k += run;
        if (k > end || size > precision + 2) {
          return false;
        }
        int value = entry.coefficient;
        if (value && size <= bits.bits) {
          bits.bits -= size;
        } else {
          value = bits.receive(size);
        }
        if (!store_coefficient(block[jpeg::kZigzag[k]], value * (1 << low))) {
          return false;
        }
        ++k;
      } else if (run == 15) {
        k += 16;
        if (k > end + 1) {
          return false;
        }
      } else {
        if (start == 0 && run != 0) {
          return false;
        }
        eob_run = (1U << run) + bits.get(run) - 1;
        break;
      }
    }
    return true;
  }

  bool refine_ac(Entropy& bits, Block& block, const Huffman& table) {
    const int delta = 1 << low;
    const auto refine = [&](std::int16_t& c) {
      return !bits.get(1) || store_coefficient(c, c + (c > 0 ? delta : -delta));
    };
    unsigned k = start;
    while (k <= end && !eob_run) {
      const unsigned symbol = table.decode(bits).symbol;
      const unsigned size = symbol & 15;
      unsigned zeros = symbol >> 4;
      if (size > 1) {
        return false;
      }
      if (size == 0 && zeros < 15) {
        eob_run = (1U << zeros) + bits.get(zeros);
        break;
      }
      // Read the new sign before the correction bits. Only coefficients
      // still equal to zero count towards the run (T.81 G.1.2.3).
      const int value = size && bits.get(1) ? delta : -delta;
      if (!size) {
        zeros = 16;
      }
      while (k <= end && (zeros || size)) {
        auto& c = block[jpeg::kZigzag[k]];
        if (c) {
          if (!refine(c)) {
            return false;
          }
        } else if (zeros) {
          --zeros;
        } else {
          break;
        }
        ++k;
      }
      if (zeros || (size && k > end)) {
        return false;
      }
      if (size) {
        block[jpeg::kZigzag[k++]] = static_cast<std::int16_t>(value);
      }
    }
    if (eob_run) {
      for (; k <= end; ++k) {
        auto& c = block[jpeg::kZigzag[k]];
        if (c && !refine(c)) {
          return false;
        }
      }
      --eob_run;
    }
    return true;
  }

  bool decode_block(Entropy& bits, Selector& selector, Block& block, unsigned precision) {
    if (start == 0) {
      if (high) {
        // DC refinement appends a two's-complement bit, including for negative DC.
        block[0] = static_cast<std::int16_t>(block[0] | static_cast<int>(bits.get(1) << low));
      } else {
        const unsigned category = selector.dc->decode(bits).symbol;
        if (category > precision + 3) {
          return false;
        }
        selector.predictor += bits.receive(category);
        if (!store_coefficient(block[0], selector.predictor * (1 << low))) {
          return false;
        }
      }
    }
    if (end && !(high ? refine_ac(bits, block, *selector.ac)
                      : initial_ac(bits, block, *selector.ac, precision))) {
      return false;
    }
    return !bits.failed;
  }
};

class JpegDecoder {
public:
  unsigned height() const { return height_; }
  detail::JpegHeader header() const {
    return {width_, height_, channels_, precision_, adobe_ >= 0};
  }

  bool convert_colors(int transform) const {
    return channels_ > 1 &&
           (transform < 0 ? (channels_ == 3 ? adobe_ != 0 : adobe_ == 2) : transform == 1);
  }

  // Run the same header parser for a cheap framing pass and for decoding.
  // The first pass walks marker lengths and escaped entropy without allocating.
  // Only the second pass has a resolved height, including any DNL correction.
  Result<std::size_t> parse(Bytes input, const SecurityLimits& limits,
                            std::optional<unsigned> resolved_height = std::nullopt,
                            bool convert = false) {
    ByteReader reader(input);
    bool first_scan = true;
    bool allow_dnl = false;
    if (marker(reader) != 0xd8) {
      return Error{ErrorCode::CodecError, 0, "Missing JPEG SOI"};
    }
    while (!reader.at_eof()) {
      const auto offset = reader.position();
      const auto code = marker(reader);
      if (code == 0xd9) {
        if (!channels_ || !height_) {
          return Error{ErrorCode::CodecError, offset, "Missing JPEG frame or height"};
        }
        for (unsigned i = 0; i < channels_; ++i) {
          if (components_[i].low[0] < 0) {
            return Error{ErrorCode::CodecError, offset, "Missing JPEG component scan"};
          }
        }
        return detail::checked_frame_size(reader.position(), size_, limits);
      }
      const auto length = reader.read_slice(2);
      if (!length || word(*length, 0) < 2) {
        return Error{ErrorCode::CodecError, offset, "Invalid JPEG segment length"};
      }
      const auto segment = reader.read_slice(word(*length, 0) - 2);
      if (!segment) {
        return Error{ErrorCode::CodecError, offset, "Truncated JPEG segment"};
      }
      const auto data = *segment;
      if (code == 0xdc) {
        // T.81 B.2.5. DNL may define or replace Y only immediately after
        // the first scan. The pixel pass checks its actual MCU row count.
        if (!allow_dnl || data.size() != 2 || word(data, 0) == 0) {
          return Error{ErrorCode::CodecError, offset, "Invalid JPEG number of lines"};
        }
        height_ = word(data, 0);
        if (!fits(input.size(), limits)) {
          return Error{ErrorCode::DecompressionLimitExceeded, offset, "JPEG image exceeds budget"};
        }
      } else if (code >= 0xc0 && code <= 0xc2) {
        if (channels_ || !frame(data, code, resolved_height)) {
          return Error{ErrorCode::CodecError, offset, "Invalid JPEG frame"};
        }
        if (height_ && !fits(input.size(), limits)) {
          return Error{ErrorCode::DecompressionLimitExceeded, offset, "JPEG image exceeds budget"};
        }
        if (resolved_height && !allocate()) {
          return Error{ErrorCode::DecompressionLimitExceeded, offset, "JPEG block count overflow"};
        }
      } else if (code == 0xdb || code == 0xc4) {
        if (!tables(data, code == 0xdb, resolved_height.has_value())) {
          return Error{ErrorCode::CodecError, offset, "Invalid JPEG quantization or Huffman table"};
        }
      } else if (code == 0xdd) {
        if (data.size() != 2) {
          return Error{ErrorCode::CodecError, offset, "Invalid JPEG restart interval"};
        }
        interval_ = word(data, 0);
      } else if (code == 0xda) {
        Scan scan;
        if (!scan_header(data, scan)) {
          return Error{ErrorCode::CodecError, offset, "Invalid JPEG scan or missing table"};
        }
        if (!resolved_height) {
          skip_entropy(reader);
        } else if (!decode_scan(reader, scan, convert)) {
          return Error{ErrorCode::CodecError, reader.position(), "Invalid JPEG entropy or restart"};
        }
      } else if (code == 0xee && ByteReader(data).starts_with("Adobe")) {
        if (data.size() < 12) {
          return Error{ErrorCode::CodecError, offset, "Truncated Adobe APP14"};
        }
        adobe_ = static_cast<int>(octet(data, 11));
      } else if ((code < 0xe0 || code > 0xef) && code != 0xfe) {
        return Error{ErrorCode::CodecError, offset, "Invalid or unsupported JPEG marker"};
      }
      allow_dnl = first_scan && code == 0xda;
      if (code == 0xda) {
        first_scan = false;
      }
    }
    return Error{ErrorCode::CodecError, reader.position(), "Missing JPEG EOI"};
  }

  Buffer finish(bool convert) {
    if (progressive_) {
      allocate_samples();
      for (unsigned i = 0; i < channels_; ++i) {
        auto& c = components_[i];
        for (unsigned y = 0; y < c.rows; ++y) {
          for (unsigned x = 0; x < c.columns; ++x) {
            paint(i, x, y, c.blocks[y * c.columns + x]);
          }
        }
        std::vector<Block>().swap(c.blocks);
      }
    }
    if (wide_.empty()) {
      if (convert && !converted_) {
        if (channels_ == 3) {
          convert_color<3>(output_.data());
        } else {
          convert_color<4>(output_.data());
        }
      }
      return std::move(output_);
    }
    output_.resize(size_);
    if (!convert) {
      std::transform(wide_.begin(), wide_.end(), output_.begin(), reduce);
    } else if (channels_ == 3) {
      convert_color<3>(wide_.data());
    } else {
      convert_color<4>(wide_.data());
    }
    return std::move(output_);
  }

private:
  unsigned width_ = 0, height_ = 0, channels_ = 0, precision_ = 0;
  unsigned hmax_ = 0, vmax_ = 0, interval_ = 0;
  bool progressive_ = false;
  bool converted_ = false;
  int adobe_ = -1;
  std::array<Component, 4> components_{};
  std::array<Quant, 4> quant_{};
  std::array<Huffman, 4> dc_{}, ac_{};
  std::size_t size_ = 0;
  Buffer output_;
  std::vector<std::uint16_t> wide_;

  static std::byte reduce(std::uint16_t value) {
    return static_cast<std::byte>((value * 255 + 2047) / 4095);
  }

  // JFIF chroma contributions in Q16. Round the offsets just once when
  // multiple eight-bit luma samples share the same Cb and Cr.
  struct Chroma {
    int red, green, blue;

    static Chroma q16(int cb, int cr) {
      return {91881 * cr, -22553 * cb - 46802 * cr, 116130 * cb};
    }

    static Chroma offsets(int cb, int cr) {
      const auto [r, g, b] = q16(cb - 128, cr - 128);
      return {(r + 32768) >> 16, (g + 32768) >> 16, (b + 32768) >> 16};
    }

    void store(std::byte* dst, int y) const {
      dst[0] = static_cast<std::byte>(std::clamp(y + red, 0, 255));
      dst[1] = static_cast<std::byte>(std::clamp(y + green, 0, 255));
      dst[2] = static_cast<std::byte>(std::clamp(y + blue, 0, 255));
    }
  };

  // Keep the 12-bit chroma center exact until conversion. YCCK carries
  // complements of C, M, Y and unmodified K.
  template <unsigned Channels, class Sample>
  void convert_color(const Sample* src) {
    constexpr bool wide = sizeof(Sample) == 2;
    constexpr int center = wide ? 2048 : 128;
    const auto channel = [](int value) {
      int color;
      if constexpr (wide) {
        constexpr int divisor = 4095 << 16;
        const auto scaled = static_cast<std::int64_t>(std::clamp(value, 0, divisor)) * 255;
        color = static_cast<int>((scaled + divisor / 2) / divisor);
      } else {
        color = std::clamp((value + 32768) >> 16, 0, 255);
      }
      return static_cast<std::byte>(Channels == 4 ? 255 - color : color);
    };
    for (std::size_t i = 0; i < size_; i += Channels) {
      const int y = static_cast<int>(src[i]) << 16;
      const int cb = static_cast<int>(src[i + 1]) - center;
      const int cr = static_cast<int>(src[i + 2]) - center;
      const auto [r, g, b] = Chroma::q16(cb, cr);
      output_[i] = channel(y + r);
      output_[i + 1] = channel(y + g);
      output_[i + 2] = channel(y + b);
      if constexpr (wide && Channels == 4) {
        output_[i + 3] = reduce(src[i + 3]);
      }
    }
  }

  bool fits(std::size_t encoded, const SecurityLimits& limits) {
    if (width_ > detail::output_limit(encoded, limits) / height_ / channels_) {
      return false;
    }
    size_ = static_cast<std::size_t>(width_) * height_ * channels_;
    return true;
  }

  bool frame(Bytes data, unsigned code, std::optional<unsigned> resolved_height) {
    if (data.size() < 6) {
      return false;
    }
    precision_ = octet(data, 0);
    height_ = resolved_height.value_or(word(data, 1));
    width_ = word(data, 3);
    channels_ = octet(data, 5);
    progressive_ = code == 0xc2;
    if ((precision_ != 8 && (precision_ != 12 || code == 0xc0)) || !width_ ||
        (channels_ != 1 && channels_ != 3 && channels_ != 4) || data.size() != 6 + 3 * channels_) {
      return false;
    }
    for (unsigned i = 0; i < channels_; ++i) {
      auto& c = components_[i];
      c.id = octet(data, 6 + 3 * i);
      for (unsigned j = 0; j < i; ++j) {
        if (components_[j].id == c.id) {
          return false;
        }
      }
      const unsigned sampling = octet(data, 7 + 3 * i);
      c.h = sampling >> 4;
      c.v = sampling & 15;
      c.table = octet(data, 8 + 3 * i);
      if (!c.h || c.h > 4 || !c.v || c.v > 4 || c.table > 3) {
        return false;
      }
      hmax_ = std::max(hmax_, c.h);
      vmax_ = std::max(vmax_, c.v);
      c.low.fill(-1);
    }
    // T.81 A.2.3. Noninterleaved scans omit the dummy blocks at MCU edges.
    for (unsigned i = 0; i < channels_; ++i) {
      auto& c = components_[i];
      c.columns = ceil_div(width_ * c.h, 8 * hmax_);
      c.rows = ceil_div(height_ * c.v, 8 * vmax_);
    }
    return true;
  }

  void allocate_samples() {
    if (precision_ == 12) {
      wide_.resize(size_);
    } else {
      output_.resize(size_);
    }
  }

  bool allocate() {
    if (precision_ == 12 && size_ > wide_.max_size()) {
      return false;
    }
    if (!progressive_) {
      allocate_samples();
      return true;
    }
    // Only progressive scans need persistent coefficients. Each axis is
    // at most ceil(65535/8) blocks, regardless of the sampling factors.
    for (unsigned i = 0; i < channels_; ++i) {
      auto& c = components_[i];
      if (c.columns > c.blocks.max_size() / c.rows) {
        return false;
      }
      c.blocks.resize(c.columns * c.rows);
    }
    return true;
  }

  bool tables(Bytes data, bool quantization, bool decoding) {
    ByteReader segment(data);
    while (const auto info = segment.read_byte()) {
      const unsigned id = *info & 15U;
      const unsigned kind = *info >> 4;
      if (id > 3 || kind > 1) {
        return false;
      }
      if (quantization) {
        const auto entries = segment.read_slice(kind ? 128 : 64);
        if (!entries) {
          return false;
        }
        for (unsigned i = 0; i < 64; ++i) {
          const unsigned value = kind ? word(*entries, 2 * i) : octet(*entries, i);
          if (value == 0) {
            return false;
          }
          quant_[id][jpeg::kZigzag[i]] = value;
        }
      } else if (!(kind ? ac_ : dc_)[id].read(segment, decoding)) {
        return false;
      }
    }
    return !data.empty();
  }

  bool scan_header(Bytes data, Scan& scan) {
    if (data.empty()) {
      return false;
    }
    scan.count = octet(data, 0);
    if (!scan.count || scan.count > channels_ || data.size() != 4 + 2 * scan.count) {
      return false;
    }
    scan.start = octet(data, data.size() - 3);
    scan.end = octet(data, data.size() - 2);
    scan.high = octet(data, data.size() - 1) >> 4;
    scan.low = octet(data, data.size() - 1) & 15;
    if (progressive_) {
      if (scan.start > scan.end || scan.end > 63 ||
          (scan.start == 0 ? scan.end != 0 : scan.count != 1) || scan.low > 13 || scan.high > 13 ||
          (scan.high && scan.high != scan.low + 1)) {
        return false;
      }
    } else if (scan.start != 0 || scan.end != 63 || scan.high || scan.low) {
      return false;
    }
    unsigned blocks = 0;
    for (unsigned i = 0; i < scan.count; ++i) {
      const auto id = octet(data, 1 + i * 2);
      const auto tables = octet(data, 2 + i * 2);
      auto& s = scan.selectors[i];
      while (s.index < channels_ && components_[s.index].id != id) {
        ++s.index;
      }
      if (s.index == channels_ || (tables & 0xccU)) {
        return false;
      }
      auto& c = components_[s.index];
      blocks += c.h * c.v;
      s.dc = &dc_[tables >> 4];
      s.ac = &ac_[tables & 15];
      if ((!scan.start && !scan.high && s.dc->symbols.empty()) ||
          (scan.end && s.ac->symbols.empty()) || (scan.start && c.low[0] < 0)) {
        return false;
      }
      // Latch the table on first use. DQT can be redefined between scans.
      if (c.low[0] < 0) {
        if (!quant_[c.table][0]) {
          return false;
        }
        c.factors = Transform::inverse_scale(quant_[c.table]);
      }
      for (unsigned k = scan.start; k <= scan.end; ++k) {
        if (c.low[k] != (scan.high ? static_cast<int>(scan.high) : -1)) {
          return false;
        }
        c.low[k] = static_cast<int>(scan.low);
      }
    }
    return scan.count == 1 || blocks <= 10;
  }

  bool decode_scan(ByteReader& reader, Scan& scan, bool convert) {
    Entropy bits{reader};
    // A sequential interleaved 4:2:0 MCU contains all the samples needed for
    // 16x16 RGB pixels. Reuse chroma across each 2x2 group and write once.
    converted_ = convert && !progressive_ && precision_ == 8 && channels_ == 3 && scan.count == 3 &&
                 components_[0].h == 2 && components_[0].v == 2 && components_[1].h == 1 &&
                 components_[1].v == 1 && components_[2].h == 1 && components_[2].v == 1;
    const bool interleaved = scan.count > 1;
    const auto& first = components_[scan.selectors[0].index];
    const unsigned nx = interleaved ? ceil_div(width_, 8 * hmax_) : first.columns;
    const unsigned ny = interleaved ? ceil_div(height_, 8 * vmax_) : first.rows;
    unsigned restart = 0;
    for (unsigned mcu = 0; mcu < nx * ny; ++mcu) {
      if (interval_ && mcu && mcu % interval_ == 0) {
        if (scan.eob_run || bits.bits >= 8 || marker(reader) != 0xd0 + restart) {
          return false;
        }
        bits.bits = 0;
        restart = (restart + 1) & 7;
        for (auto& s : scan.selectors) {
          s.predictor = 0;
        }
      }
      if (converted_) {
        if (!decode_420(scan, bits, mcu % nx, mcu / nx)) {
          return false;
        }
        continue;
      }
      for (unsigned i = 0; i < scan.count; ++i) {
        auto& s = scan.selectors[i];
        auto& c = components_[s.index];
        const unsigned h = interleaved ? c.h : 1;
        const unsigned v = interleaved ? c.v : 1;
        for (unsigned y = 0; y < v; ++y) {
          for (unsigned x = 0; x < h; ++x) {
            const auto bx = mcu % nx * h + x;
            const auto by = mcu / nx * v + y;
            const bool visible = bx < c.columns && by < c.rows;
            Block scratch{};
            auto& block = progressive_ && visible ? c.blocks[by * c.columns + bx] : scratch;
            if (!scan.decode_block(bits, s, block, precision_)) {
              return false;
            }
            if (!progressive_ && visible) {
              paint(s.index, bx, by, block);
            }
          }
        }
      }
    }
    return !scan.eob_run && bits.bits < 8;
  }

  static bool dc_only(const Block& block) {
    static constexpr Block zero{};
    return std::memcmp(block.data() + 1, zero.data(), 63 * sizeof(block[0])) == 0;
  }

  bool decode_420(Scan& scan, Entropy& bits, unsigned mx, unsigned my) {
    using Plane = std::array<std::uint8_t, 64>;
    std::array<Plane, 6> planes;
    bool flat_chroma = true;
    for (unsigned i = 0; i < 3; ++i) {
      auto& s = scan.selectors[i];
      const auto& factors = components_[s.index].factors;
      for (unsigned k = 0; k < (s.index ? 1U : 4U); ++k) {
        Block block{};
        if (!scan.decode_block(bits, s, block, 8)) {
          return false;
        }
        auto& plane = planes[s.index ? 3 + s.index : k];
        if (dc_only(block)) {
          plane.fill(static_cast<std::uint8_t>(sample(block[0] * factors[0] + 128)));
        } else {
          if (s.index) {
            flat_chroma = false;
          }
          const auto samples = Transform::inverse(block, factors);
          for (unsigned j = 0; j < 64; ++j) {
            plane[j] = static_cast<std::uint8_t>(sample(samples[j] + 128));
          }
        }
      }
    }
    const unsigned w = std::min(16U, width_ - 16 * mx);
    const unsigned h = std::min(16U, height_ - 16 * my);
    if (flat_chroma && w == 16 && h == 16) {
      const auto chroma = Chroma::offsets(planes[4][0], planes[5][0]);
      for (unsigned k = 0; k < 4; ++k) {
        const auto top = my * 16 + (k / 2) * 8;
        const auto left = mx * 16 + (k % 2) * 8;
        for (unsigned y = 0; y < 8; ++y) {
          auto* dst = output_.data() + (static_cast<std::size_t>(top + y) * width_ + left) * 3;
          for (unsigned x = 0; x < 8; ++x) {
            chroma.store(dst + x * 3, planes[k][y * 8 + x]);
          }
        }
      }
      return true;
    }
    for (unsigned y = 0; y < h; ++y) {
      auto* dst = output_.data() + (static_cast<std::size_t>(my * 16 + y) * width_ + mx * 16) * 3;
      const auto* luma = planes.data() + 2 * (y / 8);
      for (unsigned x = 0; x < w; x += 2) {
        const unsigned j = y / 2 * 8 + x / 2;
        const auto chroma = Chroma::offsets(planes[4][j], planes[5][j]);
        const auto* values = luma[x / 8].data() + (y % 8) * 8 + x % 8;
        chroma.store(dst + x * 3, values[0]);
        if (x + 1 < w) {
          chroma.store(dst + x * 3 + 3, values[1]);
        }
      }
    }
    return true;
  }

  void paint(unsigned index, unsigned bx, unsigned by, const Block& block) {
    const auto& c = components_[index];
    Samples samples;
    if (dc_only(block)) {
      samples.fill(block[0] * c.factors[0]);
    } else {
      samples = Transform::inverse(block, c.factors);
    }
    // Map each block directly to its output rectangle, also for non-integral
    // sampling ratios. No padded full-resolution component planes are needed.
    const unsigned left = ceil_div(8 * bx * hmax_, c.h);
    const unsigned top = ceil_div(8 * by * vmax_, c.v);
    const unsigned right = std::min(width_, ceil_div(8 * (bx + 1) * hmax_, c.h));
    const unsigned bottom = std::min(height_, ceil_div(8 * (by + 1) * vmax_, c.v));
    const double center = 1U << (precision_ - 1);
    for (unsigned y = top; y < bottom; ++y) {
      const unsigned row = (y * c.v / vmax_ - by * 8) * 8;
      auto pos = (static_cast<std::size_t>(y) * width_ + left) * channels_ + index;
      for (unsigned x = left; x < right; ++x) {
        const double value = samples[row + (x * c.h / hmax_ - bx * 8)];
        if (precision_ == 12) {
          wide_[pos] = static_cast<std::uint16_t>(std::clamp(value + center + 0.5, 0., 4095.));
        } else {
          output_[pos] = static_cast<std::byte>(sample(value + center));
        }
        pos += channels_;
      }
    }
  }
};

class DctCodec final : public ICodec {
public:
  std::string_view name() const noexcept override { return "DCTDecode"; }

  Result<std::size_t> probe_encoded_size(Bytes input, const cos::CosDict* parms,
                                         const SecurityLimits& limits) const override {
    if (const auto transform = color_transform(parms); !transform) {
      return transform.error();
    }
    return JpegDecoder{}.parse(input, limits);
  }

  Result<Buffer> decode(Bytes input, const cos::CosDict* parms,
                        const SecurityLimits& limits) const override {
    const auto transform = color_transform(parms);
    if (!transform) {
      return transform.error();
    }
    JpegDecoder header;
    const auto frame = header.parse(input, limits);
    if (!frame) {
      return frame.error();
    }
    JpegDecoder decoder;
    const bool convert = header.convert_colors(transform.value());
    if (auto result = decoder.parse(input.first(frame.value()), limits, header.height(), convert);
        !result) {
      return result.error();
    }
    return decoder.finish(convert);
  }

  Result<Buffer> encode(Bytes input, const cos::CosDict* parms) const override {
    const auto transform = color_transform(parms);
    if (!transform) {
      return transform.error();
    }
    return detail::encode_jpeg(input, parms, transform.value());
  }
};

}  // namespace

Result<detail::JpegHeader> detail::read_jpeg_header(Bytes input, const SecurityLimits& limits) {
  JpegDecoder decoder;
  if (auto size = decoder.parse(input, limits); !size) {
    return size.error();
  }
  return decoder.header();
}

std::shared_ptr<const ICodec> make_dct_codec() {
  return std::make_shared<DctCodec>();
}

}  // namespace vellum::codec
