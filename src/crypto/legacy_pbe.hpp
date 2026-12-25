#pragma once

#include "vellum/crypto/asn1.hpp"

namespace vellum::crypto::detail {

/// Import only. RFC 7292 uses 2- or 3-key TDEA and 40- or 128-bit RC2.
enum class LegacyCipher { TripleDes, Rc2 };
[[nodiscard]] Result<DerBytes> decrypt_legacy_pbe(LegacyCipher cipher, DerView key, DerView iv,
                                                  DerView ciphertext);

}  // namespace vellum::crypto::detail
