#pragma once

#include "vellum/crypto/asn1.hpp"
#include "vellum/crypto/ecdsa.hpp"
#include "vellum/doc/signature.hpp"

namespace vellum::doc::detail {

struct SignatureAlgorithm {
  enum Kind { Rsa, Pss, Ecdsa } kind;
  crypto::DigestAlgorithm hash;
  crypto::DigestAlgorithm mgf;
  std::size_t salt;
};

struct Trust {
  std::vector<crypto::X509Certificate> anchors;
  bool use_os;
  std::int64_t now;
};

[[nodiscard]] Result<std::vector<crypto::X509Certificate>> certificate_bundle(
    std::string_view input, const SecurityLimits& limits);
[[nodiscard]] std::int64_t utc_seconds(std::string_view validated_time);
[[nodiscard]] Result<SignatureAlgorithm> signature_algorithm(
    crypto::DerView identifier, std::optional<crypto::DigestAlgorithm> cms_digest = {});
[[nodiscard]] crypto::DerBytes signature_identifier(
    SignatureAlgorithm::Kind kind, crypto::DigestAlgorithm digest,
    std::optional<crypto::RsaPssParameters> pss_override = {});
[[nodiscard]] crypto::DerBytes hash(crypto::DigestAlgorithm algorithm, crypto::DerView first,
                                    crypto::DerView second = {});
[[nodiscard]] std::string_view hash_oid(crypto::DigestAlgorithm algorithm);
[[nodiscard]] Result<crypto::DigestAlgorithm> read_digest(crypto::DerReader& reader);
[[nodiscard]] bool verify_signature(const crypto::X509Certificate& cert,
                                    const SignatureAlgorithm& algorithm, crypto::DerView digest,
                                    crypto::DerView signature);
void validate_chain(const Trust& trust, const crypto::X509Certificate& leaf,
                    std::span<const crypto::X509Certificate> issuers, std::int64_t when,
                    bool timestamp, SignatureInfo& info);

}  // namespace vellum::doc::detail
