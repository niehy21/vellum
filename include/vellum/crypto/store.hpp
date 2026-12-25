#pragma once

/**
 * @file vellum/crypto/store.hpp
 * @ingroup vellum_crypto
 * @brief OS certificate store integration for enumerating signing credentials and trust validation.
 */

#include "vellum/crypto/rsa.hpp"

namespace vellum::crypto {

struct StoreCertificate {
  std::string id;  // Hex SHA-256 fingerprint of the certificate DER.
  X509Certificate certificate;
  std::vector<X509Certificate> chain;  // Issuers, if available.
};

/// Enumerates user MY certificates with an associated signing key. No private
/// key material is exported. The provider may request a PIN at signing time.
[[nodiscard]] Result<std::vector<StoreCertificate>> list_signing_certificates();
[[nodiscard]] Result<std::vector<std::byte>> store_sign(std::string_view id,
                                                        DigestAlgorithm algorithm,
                                                        std::span<const std::byte> digest,
                                                        bool pss);

/// Offline Windows chain policy at UTC seconds since the Unix epoch. Embedded
/// issuers are additional candidates only. Returns false outside Windows.
[[nodiscard]] bool store_trusted(const X509Certificate& leaf,
                                 std::span<const X509Certificate> issuers, std::int64_t unix_time);

}  // namespace vellum::crypto
