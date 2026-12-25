#include "dct_encode.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <utility>

#include "jpeg_tables.hpp"

namespace vellum::codec::detail {
namespace {

using Bytes = std::span<const std::byte>;
using Buffer = std::vector<std::byte>;
using Block = std::array<std::int16_t, 64>;
using Samples = std::array<double, 64>;

unsigned sample(double x) {
  return static_cast<unsigned>(std::clamp(x + 0.5, 0.0, 255.0));
}

// Arai, Agui and Nakajima scaled forward DCT. Leave the row and column
// normalization to the quantizer, requiring only five multiplies per pass.
void butterfly(double* p, unsigned stride) {
  const auto s07 = p[0] + p[7 * stride], d07 = p[0] - p[7 * stride];
  const auto s16 = p[stride] + p[6 * stride], d16 = p[stride] - p[6 * stride];
  const auto s25 = p[2 * stride] + p[5 * stride], d25 = p[2 * stride] - p[5 * stride];
  const auto s34 = p[3 * stride] + p[4 * stride], d34 = p[3 * stride] - p[4 * stride];

  constexpr auto cos4 = std::numbers::sqrt2 / 2;
  const auto rot = cos4 * (s07 - s34 + s16 - s25);
  p[0] = (s07 + s34) + (s16 + s25);
  p[4 * stride] = (s07 + s34) - (s16 + s25);
  p[2 * stride] = s07 - s34 + rot;
  p[6 * stride] = s07 - s34 - rot;

  const auto a = d34 + d25, b = (d25 + d16) * cos4, c = d16 + d07;
  const auto z = (a - c) * 0.3826834323650898;
  const auto lo = a * 0.541196100146197 + z;
  const auto hi = c * 1.3065629648763766 + z;
  p[stride] = d07 + b + hi;
  p[7 * stride] = d07 + b - hi;
  p[5 * stride] = d07 - b + lo;
  p[3 * stride] = d07 - b - lo;
}

Block forward(Samples& samples, const Samples& factors) {
  for (unsigned y = 0; y < 8; ++y) {
    butterfly(samples.data() + 8 * y, 1);
  }
  for (unsigned x = 0; x < 8; ++x) {
    butterfly(samples.data() + x, 8);
  }
  Block block;
  for (unsigned i = 0; i < 64; ++i) {
    block[i] = static_cast<std::int16_t>(std::round(samples[i] * factors[i]));
  }
  return block;
}

struct Code {
  unsigned value = 0;
  unsigned length = 0;
};

using Codebook = std::array<Code, 256>;

constexpr Codebook codebook(std::span<const std::uint8_t> table) {
  Codebook codes{};
  unsigned value = 0;
  unsigned index = 16;
  for (unsigned i = 0; i < 16; ++i) {
    for (unsigned j = 0; j < table[i]; ++j) {
      codes[table[index++]] = {value++, i + 1};
    }
    value *= 2;
  }
  return codes;
}

constexpr Codebook kDc[] = {codebook(jpeg::kDcLuma), codebook(jpeg::kDcChroma)};
constexpr Codebook kAc[] = {codebook(jpeg::kAcLuma), codebook(jpeg::kAcChroma)};

class JpegEncoder {
public:
  Buffer encode(Bytes input, unsigned width, unsigned height, unsigned channels, bool convert,
                unsigned quality) {
    header(width, height, channels, convert, quality);
    std::array<int, 4> predictors{};
    for (unsigned by = 0; by < height; by += 8) {
      for (unsigned bx = 0; bx < width; bx += 8) {
        std::array<Samples, 4> planes{};
        for (unsigned k = 0; k < 64; ++k) {
          // Replicate edge pixels into partial blocks.
          const auto x = std::min(width - 1, bx + k % 8);
          const auto y = std::min(height - 1, by + k / 8);
          const auto pos = (static_cast<std::size_t>(y) * width + x) * channels;
          for (unsigned i = 0; i < channels; ++i) {
            planes[i][k] = std::to_integer<unsigned>(input[pos + i]) - 128.0;
          }
          if (convert) {
            const auto rgb = [&](unsigned i) {
              const auto color = std::to_integer<unsigned>(input[pos + i]);
              return static_cast<double>(channels == 4 ? 255 - color : color);
            };
            const double r = rgb(0), g = rgb(1), b = rgb(2);
            planes[0][k] = sample(0.299 * r + 0.587 * g + 0.114 * b) - 128.0;
            planes[1][k] = sample(128 - 0.168736 * r - 0.331264 * g + 0.5 * b) - 128.0;
            planes[2][k] = sample(128 + 0.5 * r - 0.418688 * g - 0.081312 * b) - 128.0;
          }
        }
        for (unsigned i = 0; i < channels; ++i) {
          const auto t = table(i, convert);
          encode_block(forward(planes[i], factors_[t]), predictors[i], t);
        }
      }
    }
    if (bits_) {
      write({(1U << (8 - bits_)) - 1, 8 - bits_});
    }
    put_word(0xffd9);
    return std::move(output_);
  }

private:
  Buffer output_;
  Samples factors_[2]{};
  unsigned buffer_ = 0;
  unsigned bits_ = 0;

  static unsigned table(unsigned i, bool convert) {
    return convert && (i == 1 || i == 2) ? 1U : 0U;
  }

  void put(unsigned value) { output_.push_back(static_cast<std::byte>(value & 255)); }
  void put_word(unsigned value) {
    put(value >> 8);
    put(value);
  }

