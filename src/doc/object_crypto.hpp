#pragma once

#include "vellum/doc/security.hpp"

namespace vellum::doc::detail {

[[nodiscard]] const cos::CosString* first_id(const cos::CosObject* id);

// Only direct containers are visited. The parser or writer has already checked
// their nesting depth. A random source selects encryption instead of decryption.
[[nodiscard]] Result<void> crypt_strings(cos::CosObject& object, cos::CosRef ref,
                                         const StandardSecurityHandler& handler,
                                         crypto::RandomSource* encrypt_rng = nullptr);
[[nodiscard]] Result<void> crypt_strings(cos::CosDict& dict, cos::CosRef ref,
                                         const StandardSecurityHandler& handler,
                                         crypto::RandomSource* encrypt_rng = nullptr);

[[nodiscard]] bool starts_with_crypt(const cos::CosObject& filters);
[[nodiscard]] Result<CipherMethod> stream_cipher(const cos::CosDict& dict,
                                                 const StandardSecurityHandler& handler);
// Remove the explicit /Crypt stage along with its corresponding /DecodeParms.
[[nodiscard]] Result<void> remove_crypt_filter(cos::CosDict& dict,
                                               const StandardSecurityHandler* handler);

}  // namespace vellum::doc::detail
