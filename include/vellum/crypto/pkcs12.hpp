#pragma once

/**
 * @file vellum/crypto/pkcs12.hpp
 * @ingroup vellum_crypto
 * @brief Pure C++20 PKCS#12 (.pfx/.p12) archive parser and credential extractor.
 */

#include <string_view>
#include <utility>

#include "vellum/crypto/asn1.hpp"
#include "vellum/crypto/primitives.hpp"

namespace vellum::crypto {

/// Exactly one PKCS#8 private key. Certificates retain the bag order and must be
/// matched to the key by public key, never by position or untrusted attributes.
struct Pkcs12 {
  DerBytes key_der;
  std::vector<DerBytes> certificates;

  Pkcs12() = default;
  Pkcs12(Pkcs12&&) noexcept = default;
  Pkcs12& operator=(Pkcs12&& other) noexcept {
    if (this != &other) {
      secure_zero(key_der);
      key_der = std::move(other.key_der);
      certificates = std::move(other.certificates);
    }
    return *this;
  }
  ~Pkcs12() { secure_zero(key_der); }
};

/// RFC 7292 password integrity mode. Requires a valid MAC before decryption.
/// The password is UTF-8. The caller owns both inputs and must erase them.
[[nodiscard]] Result<Pkcs12> parse_pkcs12(DerView bytes, std::string_view password,
                                          SecurityLimits limits = {});

}  // namespace vellum::crypto