  void header(unsigned width, unsigned height, unsigned channels, bool convert, unsigned quality) {
    put_word(0xffd8);
    if (channels == 1 || (channels == 3 && convert)) {
      put_word(0xffe0);
      put_word(16);
      for (char ch : "JFIF") {
        put(static_cast<unsigned>(ch));
      }
      put_word(0x0101);
      put(0);
      put_word(1);
      put_word(1);
      put_word(0);
    } else {
      put_word(0xffee);
      put_word(14);
      for (char ch : std::string_view("Adobe")) {
        put(static_cast<unsigned>(ch));
      }
      put_word(100);
      put_word(0);
      put_word(0);
      put(convert ? 2 : 0);
    }

    const auto id = [&](unsigned i) {
      if (channels == 1 || convert) {
        return i + 1;
      }
      return static_cast<unsigned>((channels == 3 ? "RGB" : "CMYK")[i]);
    };
    for (unsigned t = 0; t <= static_cast<unsigned>(convert); ++t) {
      put_word(0xffdb);
      put_word(67);
      put(t);
      const auto& base = t ? jpeg::kChroma : jpeg::kLuma;
      for (const auto i : jpeg::kZigzag) {
        // Linear half of the standard JPEG quality curve (50 through 95).
        const unsigned q = std::max(1U, (base[i] * (200 - quality * 2) + 50) / 100);
        factors_[t][i] = 1.0 / (8 * jpeg::kAanScale[i / 8] * jpeg::kAanScale[i % 8] * q);
        put(q);
      }
    }
    put_word(0xffc0);
    put_word(8 + 3 * channels);
    put(8);
    put_word(height);
    put_word(width);
    put(channels);
    for (unsigned i = 0; i < channels; ++i) {
      put(id(i));
      put(0x11);
      put(table(i, convert));
    }
    const auto dht = [&](unsigned index, std::span<const std::uint8_t> data) {
      put_word(0xffc4);
      put_word(3 + static_cast<unsigned>(data.size()));
      put(index);
      for (auto b : data) {
        put(b);
      }
    };
    dht(0, jpeg::kDcLuma);
    dht(0x10, jpeg::kAcLuma);
    if (convert) {
      dht(1, jpeg::kDcChroma);
      dht(0x11, jpeg::kAcChroma);
    }
    put_word(0xffda);
    put_word(6 + 2 * channels);
    put(channels);
    for (unsigned i = 0; i < channels; ++i) {
      put(id(i));
      put(table(i, convert) * 0x11);
    }
    put(0);
    put(63);
    put(0);
  }

  void write(Code bits) {
    buffer_ = (buffer_ << bits.length) | bits.value;
    bits_ += bits.length;
    while (bits_ >= 8) {
      bits_ -= 8;
      const auto value = (buffer_ >> bits_) & 255;
      put(value);
      if (value == 255) {
        put(0);
      }
    }
  }

  void magnitude(const Codebook& codes, unsigned run, int value) {
    const unsigned size =
        static_cast<unsigned>(std::bit_width(static_cast<unsigned>(std::abs(value))));
    write(codes[run * 16 + size]);
    const unsigned mask = (1U << size) - 1;
    write({static_cast<unsigned>(value < 0 ? value - 1 : value) & mask, size});
  }

  void encode_block(const Block& block, int& predictor, unsigned t) {
    magnitude(kDc[t], 0, block[0] - predictor);
    predictor = block[0];
    unsigned run = 0;
    for (unsigned k = 1; k < 64; ++k) {
      const int value = block[jpeg::kZigzag[k]];
      if (!value) {
        ++run;
        continue;
      }
      while (run >= 16) {
        write(kAc[t][0xf0]);
        run -= 16;
      }
      magnitude(kAc[t], run, value);
      run = 0;
    }
    if (run) {
      write(kAc[t][0]);
    }
  }
};

}  // namespace

Result<Buffer> encode_jpeg(Bytes input, const cos::CosDict* parms, int transform) {
  const auto param = [&](std::string_view key, std::int64_t fallback) {
    return parms && parms->contains(key) ? parms->get_int(key).value_or(-1) : fallback;
  };
  const auto quality = param("Quality", 95);
  if (quality < 50 || quality > 95 || param("BitsPerComponent", 8) != 8) {
    return Error{ErrorCode::CodecError, 0, "JPEG requires 8-bit samples and quality 50 to 95"};
  }
  const auto colors = param("Colors", 1);
  if ((colors != 1 && colors != 3 && colors != 4) || input.empty() ||
      input.size() % static_cast<unsigned>(colors)) {
    return Error{ErrorCode::CodecError, 0, "Expected JPEG grayscale, RGB or CMYK samples"};
  }
  const auto pixels = input.size() / static_cast<unsigned>(colors);
  const auto width = param("Columns", pixels <= 65535 ? static_cast<int>(pixels) : -1);
  if (width < 1 || width > 65535) {
    return Error{ErrorCode::CodecError, 0, "Invalid JPEG /Columns"};
  }
  const auto rows = pixels / static_cast<unsigned>(width);
  const auto height = param("Rows", rows <= 65535 ? static_cast<int>(rows) : -1);
  if (height < 1 || height > 65535 || static_cast<std::uint64_t>(height * width) != pixels) {
    return Error{ErrorCode::CodecError, 0, "JPEG sample count does not match dimensions"};
  }
  const bool convert = colors != 1 && (transform < 0 ? colors == 3 : transform == 1);
  return JpegEncoder{}.encode(input, static_cast<unsigned>(width), static_cast<unsigned>(height),
                              static_cast<unsigned>(colors), convert,
                              static_cast<unsigned>(quality));
}

}  // namespace vellum::codec::detail
