#include "jpx_tier1.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

#include "mq_decoder.hpp"

namespace vellum::codec::jpx {
namespace {

using detail::MQDecoder;
using Contexts = std::array<MQDecoder::Context, 19>;

constexpr unsigned bypass = 1;
constexpr unsigned reset = 2;
constexpr unsigned terminate = 4;
constexpr unsigned causal = 8;
constexpr unsigned predictable = 16;
constexpr unsigned segmentation = 32;
constexpr unsigned run = 17;
constexpr unsigned uniform = 18;

constexpr Contexts initial_contexts() {
  // T.800 Table D.7. The low bit holds MPS, initially zero.
  Contexts states{};
  states[0] = 4 << 1;
  states[run] = 3 << 1;
  states[uniform] = 46 << 1;
  return states;
}

// D.6. Bypass segments stuff a zero after each FF. Like MQ segments,
// their trailing ones may be implicit unless predictable termination is set.
class RawBits {
public:
  RawBits(std::span<const std::byte> bytes, unsigned style)
      : bytes_(bytes), require_fill_((style & predictable) != 0) {}

  unsigned bit(MQDecoder::Context&) {
    if (!left_) {
      if (bytes_.empty()) {
        if (require_fill_) {
          throw Error{ErrorCode::CodecError, 0, "Truncated JPEG 2000 bypass segment"};
        }
        return 1;
      }
      left_ = value_ == 255 ? 7 : 8;
      value_ = std::to_integer<unsigned>(bytes_.front());
      bytes_ = bytes_.subspan(1);
      if (value_ >> left_) {
        throw Error{ErrorCode::CodecError, 0, "Invalid JPEG 2000 bypass stuffing"};
      }
    }
    return (value_ >> --left_) & 1U;
  }

private:
  std::span<const std::byte> bytes_;
  bool require_fill_;
  unsigned value_ = 0;
  unsigned left_ = 0;
};

struct Cell {
  std::int8_t sign;  // +1, -1, or zero until significant.
  bool visited;      // Coded by this plane's significance propagation pass.
  bool refined;
  bool roi;
};

// A one-cell border simplifies context formation at the four edges. For
// vertically causal coding, the next stripe is also considered insignificant.
struct Neighbours {
  const Cell* center;
  const Cell* above;
  const Cell* below;

  Neighbours(const Cell* cell, unsigned pitch, bool bottom)
      : center(cell), above(cell - pitch), below(bottom ? nullptr : cell + pitch) {}

  // D.3.1, Table D.1. Transpose the axial counts in the HL band.
  unsigned zero_context(unsigned orientation) const {
    unsigned h = unsigned(center[-1].sign != 0) + unsigned(center[1].sign != 0);
    unsigned v = unsigned(above->sign != 0) + unsigned(below && below->sign);
    const unsigned d = unsigned(above[-1].sign != 0) + unsigned(above[1].sign != 0) +
                       unsigned(below && below[-1].sign) + unsigned(below && below[1].sign);
    if (orientation == 3) {
      if (d >= 3)
        return 8;
      if (d == 2)
        return 6 + unsigned(h + v != 0);
      return 3 * d + std::min(h + v, 2U);
    }
    if (orientation == 1)
      std::swap(h, v);
    if (h == 2)
      return 8;
    if (h == 1)
      return v ? 7 : 5 + unsigned(d != 0);
    return v ? 2 + v : std::min(d, 2U);
  }

  // Tables D.2 and D.3. Normalize opposite signs to the same context,
  // reversing the decoded prediction for a negative preferred direction.
  unsigned sign_bit(MQDecoder& input, Contexts& contexts) const {
    const int h = center[-1].sign + center[1].sign;
    const int v = std::clamp(above->sign + (below ? below->sign : 0), -1, 1);
    const auto context = h ? 12 + (h < 0 ? -v : v) : 9 + (v != 0);
    return input.bit(contexts[static_cast<unsigned>(context)]) ^ unsigned(h < 0 || (!h && v < 0));
  }

  unsigned sign_bit(RawBits& input, Contexts& contexts) const {
    return input.bit(contexts[0]);  // D-2: bypass codes the actual sign.
  }
};

class Block {
public:
  Block(unsigned style, unsigned orientation, unsigned bitplanes, unsigned roi_shift,
        std::span<double> output, std::size_t stride, unsigned width, unsigned height)
      : style_(style),
        orientation_(orientation),
        bitplanes_(bitplanes),
        roi_shift_(roi_shift),
        output_(output),
        stride_(stride),
        width_(width),
        height_(height),
        pitch_(width + 2) {
    std::fill_n(cells_.begin(), (height + 2) * pitch_, Cell{});
  }

  void decode(std::span<const Segment> segments, bool reversible, double step) {
    for (const auto& segment : segments) {
      if (!segment.passes || segment.passes > 3 * bitplanes_ - 2 - pass_ ||
          ((style_ & terminate) && segment.passes != 1)) {
        throw Error{ErrorCode::CodecError, 0, "Invalid JPEG 2000 pass count"};
      }
      if (raw(pass_)) {
        RawBits input(segment.bytes, style_);
        decode_passes(input, segment.passes);
      } else {
        MQDecoder input(segment.bytes, MQDecoder::End::ImplicitFill);
        decode_passes(input, segment.passes);
      }
    }
    // Each nonzero magnitude denotes the midpoint of the decoded interval
    // (E-6, r = 1/2). Dropping its final half unit restores the exact integer
    // when the reversible stream contains every bit-plane (E-7).
    for (unsigned y = 0; y < height_; ++y) {
      for (unsigned x = 0; x < width_; ++x) {
        auto& value = output_[y * stride_ + x];
        const auto sign = cell(x, y)->sign;
        value = sign ? sign * (reversible ? std::floor(value) : step * value) : 0;
      }
    }
  }

private:
  Cell* cell(unsigned x, unsigned y) { return cells_.data() + (y + 1) * pitch_ + x + 1; }

