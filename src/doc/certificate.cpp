#include "certificate.hpp"

#include <algorithm>
#include <chrono>

#include "../crypto/pss.hpp"
#include "vellum/crypto/store.hpp"

namespace vellum::doc::detail {
namespace {
using namespace crypto;
using Alg = SignatureAlgorithm;
using Hash = DigestAlgorithm;
using Cert = X509Certificate;

constexpr std::string_view rsa = "1.2.840.113549.1.1.1";
constexpr std::string_view pss = "1.2.840.113549.1.1.10";
constexpr std::string_view mgf1 = "1.2.840.113549.1.1.8";
struct Digest {
  Hash id;
  std::string_view oid, pkcs1, ec;
};
constexpr Digest algorithms[] = {
    {Hash::Sha1, "1.3.14.3.2.26", "1.2.840.113549.1.1.5", "1.2.840.10045.4.1"},
    {Hash::Sha256, "2.16.840.1.101.3.4.2.1", "1.2.840.113549.1.1.11", "1.2.840.10045.4.3.2"},
    {Hash::Sha384, "2.16.840.1.101.3.4.2.2", "1.2.840.113549.1.1.12", "1.2.840.10045.4.3.3"},
    {Hash::Sha512, "2.16.840.1.101.3.4.2.3", "1.2.840.113549.1.1.13", "1.2.840.10045.4.3.4"}};

Error invalid(std::string message) {
  return {ErrorCode::SyntaxError, 0, std::move(message)};
}

bool issued_by(const Cert& cert, const Cert& issuer) {
  auto alg = signature_algorithm(cert.signature_algorithm_der);
  return alg && alg.value().hash != Hash::Sha1 &&
         verify_signature(issuer, alg.value(), hash(alg.value().hash, cert.tbs_der),
                          cert.signature);
}

bool valid_at(const Cert& cert, std::int64_t when) {
  return when >= utc_seconds(cert.not_before) && when <= utc_seconds(cert.not_after);
}

// A path is trusted only if it terminates at a byte-for-byte configured
// anchor. Explore alternative issuers, bounding depth and signature checks
// independently of the (untrusted) bag order.
struct Path {
  const Trust& trust;
  std::span<const Cert> issuers;
  std::int64_t when;
  bool timestamp;
  std::vector<const Cert*> path;
  unsigned budget = 128;
  bool complete = false;
  std::string error = "Missing or untrusted issuer";

