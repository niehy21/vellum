#include "vellum/codec/predictor.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <string_view>
#include <utility>

namespace vellum::codec {
namespace {

using Bytes = std::span<const std::byte>;
enum class Direction { Encode, Decode };

struct RowLayout {
  std::size_t row_bytes;
  std::size_t pixel_bytes;
};

Result<RowLayout> row_layout(const PredictorParams& p) {
  if (p.predictor != 1 && p.predictor != 2 && (p.predictor < 10 || p.predictor > 15)) {
    return Error{ErrorCode::CodecError, 0, "Unsupported /Predictor"};
  }
  if (p.colors < 1 || p.colors > 32) {
    return Error{ErrorCode::CodecError, 0, "/Colors must be in [1, 32]"};
  }
  const int bits = p.bits_per_component;
  if (bits != 1 && bits != 2 && bits != 4 && bits != 8 && bits != 16) {
    return Error{ErrorCode::CodecError, 0, "Invalid /BitsPerComponent"};
  }
  const auto pixel_bits = static_cast<std::size_t>(p.colors * bits);
  if (p.columns == 0 || p.columns > (std::numeric_limits<std::size_t>::max() - 7) / pixel_bits) {
    return Error{ErrorCode::CodecError, 0, "Invalid or overflowing /Columns"};
  }
  return RowLayout{(p.columns * pixel_bits + 7) / 8, (pixel_bits + 7) / 8};
}

void tiff_row(std::span<std::byte> row, const PredictorParams& p, Direction direction) {
  const auto bits = static_cast<unsigned>(p.bits_per_component);
  const auto mask = (1U << bits) - 1U;
  std::array<unsigned, 32> left{};
  std::size_t bit = 0;
  for (std::size_t x = 0; x < p.columns; ++x) {
    for (std::size_t c = 0; c < static_cast<std::size_t>(p.colors); ++c, bit += bits) {
      const auto index = bit / 8;
      const auto high = std::to_integer<unsigned>(row[index]);
      // Sub-byte samples run from the most significant bit down. Only update the
      // sample's own bits so padding on the right of each row passes through.
      const auto shift = bits >= 8 ? 0U : 8U - bits - static_cast<unsigned>(bit % 8);
      const auto value = bits == 16 ? (high << 8) | std::to_integer<unsigned>(row[index + 1])
                                    : (high >> shift) & mask;
      const auto raw = direction == Direction::Decode ? (value + left[c]) & mask : value;
      const auto result = direction == Direction::Encode ? (value - left[c]) & mask : raw;
      left[c] = raw;
      if (bits == 16) {
        row[index] = static_cast<std::byte>(result >> 8);
        row[index + 1] = static_cast<std::byte>(result & 255U);
      } else {
        row[index] = static_cast<std::byte>((high & ~(mask << shift)) | (result << shift));
      }
    }
  }
}

int paeth(int left, int up, int corner) {
  const int estimate = left + up - corner;
  const int a = std::abs(estimate - left);
  const int b = std::abs(estimate - up);
  const int c = std::abs(estimate - corner);
  return std::min(a, b) <= c ? (a <= b ? left : up) : corner;
}

// Resolve the PNG filter once per scanline. The first pixel has no left
// neighbor, and on row zero Paeth reduces to Sub and Up reduces to None.
void decode_png_row(int filter, Bytes samples, Bytes previous, std::size_t bpp,
                    std::span<std::byte> dst) {
  if (previous.empty()) {
    if (filter == 2) {
      filter = 0;
    } else if (filter == 4) {
      filter = 1;
    }
  }
  if (filter == 0) {
    std::copy(samples.begin(), samples.end(), dst.begin());
    return;
  }
  if (filter == 2) {
    for (std::size_t i = 0; i < samples.size(); ++i) {
      dst[i] = static_cast<std::byte>(std::to_integer<int>(samples[i]) +
                                      std::to_integer<int>(previous[i]));
    }
    return;
  }
  if (filter == 1) {
    std::copy_n(samples.data(), bpp, dst.data());
    for (std::size_t i = bpp; i < samples.size(); ++i) {
      dst[i] = static_cast<std::byte>(std::to_integer<int>(samples[i]) +
                                      std::to_integer<int>(dst[i - bpp]));
    }
    return;
  }
  for (std::size_t i = 0; i < bpp; ++i) {
    const int up = previous.empty() ? 0 : std::to_integer<int>(previous[i]);
    dst[i] = static_cast<std::byte>(std::to_integer<int>(samples[i]) + (filter == 3 ? up / 2 : up));
  }
  if (filter == 3) {
    for (std::size_t i = bpp; i < samples.size(); ++i) {
      const int left = std::to_integer<int>(dst[i - bpp]);
      const int up = previous.empty() ? 0 : std::to_integer<int>(previous[i]);
      dst[i] = static_cast<std::byte>(std::to_integer<int>(samples[i]) + (left + up) / 2);
    }
    return;
  }
  for (std::size_t i = bpp; i < samples.size(); ++i) {
    const int predicted =
        paeth(std::to_integer<int>(dst[i - bpp]), std::to_integer<int>(previous[i]),
              std::to_integer<int>(previous[i - bpp]));
    dst[i] = static_cast<std::byte>(std::to_integer<int>(samples[i]) + predicted);
  }
}

int png_prediction(int filter, Bytes raw, Bytes previous, std::size_t i, std::size_t bpp) {
  const int left = i >= bpp ? std::to_integer<int>(raw[i - bpp]) : 0;
  const int up = previous.empty() ? 0 : std::to_integer<int>(previous[i]);
  switch (filter) {
    case 1:
      return left;
    case 2:
      return up;
    case 3:
      return (left + up) / 2;
    case 4:
      return paeth(left, up,
                   i >= bpp && !previous.empty() ? std::to_integer<int>(previous[i - bpp]) : 0);
    default:
      return 0;
  }
}

int best_filter(Bytes raw, Bytes previous, std::size_t bpp) {
  // Score all five filters together to share the neighbor reads. Limit each
  // partial sum to 2^20 * 128 so the inner loop uses 32-bit reductions.
  std::array<std::uint64_t, 5> scores{};
  const auto cost = [](int value) {
    return static_cast<unsigned>(std::abs(static_cast<std::int8_t>(value)));
  };
  for (std::size_t i = 0; i < bpp; ++i) {
    for (int f = 0; f <= 4; ++f) {
      scores[static_cast<unsigned>(f)] +=
          cost(std::to_integer<int>(raw[i]) - png_prediction(f, raw, previous, i, bpp));
    }
  }
  for (std::size_t first = bpp; first < raw.size();) {
    const auto end = first + std::min<std::size_t>(raw.size() - first, 1U << 20);
    unsigned none = 0, sub = 0, up = 0, average = 0, adaptive = 0;
    for (auto i = first; i < end; ++i) {
      const int v = std::to_integer<int>(raw[i]);
      const int l = std::to_integer<int>(raw[i - bpp]);
      const int u = previous.empty() ? 0 : std::to_integer<int>(previous[i]);
      const int corner = previous.empty() ? 0 : std::to_integer<int>(previous[i - bpp]);
      none += cost(v);
      sub += cost(v - l);
      up += cost(v - u);
      average += cost(v - (l + u) / 2);
      adaptive += cost(v - paeth(l, u, corner));
    }
    scores[0] += none;
    scores[1] += sub;
    scores[2] += up;
    scores[3] += average;
    scores[4] += adaptive;
    first = end;
  }
  return static_cast<int>(std::ranges::min_element(scores) - scores.begin());
}

Result<std::vector<std::byte>> transform(Bytes input, const PredictorParams& p, Direction direction,
                                         std::size_t limit) {
  auto layout = row_layout(p);
  if (!layout) {
    return layout.error();
  }
  const auto [width, bpp] = layout.value();
  if (p.predictor == 1) {
    if (input.size() > limit) {
      return Error{ErrorCode::DecompressionLimitExceeded, 0, "Predictor output exceeds byte limit"};
    }
    return std::vector<std::byte>(input.begin(), input.end());
  }
  if (width > limit) {
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "Predictor row exceeds byte limit"};
  }
  const bool encode = direction == Direction::Encode;
  const auto in_stride = width + (p.predictor >= 10 && !encode ? 1U : 0U);
  const auto out_stride = width + (p.predictor >= 10 && encode ? 1U : 0U);
  const auto rows = input.size() / in_stride;
  if (input.size() % in_stride != 0) {
    return Error{ErrorCode::CodecError, rows * in_stride, "Incomplete predictor row"};
  }
  if (rows > limit / out_stride) {
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "Predictor output exceeds byte limit"};
  }