  Neighbours neighbours(const Cell* current, unsigned y) const {
    return {current, pitch_, (style_ & causal) && y % 4 == 3};
  }

  bool raw(unsigned pass) const { return (style_ & bypass) && pass >= 10 && pass % 3 != 0; }

  bool run_candidate(Cell* start, unsigned y) const {
    for (unsigned i = 0; i < 4; ++i, start += pitch_) {
      if (start->sign || start->visited || neighbours(start, y + i).zero_context(orientation_)) {
        return false;
      }
    }
    return true;
  }

  template <class Input>
  void decode_passes(Input& input, unsigned count) {
    const bool is_raw = raw(pass_);
    for (unsigned i = 0; i < count; ++i, ++pass_) {
      if (raw(pass_) != is_raw) {
        throw Error{ErrorCode::CodecError, 0, "Mixed JPEG 2000 segment modes"};
      }
      const unsigned plane = bitplanes_ - 1 - (pass_ + 2) / 3;
      // Maxshift (H.1): for ROI samples stop updating at the original LSB,
      // but keep decoding their remaining decisions to maintain MQ state.
      const bool roi = plane >= roi_shift_;
      const double unit = std::ldexp(1.0, static_cast<int>(roi ? plane - roi_shift_ : plane));
      const unsigned kind = pass_ % 3;  // cleanup, propagation, refinement

      for (unsigned top = 0; top < height_; top += 4) {
        const auto bottom = std::min(top + 4, height_);
        for (unsigned x = 0; x < width_; ++x) {
          auto y = top;
          bool implied_one = false;
          // D.3.4: only a full four-row column can use run-length coding.
          if (kind == 0 && bottom == top + 4 && run_candidate(cell(x, top), top)) {
            if (!input.bit(contexts_[run])) {
              continue;
            }
            y += 2 * input.bit(contexts_[uniform]);
            y += input.bit(contexts_[uniform]);
            implied_one = true;
          }
          for (; y < bottom; ++y) {
            auto& current = *cell(x, y);
            const auto adjacent = neighbours(&current, y);
            auto& magnitude = output_[y * stride_ + x];
            if (kind == 2) {
              if (current.sign && !current.visited) {
                const auto context =
                    current.refined ? 16U : 14 + unsigned(adjacent.zero_context(orientation_) != 0);
                const auto bit = input.bit(contexts_[context]);
                if (current.roi == roi) {
                  magnitude += (bit ? 0.5 : -0.5) * unit;
                }
                current.refined = true;
              }
              continue;
            }

            if (current.sign || current.visited) {
              if (kind == 0)
                current.visited = false;
              continue;
            }
            const auto context = adjacent.zero_context(orientation_);
            if (kind == 1) {
              if (!context)
                continue;
              current.visited = true;
            }
            if (implied_one || input.bit(contexts_[context])) {
              current.sign = adjacent.sign_bit(input, contexts_) ? -1 : 1;
              current.roi = roi;
              magnitude = 1.5 * unit;
              implied_one = false;
            }
          }
        }
      }
      if (kind == 0 && (style_ & segmentation)) {
        unsigned symbol = 0;
        for (unsigned j = 0; j < 4; ++j) symbol = symbol * 2 + input.bit(contexts_[uniform]);
        if (symbol != 10)
          throw Error{ErrorCode::CodecError, 0, "Invalid JPEG 2000 segmentation symbol"};
      }
      if (style_ & reset)
        contexts_ = initial_contexts();
    }
  }

  unsigned style_, orientation_, bitplanes_, roi_shift_;
  std::span<double> output_;
  std::size_t stride_;
  unsigned width_, height_, pitch_;
  unsigned pass_ = 0;
  Contexts contexts_ = initial_contexts();
  // Part 1 bounds both dimensions at 1024 and the area at 4096. A 4x1024
  // block therefore has the largest area after adding the one-cell border.
  std::array<Cell, (4 + 2) * (1024 + 2)> cells_;
};

}  // namespace

void decode_block(std::span<const Segment> segments, unsigned style, unsigned orientation,
                  unsigned bitplanes, unsigned roi_shift, bool reversible, double step,
                  std::span<double> output, std::size_t stride, unsigned width, unsigned height) {
  if (!width || !height || width > 1024 || height > 1024 || width * height > 4096 ||
      stride < width || output.size() < width || (output.size() - width) / stride < height - 1 ||
      style > 63 || orientation > 3 || roi_shift > 255 || bitplanes > 37 + roi_shift ||
      (!bitplanes && !segments.empty())) {
    throw Error{ErrorCode::CodecError, 0, "Invalid JPEG 2000 code-block"};
  }
  Block block(style, orientation, bitplanes, roi_shift, output, stride, width, height);
  block.decode(segments, reversible, step);
}

}  // namespace vellum::codec::jpx
