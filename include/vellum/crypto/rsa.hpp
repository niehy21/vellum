#pragma once

/**
 * @file vellum/crypto/rsa.hpp
 * @ingroup vellum_crypto
 * @brief Pure C++20 RSA PKCS#1 v1.5 and RSASSA-PSS signing, verification, and X.509 certificate parsing.
 */

#include <compare>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "vellum/crypto/primitives.hpp"

namespace vellum::crypto {

/// Unsigned arithmetic for RSA. Byte conversions use network byte order.
class BigInt {
public:
  BigInt() = default;
  explicit BigInt(std::uint64_t value);
  BigInt(const BigInt&) = default;
  BigInt(BigInt&&) noexcept = default;
  BigInt& operator=(BigInt other) noexcept;
  ~BigInt();

  [[nodiscard]] static BigInt from_bytes(std::span<const std::byte> bytes);
  [[nodiscard]] std::vector<std::byte> to_bytes(std::size_t min_width = 0) const;
  [[nodiscard]] std::size_t bit_length() const noexcept;
  [[nodiscard]] bool is_zero() const noexcept { return limbs_.empty(); }
  [[nodiscard]] bool is_odd() const noexcept { return !is_zero() && (limbs_[0] & 1U); }
  [[nodiscard]] bool operator==(const BigInt&) const noexcept = default;
  [[nodiscard]] std::strong_ordering operator<=>(const BigInt& other) const noexcept;

  [[nodiscard]] BigInt add(const BigInt& other) const;
  [[nodiscard]] Result<BigInt> sub(const BigInt& other) const;
  [[nodiscard]] BigInt mul(const BigInt& other) const;
  [[nodiscard]] Result<std::pair<BigInt, BigInt>> div_mod(const BigInt& divisor) const;
  [[nodiscard]] Result<BigInt> mod_pow(const BigInt& exponent, const BigInt& modulus) const;

private:
  void normalize() noexcept;
  std::vector<std::uint32_t> limbs_;  // Least significant first, no leading zero limbs.
};

struct RsaPublicKey {
  BigInt n, e;
};

/// For a key the salt length is a minimum. A signature specifies the exact length.
struct RsaPssParameters {
  DigestAlgorithm hash, mgf;
  std::size_t salt;

  [[nodiscard]] bool permits(DigestAlgorithm digest, DigestAlgorithm mask,
                             std::size_t length) const noexcept {
    return hash == digest && mgf == mask && length >= salt;
  }
};

/// All BigInt limbs are wiped on destruction and replacement.
struct RsaPrivateKey {
  BigInt n, e, d, p, q, dp, dq, qinv;
  bool pss_only = false;
  std::optional<RsaPssParameters> pss_constraints{};
};

struct EcPublicKey;

struct X509Certificate {
  std::string subject_cn, issuer_cn, serial_hex, not_before, not_after;
  RsaPublicKey public_key;
  // Complete DER encodings including the tag and length, for CMS issuer/serial matching.
  std::vector<std::byte> raw_der, tbs_der, issuer_der, serial_der;
  std::shared_ptr<const EcPublicKey> ec_public_key;
  std::vector<std::byte> subject_key_identifier, authority_key_identifier;
  std::vector<std::byte> subject_der, signature_algorithm_der, signature;
  std::vector<std::vector<std::byte>> subject_alt_names;  // DER GeneralName values.
  std::optional<unsigned> path_length;
  bool ca = false, can_sign = true, can_issue = true;
  bool document_usage = true, timestamp_usage = true;
  bool timestamp_only = false, unsupported_critical = false;
  bool pss_only = false;
  std::optional<RsaPssParameters> pss_constraints;
};

/// Unencrypted, two-prime RSA private keys in PKCS#1 or PKCS#8 format.
[[nodiscard]] Result<RsaPrivateKey> parse_rsa_private_key(std::string_view pem_or_der,
                                                          SecurityLimits limits = {});
[[nodiscard]] Result<RsaPrivateKey> parse_rsa_private_key(std::span<const std::byte> der,
                                                          SecurityLimits limits = {});
/// Decodes the certificate and public key. No trust chain or time validation is performed.
[[nodiscard]] Result<X509Certificate> parse_x509_certificate(std::string_view pem_or_der,
                                                             SecurityLimits limits = {});
[[nodiscard]] Result<X509Certificate> parse_x509_certificate(std::span<const std::byte> der,
                                                             SecurityLimits limits = {});

/// Both operations accept the precomputed binary digest of the signed bytes.
[[nodiscard]] Result<std::vector<std::byte>> rsa_sign_pkcs1_v15(const RsaPrivateKey& key,
                                                                DigestAlgorithm algorithm,
                                                                std::span<const std::byte> digest);
[[nodiscard]] bool rsa_verify_pkcs1_v15(const RsaPublicKey& key, DigestAlgorithm algorithm,
                                        std::span<const std::byte> digest,
                                        std::span<const std::byte> signature);

/// RFC 8017, MGF1. By default the mask uses the message digest algorithm
/// and the salt is as long as the digest, subject to key restrictions.
[[nodiscard]] Result<std::vector<std::byte>> rsa_sign_pss(
    const RsaPrivateKey& key, DigestAlgorithm algorithm, std::span<const std::byte> digest,
    std::optional<std::size_t> salt_length = {}, std::optional<DigestAlgorithm> mgf_hash = {});
[[nodiscard]] bool rsa_verify_pss(const RsaPublicKey& key, DigestAlgorithm algorithm,
                                  std::span<const std::byte> digest,
                                  std::span<const std::byte> signature,
                                  std::optional<std::size_t> salt_length = {},
                                  std::optional<DigestAlgorithm> mgf_hash = {});

/// Deterministic X.509 v3 certificate with fixed validity dates for test fixtures only.
[[nodiscard]] Result<std::vector<std::byte>> create_self_signed_x509_der(
    const RsaPrivateKey& key, std::string_view common_name);

}  // namespace vellum::crypto