  std::vector<std::byte> output(rows * out_stride);
  Bytes previous;
  for (std::size_t y = 0; y < rows; ++y) {
    const auto src = input.subspan(y * in_stride, in_stride);
    auto dst = std::span(output).subspan(y * out_stride, out_stride);
    if (p.predictor == 2) {
      std::copy(src.begin(), src.end(), dst.begin());
      tiff_row(dst, p, direction);
      continue;
    }

    // Even fixed PNG predictors carry a filter byte per row. Decoding always
    // follows that byte, and both directions predict from unfiltered neighbors.
    if (!encode) {
      const int filter = std::to_integer<int>(src.front());
      if (filter > 4) {
        return Error{ErrorCode::CodecError, y * in_stride, "Invalid PNG predictor filter"};
      }
      decode_png_row(filter, src.last(width), previous, bpp, dst);
      previous = dst;
      continue;
    }
    const int filter = p.predictor == 15 ? best_filter(src, previous, bpp) : p.predictor - 10;
    dst.front() = static_cast<std::byte>(filter);
    auto result = dst.last(width);
    for (std::size_t i = 0; i < width; ++i) {
      const int predicted = png_prediction(filter, src, previous, i, bpp);
      const int value = std::to_integer<int>(src[i]);
      result[i] = static_cast<std::byte>((value - predicted) & 255);
    }
    previous = src;
  }
  return output;
}

}  // namespace

Result<PredictorParams> parse_predictor_params(const cos::CosDict* decode_parms) {
  PredictorParams params;
  if (!decode_parms) {
    return params;
  }
  const auto read = [decode_parms]<typename T>(std::string_view key, T& target) {
    const auto* obj = decode_parms->get(key);
    if (!obj) {
      return true;
    }
    const auto value = obj->as_int();
    if (!value || !std::in_range<T>(*value)) {
      return false;
    }
    target = static_cast<T>(*value);
    return true;
  };
  if (!read("Predictor", params.predictor) || !read("Colors", params.colors) ||
      !read("BitsPerComponent", params.bits_per_component) || !read("Columns", params.columns)) {
    return Error{ErrorCode::CodecError, 0, "Expected an in-range integer predictor parameter"};
  }
  if (auto layout = row_layout(params); !layout) {
    return layout.error();
  }
  return params;
}

Result<std::vector<std::byte>> decode_predictor(Bytes input, const PredictorParams& params,
                                                const SecurityLimits& limits) {
  return transform(input, params, Direction::Decode,
                   std::min(limits.max_decompressed_bytes, std::vector<std::byte>{}.max_size()));
}

Result<std::vector<std::byte>> encode_predictor(Bytes input, const PredictorParams& params) {
  return transform(input, params, Direction::Encode, std::vector<std::byte>{}.max_size());
}

}  // namespace vellum::codec
