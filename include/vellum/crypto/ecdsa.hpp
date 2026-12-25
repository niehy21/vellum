#pragma once

/**
 * @file vellum/crypto/ecdsa.hpp
 * @ingroup vellum_crypto
 * @brief Pure C++20 NIST P-256/P-384 ECDSA signing (RFC 6979) and verification.
 */

#include <array>
#include <cstddef>
#include <span>
#include <string_view>
#include <vector>

#include "vellum/crypto/rsa.hpp"

namespace vellum::crypto {

enum class EcCurve { P256, P384 };

struct EcPublicKey {
  EcCurve curve = EcCurve::P256;
  std::vector<std::byte> point;  // SEC 1 uncompressed representation, 04 || X || Y.
  [[nodiscard]] bool operator==(const EcPublicKey& other) const noexcept;
};

struct EcPrivateKey {
  EcPublicKey public_key;
  EcPrivateKey() = default;
  EcPrivateKey(const EcPrivateKey&) = default;
  EcPrivateKey(EcPrivateKey&&) noexcept = default;
  EcPrivateKey& operator=(const EcPrivateKey&) = default;
  EcPrivateKey& operator=(EcPrivateKey&&) noexcept = default;
  ~EcPrivateKey();

  /// Fixed-width, big-endian integer. The storage lives as long as this key.
  [[nodiscard]] std::span<const std::byte> scalar() const noexcept;

private:
  friend Result<EcPrivateKey> ec_private_key_from_scalar(EcCurve, std::span<const std::byte>);
  std::array<std::byte, 48> secret_{};
};

/// Derive and validate the public point for a 32- or 48-byte big-endian scalar.
[[nodiscard]] Result<EcPrivateKey> ec_private_key_from_scalar(EcCurve curve,
                                                              std::span<const std::byte> scalar);
/// Unencrypted SEC 1 (RFC 5915) or PKCS#8. Only named curves are accepted.
[[nodiscard]] Result<EcPrivateKey> parse_ec_private_key(std::string_view pem_or_der,
                                                        SecurityLimits limits = {});
[[nodiscard]] Result<EcPrivateKey> parse_ec_private_key(std::span<const std::byte> der,
                                                        SecurityLimits limits = {});
/// SubjectPublicKeyInfo as in RFC 5480. Also accepts compressed points.
[[nodiscard]] Result<EcPublicKey> parse_ec_public_key(std::string_view pem_or_der,
                                                      SecurityLimits limits = {});
[[nodiscard]] Result<EcPublicKey> parse_ec_public_key(std::span<const std::byte> der,
                                                      SecurityLimits limits = {});
[[nodiscard]] std::vector<std::byte> ec_subject_public_key_info(const EcPublicKey& key);

/// The message is prehashed. The signature is a DER SEQUENCE of INTEGERs (r, s).
[[nodiscard]] Result<std::vector<std::byte>> ecdsa_sign(const EcPrivateKey& key,
                                                        DigestAlgorithm algorithm,
                                                        std::span<const std::byte> digest);
[[nodiscard]] bool ecdsa_verify(const EcPublicKey& key, DigestAlgorithm algorithm,
                                std::span<const std::byte> digest,
                                std::span<const std::byte> signature);

}  // namespace vellum::crypto
