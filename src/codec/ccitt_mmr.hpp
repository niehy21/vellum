#pragma once

#include <span>

#include "vellum/core/result.hpp"

namespace vellum::codec::detail {

// T.88 6.2.6. Decode into a checked, zero-filled, black-is-one bitmap.
// Gray-scale planes have no length field and require a T.6 EOFB.
Result<std::size_t> decode_mmr(std::span<const std::byte> data, std::size_t width,
                               std::span<std::byte> bitmap, bool require_eofb);

}  // namespace vellum::codec::detail
