#pragma once

#include "vellum/crypto/asn1.hpp"
#include "vellum/crypto/rsa.hpp"

namespace vellum::crypto::detail {

/// Parse the complete RFC 4055 RSASSA-PSS-params for a key or signature.
[[nodiscard]] Result<RsaPssParameters> read_pss_parameters(DerReader reader);

}  // namespace vellum::crypto::detail
