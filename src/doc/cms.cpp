#include "cms.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <optional>
#include <utility>

#include "vellum/crypto/asn1.hpp"
#include "vellum/crypto/pkcs12.hpp"
#include "vellum/crypto/primitives.hpp"
#include "vellum/crypto/store.hpp"

namespace vellum::doc::detail {
namespace {

using namespace crypto;
using View = DerView;
using Bytes = DerBytes;

constexpr std::string_view kData = "1.2.840.113549.1.7.1";
constexpr std::string_view kSignedData = "1.2.840.113549.1.7.2";
constexpr std::string_view kContentType = "1.2.840.113549.1.9.3";
constexpr std::string_view kMessageDigest = "1.2.840.113549.1.9.4";
constexpr std::string_view kSigningTime = "1.2.840.113549.1.9.5";
constexpr std::string_view kSigningCert = "1.2.840.113549.1.9.16.2.12";
constexpr std::string_view kSigningCertV2 = "1.2.840.113549.1.9.16.2.47";
constexpr std::string_view kTimestamp = "1.2.840.113549.1.9.16.2.14";
constexpr std::string_view kTstInfo = "1.2.840.113549.1.9.16.1.4";

Error invalid(std::string message) {
  return {ErrorCode::SyntaxError, 0, std::move(message)};
}

Result<std::string> read_oid(DerReader& reader) {
  auto value = reader.read(0x06);
  if (!value) {
    return value.error();
  }
  return value.value().oid();
}

Result<DerValue> single(DerReader reader, std::uint8_t tag) {
  auto value = reader.read(tag);
  if (!value) {
    return value.error();
  }
  if (!reader.empty()) {
    return invalid("Unexpected trailing CMS elements");
  }
  return value;
}

struct SignedData {
  unsigned version = 0;
  DerValue algorithms;
  DerValue certificates;
  DerValue signer;
  View encapsulated;
};

Result<SignedData> parse_signed_data(View slot, const SecurityLimits& limits, bool tsa) {
  auto content = DerReader(slot, limits).read(0x30);
  if (!content) {
    return content.error();
  }
  if (std::ranges::any_of(slot.subspan(content.value().encoded.size()),
                          [](std::byte b) { return b != std::byte{}; })) {
    return invalid("Non-zero padding after CMS ContentInfo");
  }
  auto wrapper = content.value().reader();
  auto oid = read_oid(wrapper);
  auto value = single(wrapper, 0xa0);
  if (!oid || oid.value() != kSignedData || !value) {
    return invalid("Expected CMS SignedData");
  }
  auto sequence = single(value.value().reader(), 0x30);
  if (!sequence) {
    return sequence.error();
  }
  auto fields = sequence.value().reader();
  auto version = fields.read(0x02);
  auto algorithms = fields.read(0x31);
  auto encap = fields.read(0x30);
  auto certs = fields.read(0xa0);
  if (!version || !algorithms || !encap || !certs) {
    return invalid("Incomplete CMS SignedData");
  }
  const auto v = version.value().value;
  if (v.size() != 1 || (v.front() != std::byte{1} && v.front() != std::byte{3} &&
                        v.front() != std::byte{4} && v.front() != std::byte{5})) {
    return invalid("Invalid CMS SignedData version");
  }
  auto eci = encap.value().reader();
  auto type = read_oid(eci);
  if (!type || type.value() != (tsa ? kTstInfo : kData) || (tsa && v.front() == std::byte{1})) {
    return invalid("Unexpected CMS encapsulated content type");
  }
  View payload;
  if (!eci.empty()) {
    auto explicit_data = single(eci, 0xa0);
    if (!explicit_data) {
      return explicit_data.error();
    }
    auto data = single(explicit_data.value().reader(), 0x04);
    if (!data || data.value().value.empty()) {
      return invalid("Invalid CMS encapsulated content");
    }
    payload = data.value().value;
  }
  if (fields.peek_tag() == 0xa1 && !fields.read()) {
    return invalid("Invalid CMS revocation data");
  }
  auto signers = single(fields, 0x31);
  if (!signers) {
    return signers.error();
  }
  auto signer = single(signers.value().reader(), 0x30);
  if (!signer) {
    return invalid("Expected exactly one PDF CMS SignerInfo");
  }
  return SignedData{std::to_integer<unsigned>(v.front()), algorithms.value(), certs.value(),
                    signer.value(), payload};
}

Result<X509Certificate> select_certificate(const DerValue& sid, DerReader certificates,
                                           const SecurityLimits& limits,
                                           std::vector<X509Certificate>& chain) {
  View issuer, serial;
  if (sid.tag == 0x30) {
    auto identifier = sid.reader();
    auto name = identifier.read(0x30);
    auto number = identifier.read(0x02);
    if (!name || !number || !identifier.empty()) {
      return invalid("Invalid CMS issuer and serial");
    }
    issuer = name.value().encoded;
    serial = number.value().encoded;
  } else if (sid.tag != 0x80 || sid.value.empty()) {
    return invalid("Invalid CMS signer identifier");
  }
  std::optional<X509Certificate> match;
  std::size_t count = 0;
  while (!certificates.empty()) {
    if (++count > 128)
      return invalid("Too many CMS certificates");
    auto encoded = certificates.read();
    if (!encoded) {
      return encoded.error();
    }
    if (encoded.value().tag != 0x30) {
      continue;
    }
    auto parsed = parse_x509_certificate(encoded.value().encoded, limits);
    if (!parsed) {
      continue;  // Unsupported unrelated certificates cannot be used to establish trust.
    }
    const auto& cert = parsed.value();
    const bool matches = sid.tag == 0x80
                             ? std::ranges::equal(cert.subject_key_identifier, sid.value)
                             : std::ranges::equal(cert.issuer_der, issuer) &&
                                   std::ranges::equal(cert.serial_der, serial);
    if (matches) {
      if (match) {
        return invalid("Ambiguous CMS signing certificate");
      }
      match = std::move(parsed.value());
    } else {
      chain.push_back(std::move(parsed.value()));
    }
  }
  if (!match) {
    return invalid("No embedded certificate matches the CMS signer");
  }
  return std::move(*match);
}

// The first ESSCertID(v2) identifies the actual signer. Additional chain
// certificates and policies are outside the scope of integrity checking.
Result<void> check_cert_id(DerReader values, bool v2, const X509Certificate& cert) {
  auto outer = single(values, 0x30);
  if (!outer) {
    return outer.error();
  }
  auto certs = outer.value().reader().read(0x30);
  if (!certs) {
    return certs.error();
  }
  auto first = certs.value().reader().read(0x30);
  if (!first) {
    return first.error();
  }
  auto id = first.value().reader();
  auto algorithm = v2 ? DigestAlgorithm::Sha256 : DigestAlgorithm::Sha1;
  if (v2 && id.peek_tag() == 0x30) {
    auto explicit_hash = read_digest(id);
    if (!explicit_hash) {
      return explicit_hash.error();
    }
    algorithm = explicit_hash.value();
  }
  auto expected = id.read(0x04);
  if (!expected || !constant_time_equal(expected.value().value, hash(algorithm, cert.raw_der))) {
    return invalid("CMS signing certificate hash mismatch");
  }
  if (!id.empty()) {
    // ESS IssuerSerial uses GeneralNames, unlike SignerInfo's bare Name.
    auto issuer_serial = single(id, 0x30);
    if (!issuer_serial) {
      return issuer_serial.error();
    }
    auto fields = issuer_serial.value().reader();
    auto names = fields.read(0x30);
    auto serial = single(fields, 0x02);
    if (!names || !serial || !std::ranges::equal(serial.value().encoded, cert.serial_der)) {
      return invalid("CMS signing certificate serial mismatch");
    }
    auto issuer = single(names.value().reader(), 0xa4);
    if (!issuer || !std::ranges::equal(issuer.value().value, cert.issuer_der)) {
      return invalid("CMS signing certificate issuer mismatch");
    }
  }
  return {};
}

Result<View> signed_digest(DerReader attrs, const X509Certificate& cert, bool cades, bool tsa) {
  View previous, digest;
  bool has_type = false, has_digest = false, has_time = false, has_v1 = false, has_v2 = false;
  while (!attrs.empty()) {
    auto encoded = attrs.read(0x30);
    if (!encoded) {
      return encoded.error();
    }
    if (std::ranges::lexicographical_compare(encoded.value().encoded, previous)) {
      return invalid("CMS signed attributes are not in DER order");
    }
    previous = encoded.value().encoded;
    auto attr = encoded.value().reader();
    auto oid = read_oid(attr);
    auto values = single(attr, 0x31);
    if (!oid || !values || values.value().value.empty()) {
      return invalid("Invalid CMS attribute");
    }
    auto set = values.value().reader();
    if (oid.value() == kContentType) {
      auto type = read_oid(set);
      if (has_type || !type || !set.empty() || type.value() != (tsa ? kTstInfo : kData)) {
        return invalid("Invalid CMS contentType attribute");
      }
      has_type = true;
    } else if (oid.value() == kMessageDigest) {
      auto octets = single(set, 0x04);
      if (has_digest || !octets) {
        return invalid("Invalid CMS messageDigest attribute");
      }
      has_digest = true;
      digest = octets.value().value;
    } else if (oid.value() == kSigningTime) {
      auto time = set.read();
      if (has_time || !time || !set.empty() ||
          (time.value().tag != 0x17 && time.value().tag != 0x18)) {
        return invalid("Invalid CMS signingTime attribute");
      }
      has_time = true;
    } else if (oid.value() == kSigningCert || oid.value() == kSigningCertV2) {
      const bool v2 = oid.value() == kSigningCertV2;
      if (std::exchange(v2 ? has_v2 : has_v1, true)) {
        return invalid("Duplicate signing certificate attribute");
      }
      auto checked = check_cert_id(set, v2, cert);
      if (!checked) {
        return checked.error();
      }
    }
  }
  if (!has_type || !has_digest) {
    return invalid("Missing CMS contentType or messageDigest");
  }
  if (cades && !has_v1 && !has_v2) {
    return invalid("Missing CAdES signing certificate attribute");
  }
  return digest;
}

Bytes attribute(std::string_view oid, View value) {
  return der_sequence({der_oid(oid), der_set({value})});
}

// RFC 3161 §2.4.2. DER reader validates the calendar including fractional seconds.
Result<std::string> tst_time(View info, View signature, const X509Certificate& tsa,
                             const SecurityLimits& limits) {
  auto sequence = single(DerReader(info, limits), 0x30);
  if (!sequence)
    return sequence.error();
  auto fields = sequence.value().reader();
  auto version = fields.read(0x02);
  auto policy = read_oid(fields);
  auto imprint = fields.read(0x30);
  auto serial = fields.read(0x02);
  auto time = fields.read(0x18);
  if (!version || !std::ranges::equal(version.value().encoded, der_integer(1)) || !policy ||
      !imprint || !serial || !time || serial.value().value.front() >= std::byte{128})
    return invalid("Malformed RFC 3161 TSTInfo");
  auto digest = imprint.value().reader();
  auto algorithm = read_digest(digest);
  auto value = single(digest, 0x04);
  if (!algorithm || algorithm.value() == DigestAlgorithm::Sha1 || !value ||
      !constant_time_equal(value.value().value, hash(algorithm.value(), signature)))
    return invalid("RFC 3161 signature imprint mismatch");
  if (fields.peek_tag() == 0x30) {
    auto accuracy = fields.read(0x30);
    if (!accuracy)
      return accuracy.error();
    auto parts = accuracy.value().reader();
    for (std::uint8_t tag : std::array<std::uint8_t, 3>{2, 128, 129}) {
      if (parts.peek_tag() != tag)
        continue;
      auto part = parts.read(tag);
      if (!part || part.value().value.empty() || part.value().value.front() >= std::byte{128})
        return invalid("Invalid timestamp accuracy");
      if (tag != 2) {
        auto v = part.value().value;
        if (v.size() > 2 || (v.size() == 2 && v[0] == std::byte{} && v[1] < std::byte{128}) ||
            BigInt::from_bytes(v).is_zero() || BigInt::from_bytes(v) > BigInt(999))
          return invalid("Invalid timestamp accuracy fraction");
      }
    }
    if (!parts.empty())
      return invalid("Unexpected timestamp accuracy field");
  }
  if (fields.peek_tag() == 1 && !fields.read(1))
    return invalid("Invalid timestamp ordering");
  if (fields.peek_tag() == 2 && !fields.read(2))
    return invalid("Invalid timestamp nonce");
  if (fields.peek_tag() == 0xa0) {
    auto name = fields.read(0xa0);
    if (!name)
      return name.error();
    auto names = name.value().reader();
    auto hint = names.read();
    if (!hint || !names.empty())
      return invalid("Invalid TSA name");
    const auto& general = hint.value();
    const bool subject = general.tag == 0xa4 && std::ranges::equal(general.value, tsa.subject_der);
    if (!subject && !std::ranges::any_of(tsa.subject_alt_names, [&](const auto& alt) {
          return std::ranges::equal(alt, general.encoded);
        }))
      return invalid("TSA name does not match certificate");
  }
  if (fields.peek_tag() == 0xa1) {
    auto extensions = fields.read(0xa1);
    if (!extensions)
      return extensions.error();
    auto items = extensions.value().reader();
    while (!items.empty()) {
      auto ext = items.read(0x30);
      if (!ext)
        return ext.error();
      auto item = ext.value().reader();
      if (!read_oid(item) || !single(item, 0x04))
        return invalid("Unsupported critical TSA extension");
    }
  }
  if (!fields.empty())
    return invalid("Unexpected TSTInfo fields");
  return time.value().text();
}

Result<void> verify_data(View slot, View first, View second, const SecurityLimits& limits,
                         const Trust& trust, SignatureInfo& info, bool tsa);

Result<void> verify_token(View token, View signature, const SecurityLimits& limits,
                          const Trust& trust, SignatureInfo& info) {
  SignatureInfo stamp;
  auto checked = verify_data(token, signature, {}, limits, trust, stamp, true);
  if (!checked)
    return checked.error();
  if (!stamp.digest_valid || !stamp.signature_valid || stamp.timestamp_time.empty())
    return invalid("Invalid timestamp CMS signature or digest");
  info.timestamp_valid = true;
  info.timestamp_trusted = stamp.trusted;
  info.timestamp_time = std::move(stamp.timestamp_time);
  info.tsa_name = stamp.certificate->subject_cn;
  return {};
}

Result<void> unsigned_attributes(DerReader attrs, View signature, const SecurityLimits& limits,
                                 const Trust& trust, SignatureInfo& info) {
  View token;
  while (!attrs.empty()) {
    auto attribute_value = attrs.read(0x30);
    if (!attribute_value)
      return attribute_value.error();
    auto fields = attribute_value.value().reader();
    auto id = read_oid(fields);
    auto values = single(fields, 0x31);
    if (!id || !values || values.value().value.empty())
      return invalid("Invalid unsigned CMS attribute");
    if (id.value() == kTimestamp) {
      if (std::exchange(info.timestamp_present, true))
        return invalid("Duplicate timestamp token");
      auto content = single(values.value().reader(), 0x30);
      if (!content)
        return content.error();
      token = content.value().encoded;
    }
  }
  if (!token.empty())
    return verify_token(token, signature, limits, trust, info);
  return {};
}

Result<void> verify_data(View slot, View first, View second, const SecurityLimits& limits,
                         const Trust& trust, SignatureInfo& info, bool tsa) {
  auto parsed = parse_signed_data(slot, limits, tsa);
  if (!parsed) {
    return parsed.error();
  }
  const auto& data = parsed.value();
  auto signer = data.signer.reader();
  auto version = signer.read(0x02);
  auto sid = signer.read();
  if (!version || !sid || version.value().value.size() != 1 ||
      (sid.value().tag == 0x80 && data.version < 3) ||
      version.value().value.front() != (sid.value().tag == 0x80 ? std::byte{3} : std::byte{1})) {
    return invalid("Invalid CMS SignerInfo version or identifier");
  }
  std::vector<X509Certificate> chain;
  auto match = select_certificate(sid.value(), data.certificates.reader(), limits, chain);
  if (!match) {
    return match.error();
  }
  const auto& cert = match.value();
  info.certificate = CertificateInfo{
      cert.subject_cn,
      cert.issuer_cn,
      cert.serial_hex,
      cert.not_before,
      cert.not_after,
      cert.ec_public_key ? (cert.ec_public_key->curve == EcCurve::P256 ? 256U : 384U)
                         : cert.public_key.n.bit_length()};
  auto algorithm = read_digest(signer);
  if (!algorithm) {
    return algorithm.error();
  }
  const auto& alg = algorithm.value();
  auto algorithms = data.algorithms.reader();
  bool declared = false;
  while (!algorithms.empty()) {
    auto oid = read_digest(algorithms);
    if (!oid) {
      return oid.error();
    }
    if (oid.value() == alg) {
      declared = true;
    }
  }
  if (!declared) {
    return invalid("CMS signer digest missing from digestAlgorithms");
  }
  std::optional<DerValue> attrs;
  if (signer.peek_tag() == 0xa0) {
    auto value = signer.read();
    if (!value) {
      return value.error();
    }
    attrs = value.value();
  }
  auto identifier = signer.read(0x30);
  if (!identifier)
    return identifier.error();
  auto scheme = signature_algorithm(identifier.value().encoded, alg);
  if (!scheme)
    return scheme.error();
  const auto kind = scheme.value().kind;
  info.algorithm = kind == SignatureAlgorithm::Pss ? "RSA-PSS"
                   : kind == SignatureAlgorithm::Ecdsa
                       ? (info.certificate->key_bits == 256 ? "ECDSA P-256" : "ECDSA P-384")
                       : "RSA PKCS#1 v1.5";
  info.algorithm += alg == DigestAlgorithm::Sha384   ? " / SHA-384"
                    : alg == DigestAlgorithm::Sha512 ? " / SHA-512"
                    : alg == DigestAlgorithm::Sha256 ? " / SHA-256"
                                                     : " / SHA-1";
  auto signature = signer.read(0x04);
  if (!signature || (!signer.empty() && !single(signer, 0xa1))) {
    return invalid("Malformed CMS SignerInfo signature");
  }

  // adbe.pkcs7.sha1 encapsulates the SHA-1 of the PDF as the CMS content.
  // The SignerInfo digest is then applied to those twenty bytes.
  const bool legacy = info.sub_filter == "adbe.pkcs7.sha1";
  const bool cades = tsa || info.sub_filter == "ETSI.CAdES.detached";
  if (cades && !attrs) {
    return invalid("Missing CAdES signed attributes");
  }
  if (tsa ? data.encapsulated.empty()
          : (legacy ? data.encapsulated.size() != 20 : !data.encapsulated.empty())) {
    return invalid("CMS content does not match the PDF SubFilter");
  }
  bool matches = !legacy || constant_time_equal(sha1(first, second), data.encapsulated);
  auto digest = (legacy || tsa) ? hash(alg, data.encapsulated) : hash(alg, first, second);
  if (attrs) {
    auto expected = signed_digest(attrs->reader(), cert, cades, tsa);
    if (!expected) {
      return expected.error();
    }
    matches = matches && constant_time_equal(expected.value(), digest);
    // RFC 5652 section 5.4 requires a SET OF tag in the signature input.
    digest = hash(alg, der_tlv(0x31, attrs->value));
  }
  info.signature_valid = verify_signature(cert, scheme.value(), digest, signature.value().value);
  info.digest_valid = matches && (attrs.has_value() || info.signature_valid);
  if (!info.digest_valid) {
    info.issues.emplace_back("PDF byte range digest mismatch");
  }
  if (!info.signature_valid) {
    info.issues.emplace_back("Invalid CMS signature");
  }
  auto when = trust.now;
  if (tsa) {
    if (!info.signature_valid || !info.digest_valid || alg == DigestAlgorithm::Sha1 ||
        !cert.timestamp_only || !cert.can_sign || cert.unsupported_critical || cert.ca)
      return invalid("Invalid TSA signature or certificate purpose");
    auto time = tst_time(data.encapsulated, first, cert, limits);
    if (!time)
      return time.error();
    when = utc_seconds(time.value());
    if (when > trust.now || when < utc_seconds(cert.not_before) ||
        when > utc_seconds(cert.not_after))
      return invalid("Timestamp outside TSA validity or in the future");
    info.timestamp_time = std::move(time.value());
  } else if (!signer.empty()) {
    auto attributes = single(signer, 0xa1);
    if (!attributes)
      return attributes.error();
    auto status = unsigned_attributes(attributes.value().reader(), signature.value().value, limits,
                                      trust, info);
    if (!status)
      info.issues.push_back(status.error().message);
    if (info.timestamp_trusted)
      when = utc_seconds(info.timestamp_time);
  }
  validate_chain(trust, cert, chain, when, tsa, info);
  return {};
}

}  // namespace

Result<void> verify_cms(View slot, View first, View second, const SecurityLimits& limits,
                        const Trust& trust, SignatureInfo& info) {
  return verify_data(slot, first, second, limits, trust, info, false);
}

Result<SigningIdentity> signing_identity(const SignOptions& opts, const SecurityLimits& limits) {
  SigningIdentity identity;
  const bool files = !opts.cert_pem_or_der.empty() || !opts.key_pem_or_der.empty();
  if (int(files) + int(!opts.pkcs12.empty()) + int(!opts.store_id.empty()) != 1)
    return invalid("Choose one signing identity");
  if (!opts.store_id.empty()) {
    auto store = list_signing_certificates();
    if (!store)
      return store.error();
    auto found = std::ranges::find(store.value(), opts.store_id, &StoreCertificate::id);
    if (found == store.value().end())
      return invalid("Signing certificate not found in MY store");
    identity.leaf = std::move(found->certificate);
    identity.chain = std::move(found->chain);
  } else {
    Pkcs12 pfx;
    std::string_view key = opts.key_pem_or_der;
    if (!opts.pkcs12.empty()) {
      auto parsed = parse_pkcs12(std::as_bytes(std::span(opts.pkcs12)), opts.password, limits);
      if (!parsed)
        return parsed.error();
      pfx = std::move(parsed.value());
      key = {reinterpret_cast<const char*>(pfx.key_der.data()), pfx.key_der.size()};
      for (const auto& bytes : pfx.certificates) {
        auto cert = parse_x509_certificate(bytes, limits);
        if (!cert)
          return cert.error();
        identity.chain.push_back(std::move(cert.value()));
      }
    } else {
      auto certs = certificate_bundle(opts.cert_pem_or_der, limits);
      if (!certs)
        return certs.error();
      identity.chain = std::move(certs.value());
    }
    auto rsa = parse_rsa_private_key(key, limits);
    if (rsa)
      identity.rsa = std::move(rsa.value());
    else {
      auto ec = parse_ec_private_key(key, limits);
      if (!ec)
        return invalid("Invalid RSA or EC signing key");
      identity.ec = std::move(ec.value());
    }
    auto matches = [&](const X509Certificate& cert) {
      if (cert.ec_public_key)
        return identity.ec && identity.ec->public_key == *cert.ec_public_key;
      return identity.rsa && identity.rsa->n == cert.public_key.n &&
             identity.rsa->e == cert.public_key.e;
    };
    auto found = std::ranges::find_if(identity.chain, matches);
    if (found == identity.chain.end())
      return invalid("Signing key does not match the X.509 certificate");
    if (std::find_if(found + 1, identity.chain.end(), matches) != identity.chain.end())
      return invalid("Ambiguous signing certificate");
    identity.leaf = std::move(*found);
    identity.chain.erase(found);
  }
  const auto& cert = identity.leaf;
  if (!cert.can_sign || !cert.document_usage || cert.unsupported_critical)
    return invalid("Certificate does not permit document signatures");
  if (cert.ec_public_key && opts.rsa_pss)
    return invalid("RSA-PSS requires an RSA key");
  if (identity.chain.size() >= 128 || identity.chain.size() >= limits.max_container_elements)
    return invalid("Too many signing certificates");
  return identity;
}

Result<Bytes> sign_cms(View first, View second, const SigningIdentity& identity,
                       const SignOptions& opts, std::string_view utc,
                       const SecurityLimits& limits) {
  const auto& cert = identity.leaf;
  const auto& sub_filter = opts.sub_filter;
  const auto constraint = identity.rsa && identity.rsa->pss_constraints
                              ? identity.rsa->pss_constraints
                              : cert.pss_constraints;
  const auto algorithm = opts.digest.value_or(
      constraint                                                         ? constraint->hash
      : cert.ec_public_key && cert.ec_public_key->curve == EcCurve::P384 ? DigestAlgorithm::Sha384
                                                                         : DigestAlgorithm::Sha256);
  if (algorithm == DigestAlgorithm::Sha1 || hash_oid(algorithm).empty())
    return invalid("Signing requires SHA-2");
  const auto pss = opts.rsa_pss || cert.pss_only || (identity.rsa && identity.rsa->pss_only);
  const auto width = hash(algorithm, {}).size();
  RsaPssParameters params{algorithm, constraint ? constraint->mgf : algorithm, width};
  if (constraint)
    params.salt = std::max(params.salt, constraint->salt);
  if (cert.pss_constraints)
    params.salt = std::max(params.salt, cert.pss_constraints->salt);
  if (pss && !identity.rsa && (params.salt != width || params.mgf != algorithm))
    return invalid("Unsupported Windows RSA-PSS constraints");
  const auto kind = cert.ec_public_key ? SignatureAlgorithm::Ecdsa
                    : pss              ? SignatureAlgorithm::Pss
                                       : SignatureAlgorithm::Rsa;
  const bool legacy = sub_filter == "adbe.pkcs7.sha1";
  const auto data = der_oid(kData);
  auto encap = der_sequence({data});
  Bytes digest;
  if (legacy) {
    const auto content = sha1(first, second);
    digest = hash(algorithm, content);
    encap = der_sequence({data, der_context_explicit(0, der_octet_string(content))});
  } else {
    digest = hash(algorithm, first, second);
  }
  const auto content_type = attribute(kContentType, data);
  const auto message_digest = attribute(kMessageDigest, der_octet_string(digest));
  const bool short_year = utc >= "1950" && utc < "2050";
  const auto time = short_year ? utc.substr(2) : utc;
  const auto signing_time =
      attribute(kSigningTime, der_tlv(short_year ? 0x17 : 0x18, std::as_bytes(std::span(time))));
  auto attrs = der_set({content_type, signing_time, message_digest});
  if (sub_filter == "ETSI.CAdES.detached") {
    const auto issuer = der_sequence({der_context_explicit(4, cert.issuer_der)});
    const auto issuer_serial = der_sequence({issuer, cert.serial_der});
    const auto id = der_sequence({der_octet_string(sha256(cert.raw_der)), issuer_serial});
    const auto binding = attribute(kSigningCertV2, der_sequence({der_sequence({id})}));
    // PAdES uses the PDF /M entry for the claimed time.
    attrs = der_set({content_type, message_digest, binding});
  }
  const auto encoded = signature_identifier(kind, algorithm, params);
  const auto input = hash(algorithm, attrs);
  auto signature = identity.ec     ? ecdsa_sign(*identity.ec, algorithm, input)
                   : !identity.rsa ? store_sign(opts.store_id, algorithm, input, pss)
                   : pss ? rsa_sign_pss(*identity.rsa, algorithm, input, params.salt, params.mgf)
                         : rsa_sign_pkcs1_v15(*identity.rsa, algorithm, input);
  if (!signature)
    return signature.error();
  auto scheme = signature_algorithm(encoded, algorithm);
  if (!scheme || !verify_signature(cert, scheme.value(), input, signature.value()))
    return invalid("Signature does not match certificate or algorithm constraints");
  Bytes unsigned_attrs;
  if (opts.timestamp) {
    auto token = opts.timestamp(signature.value());
    if (!token)
      return token.error();
    auto content = single(DerReader(token.value(), limits), 0x30);
    if (!content)
      return content.error();
    SignatureInfo stamp;
    const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now())
                         .time_since_epoch()
                         .count();
    auto status =
        verify_token(token.value(), signature.value(), limits, Trust{{}, false, now}, stamp);
    if (!status)
      return status.error();
    unsigned_attrs = der_context_implicit(1, attribute(kTimestamp, token.value()));
  }
  attrs.front() = std::byte{0xa0};  // [0] IMPLICIT SignedAttributes on the wire.
  const auto sha = der_sequence({der_oid(hash_oid(algorithm))});
  const auto sid = der_sequence({cert.issuer_der, cert.serial_der});
  const auto signer = der_sequence({der_integer(1), sid, sha, attrs, encoded,
                                    der_octet_string(signature.value()), unsigned_attrs});
  std::vector<View> certificates{cert.raw_der};
  for (const auto& issuer : identity.chain) certificates.emplace_back(issuer.raw_der);
  std::ranges::sort(certificates,
                    [](View a, View b) { return std::ranges::lexicographical_compare(a, b); });
  Bytes bag;
  for (View certificate : certificates) {
    if (certificate.size() > opts.signature_slot_bytes - bag.size())
      return invalid("Certificate chain exceeds signature slot");
    bag.insert(bag.end(), certificate.begin(), certificate.end());
  }
  const auto signed_data = der_sequence(
      {der_integer(1), der_set({sha}), encap, der_context_implicit(0, bag), der_set({signer})});
  return der_sequence({der_oid(kSignedData), der_context_explicit(0, signed_data)});
}

}  // namespace vellum::doc::detail
