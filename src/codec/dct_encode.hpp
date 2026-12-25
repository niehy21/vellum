#pragma once

#include "vellum/codec/codec.hpp"

namespace vellum::codec::detail {

[[nodiscard]] Result<std::vector<std::byte>> encode_jpeg(std::span<const std::byte> input,
                                                         const cos::CosDict* parms, int transform);

}  // namespace vellum::codec::detail
