#pragma once

#include <span>
#include <string_view>

#include "certificate.hpp"
#include "vellum/doc/signature.hpp"

namespace vellum::doc::detail {

struct SigningIdentity {
  crypto::X509Certificate leaf;
  std::vector<crypto::X509Certificate> chain;
  std::optional<crypto::RsaPrivateKey> rsa;
  std::optional<crypto::EcPrivateKey> ec;
};

[[nodiscard]] Result<SigningIdentity> signing_identity(const SignOptions& opts,
                                                       const SecurityLimits& limits);
[[nodiscard]] Result<void> verify_cms(crypto::DerView slot, crypto::DerView first,
                                      crypto::DerView second, const SecurityLimits& limits,
                                      const Trust& trust, SignatureInfo& info);
[[nodiscard]] Result<crypto::DerBytes> sign_cms(crypto::DerView first, crypto::DerView second,
                                                const SigningIdentity& identity,
                                                const SignOptions& opts, std::string_view utc,
                                                const SecurityLimits& limits);

[[nodiscard]] Result<void> signature_appearance(Document& doc, cos::CosDict& widget, int rotation,
                                                const SignOptions& opts,
                                                std::string_view common_name, std::string_view utc);

}  // namespace vellum::doc::detail
