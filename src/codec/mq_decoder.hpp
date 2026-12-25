#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include "vellum/core/result.hpp"

namespace vellum::codec::detail {

// T.88 Annex E and T.800 Annex C share the same binary arithmetic decoder.
// JBIG2 requires a marker. JPEG 2000 specifies a byte count and implicit fill.
class MQDecoder {
public:
  using Context = std::uint8_t;
  enum class End { Marker, ImplicitFill };

  MQDecoder(std::span<const std::byte> input, End end);
  // Direct code-register convention. The MPS interval is above
  // Qe. Most decisions do not renormalize or change the context state.
  unsigned bit(Context& context) {
    const auto& state = lookup(context);
    const auto cut = static_cast<std::uint32_t>(state.qe) << 16;
    a_ -= state.qe;
    const bool lower = c_ < cut;
    if (!lower) {
      c_ -= cut;
      if (a_ >= 0x8000) {
        return context & 1U;
      }
    }
    return renormalize(context, state, lower);
  }

  // A blank neighborhood stays blank for eight zero decisions. Only take
  // the shortcut if all eight lie above Qe without a single renormalization.
  bool zero_byte(Context context) {
    const unsigned cost = 8U * lookup(context).qe;
    if ((context & 1U) || a_ < 0x8000U + cost || (c_ >> 16) < cost) {
      return false;
    }
    a_ -= cost;
    c_ -= cost << 16;
    return true;
  }
  std::size_t position() const { return bp_; }

private:
  struct State {
    std::uint16_t qe;
    std::uint8_t nmps;
    std::uint8_t nlps;
    bool flip;
  };
  static const State states_[47];

  const State& lookup(Context context) const {
    const unsigned index = context >> 1;
    if (index >= std::size(states_)) [[unlikely]] {
      throw Error{ErrorCode::CodecError, bp_, "Invalid MQ arithmetic context"};
    }
    return states_[index];
  }

  unsigned renormalize(Context& context, const State& state, bool lower);
  void byte_in();

  std::span<const std::byte> input_;
  End end_;
  std::size_t bp_ = 0;
  std::uint32_t a_ = 0x8000;
  std::uint32_t c_ = 0;
  unsigned ct_ = 0;
};

}  // namespace vellum::codec::detail
