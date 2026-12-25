#pragma once

/**
 * @file vellum/doc/signature.hpp
 * @ingroup vellum_doc
 * @brief CMS/PAdES PDF digital signing (RSA, RSA-PSS, ECDSA), visible signature appearances, trust chains, and RFC 3161 TSA verification.
 */

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "vellum/crypto/rsa.hpp"
#include "vellum/doc/document.hpp"
#include "vellum/doc/font_embed.hpp"

namespace vellum::doc {

struct CertificateInfo {
  std::string subject_cn, issuer_cn, serial_hex, not_before, not_after;
  std::size_t key_bits = 0;
};

struct VerifyOptions {
  std::string trust_anchors_pem;
  bool use_os_trust = false;
};

struct SignatureInfo {
  std::string field_name, filter, sub_filter, signer_name, signing_time, reason, location;
  std::array<std::uint64_t, 4> byte_range{};
  bool covers_whole_document = false;
  bool byte_range_valid = false;
  bool digest_valid = false;
  bool signature_valid = false;
  std::optional<CertificateInfo> certificate;
  std::string algorithm;
  bool chain_valid = false;  // A complete, valid path may terminate at an untrusted root.
  bool trusted = false;
  std::string trust_message;
  bool timestamp_present = false;
  // Imprint, TSA signature, purpose and time checked separately from trust.
  bool timestamp_valid = false;
  bool timestamp_trusted = false;
  std::string timestamp_time, tsa_name;
  std::vector<std::string> issues;
};

class SignatureVerifier {
public:
  /// Trust is opt-in. Integrity alone does not imply trust or a revocation check.
  [[nodiscard]] static Result<std::vector<SignatureInfo>> verify_all(
      const Document& doc, const VerifyOptions& options = {});
};

struct SignatureAppearance {
  std::size_t page_index = 0;
  std::array<double, 4> rect{};  // x0, y0, x1, y1 in PDF default user space.
  std::vector<std::vector<std::array<double, 2>>> strokes;  // Unit pad coordinates, y down.
  std::array<double, 3> ink_color{0.05, 0.19, 0.5};
  std::vector<std::byte> image;  // PNG or JPEG, mutually exclusive with strokes.
  FontSpec font{FontKind::Builtin, "Helvetica"};
  bool show_name = true, show_date = true, show_reason = true, show_location = true;
};

struct SignOptions {
  std::string cert_pem_or_der, key_pem_or_der;
  std::string field_name = "Signature1";
  std::string sub_filter = "adbe.pkcs7.detached";
  std::string signer_name, reason, location;
  std::string signing_time;  // PDF date, e.g. D:20261224120000Z. Defaults to current UTC.
  std::size_t signature_slot_bytes = 8192;
  // Choose a certificate chain and key, a PKCS#12 archive, or a Windows MY thumbprint.
  std::string pkcs12, password, store_id;
  bool rsa_pss = false;
  std::optional<crypto::DigestAlgorithm> digest;
  std::optional<SignatureAppearance> visible;
  // Receives the CMS signature octets. Returns a DER RFC 3161 TimeStampToken.
  std::function<Result<std::vector<std::byte>>(std::span<const std::byte>)> timestamp;
  ~SignOptions();
};

class SignatureSigner {
public:
  /// Append one revision. Reopen the returned bytes before adding another signature.
  [[nodiscard]] static Result<std::vector<std::byte>> sign_incremental(const Document& doc,
                                                                       const SignOptions& opts);
};

}  // namespace vellum::doc
