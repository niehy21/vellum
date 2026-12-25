#pragma once

/**
 * @file vellum/codec/predictor.hpp
 * @ingroup vellum_codec
 * @brief TIFF Predictor 2 and PNG predictor (10-15) encoder/decoder interfaces.
 */

#include <cstddef>
#include <span>
#include <vector>

#include "vellum/core/result.hpp"
#include "vellum/cos/object.hpp"

namespace vellum::codec {

/// Row layout shared by the Flate and LZW stream filters (ISO 32000-2 §7.4.4.4).
struct PredictorParams {
  int predictor = 1;  // 1 = identity, 2 = TIFF, 10..15 = PNG
  int colors = 1;
  int bits_per_component = 8;
  std::size_t columns = 1;
};

[[nodiscard]] Result<PredictorParams> parse_predictor_params(const cos::CosDict* decode_parms);

[[nodiscard]] Result<std::vector<std::byte>> decode_predictor(std::span<const std::byte> input,
                                                              const PredictorParams& params,
                                                              const SecurityLimits& limits);

[[nodiscard]] Result<std::vector<std::byte>> encode_predictor(std::span<const std::byte> input,
                                                              const PredictorParams& params);

}  // namespace vellum::codec