  bool walk(const Cert& child, unsigned ca_below) {
    if (!budget || path.size() >= 16)
      return false;
    const bool self = child.issuer_der == child.subject_der;
    if (std::ranges::any_of(trust.anchors,
                            [&](const auto& c) { return c.raw_der == child.raw_der; })) {
      if (!self || issued_by(child, child))
        return true;
      error = "Invalid self-signature";
    } else if (self && issued_by(child, child)) {
      complete = true;
    }
    path.push_back(&child);
    for (std::span<const Cert> pool : {std::span<const Cert>(trust.anchors), issuers}) {
      for (const auto& parent : pool) {
        if (!budget)
          break;
        if (parent.subject_der != child.issuer_der ||
            (!child.authority_key_identifier.empty() && !parent.subject_key_identifier.empty() &&
             child.authority_key_identifier != parent.subject_key_identifier) ||
            std::ranges::any_of(path, [&](auto* c) { return c->raw_der == parent.raw_der; }))
          continue;
        --budget;
        if (!parent.ca || !parent.can_issue || parent.unsupported_critical ||
            !(timestamp ? parent.timestamp_usage : parent.document_usage) ||
            (parent.path_length && ca_below > *parent.path_length)) {
          error = "Issuer constraints or key usage rejected";
          continue;
        }
        if (!valid_at(parent, when)) {
          error = "Issuer expired or not yet valid";
          continue;
        }
        if (!issued_by(child, parent)) {
          error = "Invalid issuer signature";
          continue;
        }
        if (walk(parent, ca_below + (parent.issuer_der != parent.subject_der ? 1U : 0U)))
          return true;
      }
    }
    path.pop_back();
    return false;
  }
};
}  // namespace

Result<std::vector<Cert>> certificate_bundle(std::string_view input, const SecurityLimits& limits) {
  constexpr std::string_view end = "-----END CERTIFICATE-----";
  if (input.empty() || input.size() > limits.max_string_bytes)
    return invalid("Invalid certificate bundle size");
  std::vector<Cert> certs;
  while (!input.empty()) {
    const auto pos = input.starts_with('\x30') ? input.size() : input.find(end);
    if (pos == input.npos ||
        certs.size() >= std::min<std::size_t>(4096, limits.max_container_elements))
      return invalid("Invalid or oversized certificate bundle");
    const auto length = pos == input.size() ? pos : pos + end.size();
    auto cert = parse_x509_certificate(input.substr(0, length), limits);
    if (!cert)
      return cert.error();
    certs.push_back(std::move(cert.value()));
    input.remove_prefix(length);
    input.remove_prefix(std::min(input.size(), input.find_first_not_of(" \t\r\n")));
  }
  return certs;
}

std::int64_t utc_seconds(std::string_view time) {
  using namespace std::chrono;
  auto pair = [&]() {
    const int result = (time[0] - '0') * 10 + (time[1] - '0');
    time.remove_prefix(2);
    return result;
  };
  const bool short_year = time.size() == 13;
  const int y = pair();
  const year yyyy{short_year ? y + (y < 50 ? 2000 : 1900) : y * 100 + pair()};
  const auto month_value = pair();
  const auto date = sys_days(yyyy / month_value / pair());
  const auto hour = hours(pair());
  const auto minute = minutes(pair());
  return (date + hour + minute + seconds(pair())).time_since_epoch().count();
}

DerBytes hash(Hash algorithm, DerView first, DerView second) {
  auto copy = [](const auto& value) { return DerBytes(value.begin(), value.end()); };
  switch (algorithm) {
    case Hash::Sha1:
      return copy(sha1(first, second));
    case Hash::Sha256:
      return copy(sha256(first, second));
    case Hash::Sha384:
      return copy(sha384(first, second));
    case Hash::Sha512:
      return copy(sha512(first, second));
  }
  return {};
}

std::string_view hash_oid(Hash algorithm) {
  for (auto entry : algorithms)
    if (entry.id == algorithm)
      return entry.oid;
  return {};
}

Result<Hash> read_digest(DerReader& reader) {
  auto seq = reader.read(0x30);
  if (!seq)
    return seq.error();
  auto fields = seq.value().reader();
  auto oid = fields.read(0x06);
  if (!oid || (!fields.empty() && (!fields.read(0x05) || !fields.empty())))
    return invalid("Invalid digest identifier");
  const auto id = oid.value().oid().value_or({});
  for (const auto& entry : algorithms)
    if (entry.oid == id)
      return entry.id;
  return invalid("Unsupported digest");
}

Result<Alg> signature_algorithm(DerView identifier, std::optional<Hash> expected) {
  DerReader reader(identifier);
  auto seq = reader.read(0x30);
  if (!seq || !reader.empty())
    return invalid("Invalid signature algorithm");
  auto fields = seq.value().reader();
  auto id = fields.read(0x06);
  if (!id)
    return id.error();
  const auto oid = id.value().oid().value_or({});
  if (oid == pss) {
    auto result = crypto::detail::read_pss_parameters(fields);
    if (!result)
      return result.error();
    const auto& params = result.value();
    if (expected && params.hash != *expected)
      return invalid("Inconsistent RSA-PSS digest");
    return Alg{Alg::Pss, params.hash, params.mgf, params.salt};
  }
  for (const auto& entry : algorithms) {
    if (expected && entry.id != *expected)
      continue;
    if (oid == entry.ec && fields.empty())
      return Alg{Alg::Ecdsa, entry.id, entry.id, 0};
    if ((oid == entry.pkcs1 || (expected && oid == rsa)) &&
        (fields.empty() || (fields.read(0x05) && fields.empty())))
      return Alg{Alg::Rsa, entry.id, entry.id, 0};
  }
  return invalid("Unsupported or inconsistent signature algorithm");
}

DerBytes signature_identifier(Alg::Kind kind, Hash digest,
                              std::optional<RsaPssParameters> pss_override) {
  if (kind == Alg::Pss) {
    const auto choice =
        pss_override.value_or(RsaPssParameters{digest, digest, hash(digest, {}).size()});
    if (choice.hash != digest || digest == Hash::Sha1 || choice.mgf == Hash::Sha1)
      return {};
    const auto sha = der_sequence({der_oid(hash_oid(digest))});
    const auto mask = der_sequence({der_oid(mgf1), der_sequence({der_oid(hash_oid(choice.mgf))})});
    const auto salt =
        choice.salt == 20 ? DerBytes{} : der_context_explicit(2, der_integer(choice.salt));
    const auto params =
        der_sequence({der_context_explicit(0, sha), der_context_explicit(1, mask), salt});
    return der_sequence({der_oid(pss), params});
  }
  if (kind == Alg::Ecdsa) {
    for (auto entry : algorithms)
      if (entry.id == digest)
        return der_sequence({der_oid(entry.ec)});
    return {};
  }
  return der_sequence({der_oid(rsa), der_null()});
}

bool verify_signature(const Cert& cert, const Alg& alg, DerView digest, DerView signature) {
  if (cert.ec_public_key)
    return alg.kind == Alg::Ecdsa && ecdsa_verify(*cert.ec_public_key, alg.hash, digest, signature);
  if (alg.kind == Alg::Pss) {
    if (cert.pss_constraints && !cert.pss_constraints->permits(alg.hash, alg.mgf, alg.salt))
      return false;
    return rsa_verify_pss(cert.public_key, alg.hash, digest, signature, alg.salt, alg.mgf);
  }
  return !cert.pss_only && alg.kind == Alg::Rsa &&
         rsa_verify_pkcs1_v15(cert.public_key, alg.hash, digest, signature);
}

void validate_chain(const Trust& trust, const Cert& leaf, std::span<const Cert> issuers,
                    std::int64_t when, bool timestamp, SignatureInfo& info) {
  if (!valid_at(leaf, when)) {
    info.trust_message = "Certificate expired or not yet valid";
  } else if (leaf.unsupported_critical || !leaf.can_sign ||
             !(timestamp ? leaf.timestamp_only : leaf.document_usage)) {
    info.trust_message = "Certificate purpose, critical extension or key usage rejected";
  } else {
    Path search{trust, issuers, when, timestamp, {}};
    if (search.walk(leaf, 0)) {
      info.chain_valid = info.trusted = true;
      info.trust_message = "Trusted by supplied anchor";
    } else if (trust.use_os && store_trusted(leaf, issuers, when)) {
      info.chain_valid = info.trusted = true;
      info.trust_message = "Trusted by Windows";
    } else {
      info.chain_valid = search.complete;
      info.trust_message = search.complete ? "Untrusted root" : search.error;
    }
  }
}
}  // namespace vellum::doc::detail
