#pragma once

#include "codec_limits.hpp"
#include "vellum/codec/codec.hpp"

namespace vellum::codec::detail {

// Never count following PDF syntax toward an inline image's expansion budget.
// JPEG can check the framed size before allocating any coefficient or sample buffers.
inline Result<std::size_t> checked_frame_size(std::size_t consumed, std::size_t decoded,
                                              const SecurityLimits& limits) {
  if (decoded > output_limit(consumed, limits)) {
    return Error{ErrorCode::DecompressionLimitExceeded, consumed,
                 "Encoded prefix exceeded expansion budget"};
  }
  return consumed;
}

// The same decoder validates both bounded streams and prefixes. A prefix
// stops at the outer filter's EOD, before reversing any sample predictor.
class FramedCodec : public ICodec {
public:
  Result<std::vector<std::byte>> decode(std::span<const std::byte> input, const cos::CosDict* parms,
                                        const SecurityLimits& limits) const final {
    return decode_impl(input, parms, limits, nullptr);
  }

  Result<std::size_t> probe_encoded_size(std::span<const std::byte> input,
                                         const cos::CosDict* parms,
                                         const SecurityLimits& limits) const final {
    std::size_t consumed = 0;
    auto decoded = decode_impl(input, parms, limits, &consumed);
    if (!decoded) {
      return decoded.error();
    }
    return checked_frame_size(consumed, decoded.value().size(), limits);
  }

private:
  virtual Result<std::vector<std::byte>> decode_impl(std::span<const std::byte> input,
                                                     const cos::CosDict* parms,
                                                     const SecurityLimits& limits,
                                                     std::size_t* consumed) const = 0;
};

}  // namespace vellum::codec::detail
