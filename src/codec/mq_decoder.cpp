#include "mq_decoder.hpp"

namespace vellum::codec::detail {

MQDecoder::MQDecoder(std::span<const std::byte> input, End end) : input_(input), end_(end) {
  if (input.empty() && end_ == End::Marker) {
    throw Error{ErrorCode::CodecError, 0, "Empty JBIG2 arithmetic data"};
  }
  c_ = (input.empty() ? 0xffU : std::to_integer<std::uint32_t>(input[0])) << 16;
  byte_in();
  c_ <<= 7;
  ct_ -= 7;
}

void MQDecoder::byte_in() {
  if (bp_ + 1 >= input_.size()) {
    if (end_ == End::Marker) {
      throw Error{ErrorCode::CodecError, bp_, "Truncated JBIG2 arithmetic data"};
    }
    // T.800 D.4.1: synthesize a terminating FF FF pair without copying the segment.
    c_ += 0xff00;
    ct_ = 8;
    return;
  }
  const auto next = std::to_integer<std::uint32_t>(input_[bp_ + 1]);
  if (input_[bp_] == std::byte{0xff}) {
    if (next > 0x8f) {
      // A marker supplies all ones indefinitely. Leave BP at its prefix.
      c_ += 0xff00;
      ct_ = 8;
      return;
    }
    c_ += next << 9;
    ct_ = 7;
  } else {
    c_ += next << 8;
    ct_ = 8;
  }
  ++bp_;
}

// T.88 Table E.1 / T.800 Table C.3. Pack the state index and MPS into one byte per context.
// clang-format off
const MQDecoder::State MQDecoder::states_[] = {
      {0x5601,  1,  1, 1}, {0x3401,  2,  6, 0}, {0x1801,  3,  9, 0}, {0x0ac1,  4, 12, 0},
      {0x0521,  5, 29, 0}, {0x0221, 38, 33, 0}, {0x5601,  7,  6, 1}, {0x5401,  8, 14, 0},
      {0x4801,  9, 14, 0}, {0x3801, 10, 14, 0}, {0x3001, 11, 17, 0}, {0x2401, 12, 18, 0},
      {0x1c01, 13, 20, 0}, {0x1601, 29, 21, 0}, {0x5601, 15, 14, 1}, {0x5401, 16, 14, 0},
      {0x5101, 17, 15, 0}, {0x4801, 18, 16, 0}, {0x3801, 19, 17, 0}, {0x3401, 20, 18, 0},
      {0x3001, 21, 19, 0}, {0x2801, 22, 19, 0}, {0x2401, 23, 20, 0}, {0x2201, 24, 21, 0},
      {0x1c01, 25, 22, 0}, {0x1801, 26, 23, 0}, {0x1601, 27, 24, 0}, {0x1401, 28, 25, 0},
      {0x1201, 29, 26, 0}, {0x1101, 30, 27, 0}, {0x0ac1, 31, 28, 0}, {0x09c1, 32, 29, 0},
      {0x08a1, 33, 30, 0}, {0x0521, 34, 31, 0}, {0x0441, 35, 32, 0}, {0x02a1, 36, 33, 0},
      {0x0221, 37, 34, 0}, {0x0141, 38, 35, 0}, {0x0111, 39, 36, 0}, {0x0085, 40, 37, 0},
      {0x0049, 41, 38, 0}, {0x0025, 42, 39, 0}, {0x0015, 43, 40, 0}, {0x0009, 44, 41, 0},
      {0x0005, 45, 42, 0}, {0x0001, 45, 43, 0}, {0x5601, 46, 46, 0},
};
// clang-format on

unsigned MQDecoder::renormalize(Context& context, const State& state, bool lower) {
  const unsigned mps = context & 1U;
  // Exchange the decisions when the nominal MPS interval is smaller.
  const bool lps = lower != (a_ < state.qe);
  if (lower) {
    a_ = state.qe;
  }

  const unsigned next = lps ? state.nlps : state.nmps;
  context = static_cast<Context>((next << 1) | (mps ^ (lps && state.flip)));
  do {
    if (!ct_) {
      byte_in();
    }
    a_ <<= 1;
    c_ <<= 1;
    --ct_;
  } while (a_ < 0x8000);
  return mps ^ lps;
}

}  // namespace vellum::codec::detail
