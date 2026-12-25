#include "vellum/crypto/rsa.hpp"

#include <algorithm>
#include <bit>
#include <set>
#include <utility>

#include "montgomery.hpp"
#include "pss.hpp"
#include "vellum/crypto/asn1.hpp"
#include "vellum/crypto/ecdsa.hpp"
#include "vellum/crypto/primitives.hpp"

namespace vellum::crypto {
namespace {

using Word = std::uint32_t;
using Wide = std::uint64_t;
using View = std::span<const std::byte>;
using Bytes = std::vector<std::byte>;

Error invalid(std::string message) {
  return {ErrorCode::SyntaxError, 0, std::move(message)};
}

using detail::accumulate;
using detail::montgomery;
using detail::select_words;
using detail::subtract;

}  // namespace

BigInt::BigInt(std::uint64_t value)
    : limbs_{static_cast<Word>(value), static_cast<Word>(value >> 32)} {
  normalize();
}

BigInt& BigInt::operator=(BigInt other) noexcept {
  limbs_.swap(other.limbs_);
  return *this;
}

BigInt::~BigInt() {
  secure_zero(std::as_writable_bytes(std::span(limbs_)));
}

void BigInt::normalize() noexcept {
  while (!limbs_.empty() && limbs_.back() == 0) {
    limbs_.pop_back();
  }
}

BigInt BigInt::from_bytes(View bytes) {
  BigInt result;
  result.limbs_.resize((bytes.size() + 3) / 4);
  for (std::size_t i = 0; i < bytes.size(); ++i) {
    result.limbs_[i / 4] |= std::to_integer<Word>(bytes[bytes.size() - 1 - i]) << (8 * (i % 4));
  }
  result.normalize();
  return result;
}

Bytes BigInt::to_bytes(std::size_t min_width) const {
  const auto count = (bit_length() + 7) / 8;
  Bytes bytes(std::max(count, min_width));
  for (std::size_t i = 0; i < count; ++i) {
    bytes[bytes.size() - 1 - i] = static_cast<std::byte>((limbs_[i / 4] >> (8 * (i % 4))) & 255U);
  }
  return bytes;
}

std::size_t BigInt::bit_length() const noexcept {
  return is_zero() ? 0
                   : limbs_.size() * 32 - static_cast<std::size_t>(std::countl_zero(limbs_.back()));
}

std::strong_ordering BigInt::operator<=>(const BigInt& other) const noexcept {
  if (auto order = limbs_.size() <=> other.limbs_.size(); order != 0) {
    return order;
  }
  for (auto i = limbs_.size(); i-- != 0;) {
    if (auto order = limbs_[i] <=> other.limbs_[i]; order != 0) {
      return order;
    }
  }
  return std::strong_ordering::equal;
}

BigInt BigInt::add(const BigInt& other) const {
  BigInt result;
  const auto count = std::max(limbs_.size(), other.limbs_.size());
  result.limbs_.resize(count + 1);
  Wide carry = 0;
  for (std::size_t i = 0; i < count; ++i) {
    const Wide sum = carry + (i < limbs_.size() ? limbs_[i] : 0) +
                     (i < other.limbs_.size() ? other.limbs_[i] : 0);
    result.limbs_[i] = static_cast<Word>(sum);
    carry = sum >> 32;
  }
  result.limbs_[count] = static_cast<Word>(carry);
  result.normalize();
  return result;
}

Result<BigInt> BigInt::sub(const BigInt& other) const {
  if (*this < other) {
    return invalid("Unsigned subtraction underflow");
  }
  BigInt result;
  result.limbs_.resize(limbs_.size());
  Wide borrow = 0;
  for (std::size_t i = 0; i < limbs_.size(); ++i) {
    const Wide diff =
        static_cast<Wide>(limbs_[i]) - borrow - (i < other.limbs_.size() ? other.limbs_[i] : 0);
    result.limbs_[i] = static_cast<Word>(diff);
    borrow = diff >> 63;
  }
  result.normalize();
  return result;
}

BigInt BigInt::mul(const BigInt& other) const {
  BigInt result;
  if (is_zero() || other.is_zero()) {
    return result;
  }
  const auto count = limbs_.size();
  result.limbs_.resize(count + other.limbs_.size());
  for (std::size_t i = 0; i < other.limbs_.size(); ++i) {
    result.limbs_[i + count] =
        accumulate(result.limbs_.data() + i, limbs_.data(), other.limbs_[i], count);
  }
  result.normalize();
  return result;
}

Result<std::pair<BigInt, BigInt>> BigInt::div_mod(const BigInt& divisor) const {
  if (divisor.is_zero()) {
    return invalid("Division by zero");
  }
  BigInt quotient, remainder, difference;
  const auto count = divisor.limbs_.size();
  quotient.limbs_.resize(limbs_.size());
  remainder.limbs_.resize(count);
  difference.limbs_.resize(count);
  Word* r = remainder.limbs_.data();
  Word* diff = difference.limbs_.data();
  for (auto i = bit_length(); i-- != 0;) {
    Word carry = (limbs_[i / 32] >> (i % 32)) & 1U;
    for (std::size_t j = 0; j < count; ++j) {
      const Word next = r[j] >> 31;
      r[j] = (r[j] << 1) | carry;
      carry = next;
    }
    const Word borrow = subtract(diff, r, divisor.limbs_.data(), count);
    const Word bit = carry | (borrow ^ 1U);
    select_words(r, diff, r, bit, count);
    quotient.limbs_[i / 32] |= bit << (i % 32);
  }
  quotient.normalize();
  remainder.normalize();
  return std::pair{std::move(quotient), std::move(remainder)};
}

Result<BigInt> BigInt::mod_pow(const BigInt& exponent, const BigInt& modulus) const {
  if (modulus.is_zero()) {
    return invalid("Modulus must be positive");
  }
  if (modulus == BigInt(1)) {
    return BigInt();
  }
  // All reductions below have a known nonzero divisor.
  auto reduce = [&](const BigInt& x) { return x.div_mod(modulus).value().second; };
  if (!modulus.is_odd()) {
    // General binary exponentiation for even moduli. RSA always takes the odd path.
    BigInt result(1);
    const auto base = reduce(*this);
    for (auto i = exponent.bit_length(); i-- != 0;) {
      result = reduce(result.mul(result));
      if ((exponent.limbs_[i / 32] >> (i % 32)) & 1U) {
        result = reduce(result.mul(base));
      }
    }
    return result;
  }
  const auto count = modulus.limbs_.size();
  const auto* n = modulus.limbs_.data();
  // Newton iteration doubles the number of correct inverse bits each step.
  Word inverse = 1;
  for (int i = 0; i < 5; ++i) {
    inverse *= 2U - n[0] * inverse;
  }

  BigInt radix, product, scratch, one(1);
  radix.limbs_.resize(count + 1);
  radix.limbs_[count] = 1;
  auto result = reduce(radix);
  auto base = reduce(result.mul(*this));
  scratch.limbs_.resize(count + 1);
  for (auto* x : {&result, &base, &product, &one}) {
    x->limbs_.resize(count);
  }
  const auto multiply = [&](BigInt& out, const BigInt& a, const BigInt& b) {
    montgomery(out.limbs_.data(), a.limbs_.data(), b.limbs_.data(), n, 0U - inverse, count,
               scratch.limbs_.data());
  };
  // No exponent-indexed table or conditional multiply. Each exponent limb
  // takes the same 32 pairs of Montgomery multiplications.
  for (auto i = exponent.limbs_.size() * 32; i-- != 0;) {
    multiply(result, result, result);
    multiply(product, result, base);
    const Word bit = (exponent.limbs_[i / 32] >> (i % 32)) & 1U;
    select_words(result.limbs_.data(), product.limbs_.data(), result.limbs_.data(), bit, count);
  }
  multiply(result, result, one);
  result.normalize();
  return result;
}

namespace {

constexpr std::string_view kRsa = "1.2.840.113549.1.1.1";
constexpr std::string_view kPss = "1.2.840.113549.1.1.10";
constexpr std::string_view kSha256WithRsa = "1.2.840.113549.1.1.11";
constexpr std::string_view kCommonName = "2.5.4.3";
constexpr std::string_view kSubjectKeyId = "2.5.29.14";

View bytes(std::string_view s) {
  return std::as_bytes(std::span(s));
}

bool valid_public_key(const BigInt& n, const BigInt& e) {
  return n.bit_length() >= 1024 && n.bit_length() <= 4096 && n.is_odd() && e.is_odd() &&
         e.bit_length() > 1 && e < n;
}

bool valid_private_key(const RsaPrivateKey& key) {
  const BigInt one(1);
  if (!valid_public_key(key.n, key.e) || key.d <= one || key.d >= key.n || key.p <= one ||
      key.q <= one || key.p == key.q || !key.p.is_odd() || !key.q.is_odd() ||
      key.p.mul(key.q) != key.n || key.qinv >= key.p) {
    return false;
  }
  const auto pm1 = key.p.sub(one).value();
  const auto qm1 = key.q.sub(one).value();
  return key.d.div_mod(pm1).value().second == key.dp &&
         key.d.div_mod(qm1).value().second == key.dq &&
         key.e.mul(key.dp).div_mod(pm1).value().second == one &&
         key.e.mul(key.dq).div_mod(qm1).value().second == one &&
         key.q.mul(key.qinv).div_mod(key.p).value().second == one;
}

Result<DigestAlgorithm> pss_digest(DerReader reader) {
  auto sequence = reader.read(0x30);
  if (!sequence || !reader.empty())
    return invalid("Invalid RSA-PSS digest algorithm");
  auto fields = sequence.value().reader();
  auto oid = fields.read(0x06);
  if (!oid || (!fields.empty() && (!fields.read(0x05) || !fields.empty())))
    return invalid("Malformed RSA-PSS digest identifier");
  auto name = oid.value().oid().value_or({});
  if (name == "2.16.840.1.101.3.4.2.1")
    return DigestAlgorithm::Sha256;
  if (name == "2.16.840.1.101.3.4.2.2")
    return DigestAlgorithm::Sha384;
  if (name == "2.16.840.1.101.3.4.2.3")
    return DigestAlgorithm::Sha512;
  return invalid("Unsupported RSA-PSS digest");
}

}  // namespace

Result<RsaPssParameters> detail::read_pss_parameters(DerReader reader) {
  auto sequence = reader.read(0x30);
  if (!sequence || !reader.empty())
    return invalid("Expected RSA-PSS parameters");
  auto fields = sequence.value().reader();
  // The supported SHA-2 profile must specify both algorithms explicitly.
  // Missing fields here would select SHA-1 rather than the message hash.
  auto digest = fields.read(0xa0);
  auto mask = fields.read(0xa1);
  if (!digest || !mask)
    return invalid("Expected explicit RSA-PSS hash and mask");
  auto hash = pss_digest(digest.value().reader());
  auto outer = mask.value().reader();
  auto inner = outer.read(0x30);
  if (!inner || !outer.empty())
    return invalid("Invalid RSA-PSS mask");
  auto mgf = inner.value().reader();
  auto oid = mgf.read(0x06);
  auto mask_hash = pss_digest(mgf);
  if (!hash || !oid || oid.value().oid().value_or({}) != "1.2.840.113549.1.1.8" || !mask_hash)
    return invalid("Unsupported RSA-PSS hash or mask");
  RsaPssParameters result{hash.value(), mask_hash.value(), 20};
  if (fields.peek_tag() == 0xa2) {
    auto wrapped = fields.read(0xa2);
    if (!wrapped)
      return wrapped.error();
    auto content = wrapped.value().reader();
    auto n = content.read(0x02);
    if (!n || !content.empty() || n.value().value.size() > 2 ||
        n.value().value[0] >= std::byte{128})
      return invalid("Invalid RSA-PSS salt length");
    result.salt = 0;
    for (auto octet : n.value().value)
      result.salt = result.salt * 256 + std::to_integer<unsigned>(octet);
  }
  if (fields.peek_tag() == 0xa3) {
    auto trailer = fields.read(0xa3);
    if (!trailer || !std::ranges::equal(trailer.value().value, der_integer(1)))
      return invalid("Unsupported RSA-PSS trailer");
  }
  if (!fields.empty())
    return invalid("Invalid RSA-PSS parameters");
  return result;
}

namespace {

// RFC 4055 section 3.3. An absent PSS parameter sequence restricts the key
// to PSS but leaves the hash, mask and salt length unrestricted.
Result<void> read_key_algorithm(const DerValue& sequence, bool& pss_only,
                                std::optional<RsaPssParameters>& constraints) {
  auto alg = sequence.reader();
  auto oid = alg.read(0x06);
  if (!oid)
    return oid.error();
  const auto id = oid.value().oid().value_or({});
  if (id == kRsa && (alg.empty() || (alg.read(0x05) && alg.empty())))
    return {};
  if (id != kPss)
    return invalid("Unsupported RSA key algorithm");
  pss_only = true;
  if (!alg.empty()) {
    auto parameters = detail::read_pss_parameters(alg);
    if (!parameters)
      return parameters.error();
    constraints = parameters.value();
  }
  return {};
}

// The certificate issuer need not use RSA, so check the generic
// AlgorithmIdentifier shape without imposing a specific signature scheme.
bool is_algorithm_identifier(const DerValue& sequence) {
  auto fields = sequence.reader();
  return fields.read(0x06) && (fields.empty() || (fields.read() && fields.empty()));
}

Result<DerValue> sequence_of(View data, SecurityLimits limits) {
  DerReader reader(data, limits);
  auto seq = reader.read(0x30);
  if (!seq) {
    return seq.error();
  }
  if (!reader.empty()) {
    return invalid("Trailing data after DER sequence");
  }
  return seq;
}

bool read_integer(DerReader& reader, BigInt& out) {
  const auto integer = reader.read(0x02);
  if (!integer) {
    return false;
  }
  auto v = integer.value().value;
  // DER positive signed INTEGERs may have a single leading sign octet.
  if (v.empty() || v.front() >= std::byte{0x80}) {
    return false;
  }
  if (v.front() == std::byte{}) {
    v = v.subspan(1);
  }
  if (v.empty() || v.size() > 512) {
    return false;
  }
  out = BigInt::from_bytes(v);
  return true;
}

bool read_version_zero(DerReader& reader) {
  const auto version = reader.read(0x02);
  return version && version.value().value.size() == 1 && version.value().value[0] == std::byte{};
}

Result<RsaPrivateKey> parse_private_key(View der, SecurityLimits limits, std::string_view label) {
  RsaPrivateKey key;
  auto top = sequence_of(der, limits);
  if (!top) {
    return top.error();
  }
  auto fields = top.value().reader();
  if (!read_version_zero(fields)) {
    return invalid("Expected version 0 RSA key");
  }
  if (fields.peek_tag() == 0x30) {
    // RFC 5208 PrivateKeyInfo wraps an entire PKCS#1 RSAPrivateKey.
    auto algorithm = fields.read(0x30);
    auto wrapped = fields.read(0x04);
    if (label == "RSA PRIVATE KEY" || !algorithm || !wrapped ||
        (!fields.empty() && !fields.read(0xa0)) || !fields.empty()) {
      return invalid("Invalid PKCS#8 RSA PrivateKeyInfo");
    }
    if (auto id = read_key_algorithm(algorithm.value(), key.pss_only, key.pss_constraints); !id)
      return id.error();
    auto inner = sequence_of(wrapped.value().value, limits);
    if (!inner) {
      return inner.error();
    }
    fields = inner.value().reader();
    if (!read_version_zero(fields)) {
      return invalid("Expected two-prime RSAPrivateKey");
    }
  } else if (label == "PRIVATE KEY") {
    return invalid("Expected PKCS#8 PrivateKeyInfo");
  }
  for (auto* part : {&key.n, &key.e, &key.d, &key.p, &key.q, &key.dp, &key.dq, &key.qinv}) {
    if (!read_integer(fields, *part)) {
      return invalid("Invalid RSA private key integer");
    }
  }
  if (!fields.empty() || !valid_private_key(key)) {
    return invalid("Inconsistent or unsupported RSA private key");
  }
  return key;
}

Result<RsaPublicKey> parse_public_key(const DerValue& spki, SecurityLimits limits,
                                      X509Certificate& cert) {
  auto fields = spki.reader();
  const auto algorithm = fields.read(0x30);
  const auto bits = fields.read(0x03);
  if (!algorithm || !bits || !fields.empty() || bits.value().value.empty() ||
      bits.value().value.front() != std::byte{}) {
    return invalid("Expected RSA SubjectPublicKeyInfo");
  }
  if (auto id = read_key_algorithm(algorithm.value(), cert.pss_only, cert.pss_constraints); !id)
    return id.error();
  auto seq = sequence_of(bits.value().value.subspan(1), limits);
  if (!seq) {
    return seq.error();
  }
  RsaPublicKey key;
  auto ints = seq.value().reader();
  if (!read_integer(ints, key.n) || !read_integer(ints, key.e) || !ints.empty() ||
      !valid_public_key(key.n, key.e)) {
    return invalid("Invalid or unsupported RSA public key");
  }
  return key;
}

Result<std::string> common_name(const DerValue& name) {
  auto rdns = name.reader();
  std::string cn;
  while (!rdns.empty()) {
    const auto set = rdns.read(0x31);
    if (!set || set.value().value.empty()) {
      return invalid("Malformed X.509 relative distinguished name");
    }
    auto items = set.value().reader();
    while (!items.empty()) {
      const auto item = items.read(0x30);
      if (!item) {
        return item.error();
      }
      auto pair = item.value().reader();
      const auto oid = pair.read(0x06);
      const auto value = pair.read();
      if (!oid || !value || !pair.empty()) {
        return invalid("Malformed X.509 name attribute");
      }
      if (oid.value().oid().value_or({}) == kCommonName) {
        const auto tag = value.value().tag;
        if (tag != 0x0c && tag != 0x13 && tag != 0x16 && tag != 0x1e) {
          return invalid("Unsupported X.509 common name string type");
        }
        auto text = value.value().text();
        if (!text) {
          return text.error();
        }
        cn = std::move(text).value();
      }
    }
  }
  return cn;
}

Result<std::string> read_time(DerReader& validity) {
  const auto time = validity.read();
  if (!time || (time.value().tag != 0x17 && time.value().tag != 0x18)) {
    return invalid("Expected X.509 UTCTime or GeneralizedTime");
  }
  // The DER reader checks the calendar and UTC suffix. X.509 additionally
  // disallows fractional seconds in GeneralizedTime.
  auto text = time.value().text();
  if (!text || (time.value().tag == 0x18 && text.value().size() != 15)) {
    return invalid("Expected X.509 time with seconds in UTC");
  }
  return text;
}

// RFC 5280 section 4.2.1.6. Retain complete, tagged encodings to compare a
// timestamp's GeneralName to a SAN of the same type without a lossy conversion.
Result<void> read_subject_alt_names(DerReader& payload, X509Certificate& cert,
                                    SecurityLimits limits) {
  auto sequence = payload.read(0x30);
  if (!sequence || sequence.value().value.empty())
    return invalid("Empty SubjectAltName");
  auto names = sequence.value().reader();
  while (!names.empty()) {
    auto field = names.read();
    if (!field || field.value().value.empty())
      return invalid("Invalid GeneralName");
    const auto& name = field.value();
    switch (name.tag) {
      case 0x81:  // rfc822Name
      case 0x82:  // dNSName
      case 0x86:  // uniformResourceIdentifier
        if (std::ranges::any_of(
                name.value, [](std::byte c) { return c == std::byte{} || c >= std::byte{128}; }))
          return invalid("Invalid IA5 GeneralName");
        break;
      case 0xa4: {  // directoryName
        auto directory = name.reader();
        auto dn = directory.read(0x30);
        if (!dn || !directory.empty() || !common_name(dn.value()))
          return invalid("Invalid directoryName");
        break;
      }
      case 0x87:  // iPAddress
        if (name.value.size() != 4 && name.value.size() != 16)
          return invalid("Invalid iPAddress");
        break;
      case 0x88:  // registeredID
        if (!decode_oid(name.value, limits))
          return invalid("Invalid registeredID");
        break;
      case 0xa0:  // otherName
      case 0xa3:  // x400Address
      case 0xa5:  // ediPartyName
        break;    // Constructed DER already validated by DerReader.
      default:
        return invalid("Unsupported GeneralName choice");
    }
    cert.subject_alt_names.emplace_back(name.encoded.begin(), name.encoded.end());
  }
  return {};
}

Result<void> parse_extensions(const DerValue& extensions, SecurityLimits limits,
                              X509Certificate& cert) {
  auto seq = sequence_of(extensions.value, limits);
  if (!seq || seq.value().value.empty()) {
    return invalid("Invalid X.509 extensions");
  }
  std::set<std::string> seen;
  auto list = seq.value().reader();
  while (!list.empty()) {
    const auto item = list.read(0x30);
    if (!item) {
      return item.error();
    }
    auto fields = item.value().reader();
    const auto oid = fields.read(0x06);
    bool critical = false;
    if (fields.peek_tag() == 0x01) {
      const auto flag = fields.read(0x01);
      if (!flag || flag.value().value[0] != std::byte{0xff})
        return invalid("Invalid X.509 extension critical flag");
      critical = true;
    }
    const auto value = fields.read(0x04);
    if (!oid || !value || !fields.empty())
      return invalid("Invalid X.509 extension");
    auto name = oid.value().oid();
    if (!name || !seen.emplace(name.value()).second)
      return invalid("Duplicate X.509 extension");
    const auto& type = name.value();
    DerReader payload(value.value().value, limits);
    if (type == kSubjectKeyId) {
      auto id = payload.read(0x04);
      if (!id || id.value().value.empty())
        return invalid("Invalid subjectKeyIdentifier");
      cert.subject_key_identifier.assign(id.value().value.begin(), id.value().value.end());
    } else if (type == "2.5.29.15") {
      auto usage = payload.read(0x03);
      if (!usage || usage.value().value.size() < 2 || usage.value().value.size() > 3)
        return invalid("Invalid KeyUsage");
      const auto bits = std::to_integer<unsigned>(usage.value().value[1]);
      const auto bitmap = usage.value().value.subspan(1);
      // RFC 5280 section 4.2.1.3 defines bits 0..8, and requires at least one.
      if ((bitmap.size() == 1 && bits == 0) || (bitmap.size() == 2 && bitmap[1] != std::byte{0x80}))
        return invalid("Invalid X.509 KeyUsage bits");
      cert.can_sign = (bits & 0xc0U) != 0;
      cert.can_issue = (bits & 0x04U) != 0;
    } else if (type == "2.5.29.17") {
      if (auto status = read_subject_alt_names(payload, cert, limits); !status)
        return status.error();
    } else if (type == "2.5.29.19") {
      auto constraints = payload.read(0x30);
      if (!constraints)
        return constraints.error();
      auto items = constraints.value().reader();
      if (items.peek_tag() == 0x01) {
        auto ca = items.read(0x01);
        if (!ca)
          return ca.error();
        cert.ca = ca.value().value.front() == std::byte{0xff};
      }
      if (!items.empty()) {
        auto length = items.read(0x02);
        if (!cert.ca || !length || !items.empty() ||
            length.value().value.front() >= std::byte{128} || length.value().value.size() > 4)
          return invalid("Invalid BasicConstraints path length");
        unsigned n = 0;
        for (auto octet : length.value().value) n = (n << 8U) | std::to_integer<unsigned>(octet);
        cert.path_length = n;
      }
    } else if (type == "2.5.29.35") {
      auto aki = payload.read(0x30);
      if (!aki)
        return aki.error();
      auto items = aki.value().reader();
      if (items.peek_tag() == 0x80) {
        auto id = items.read(0x80);
        if (!id || id.value().value.empty())
          return invalid("Invalid authorityKeyIdentifier");
        cert.authority_key_identifier.assign(id.value().value.begin(), id.value().value.end());
      }
      if (!items.empty() && (!items.read(0xa1) || !items.read(0x82) || !items.empty()))
        return invalid("Invalid authorityKeyIdentifier issuer");
    } else if (type == "2.5.29.37") {
      auto eku = payload.read(0x30);
      if (!eku || eku.value().value.empty())
        return invalid("Invalid ExtendedKeyUsage");
      auto items = eku.value().reader();
      bool document = false, tsa = false;
      while (!items.empty()) {
        auto purpose = items.read(0x06);
        if (!purpose)
          return purpose.error();
        const auto id = purpose.value().oid().value_or({});
        if (id == "2.5.29.37.0")
          tsa = true;
        if (id == "1.3.6.1.5.5.7.3.8") {
          tsa = true;
          cert.timestamp_only = critical && items.empty() &&
                                purpose.value().encoded.size() == eku.value().value.size();
        }
        document |= id == "2.5.29.37.0" || id == "1.3.6.1.5.5.7.3.36" ||
                    id == "1.3.6.1.4.1.311.10.3.12" || id == "1.2.840.113583.1.1.5";
      }
      cert.document_usage = document;
      cert.timestamp_usage = tsa;
    } else {
      cert.unsupported_critical |= critical;
      continue;
    }
    if (!payload.empty())
      return invalid("Trailing X.509 extension data");
  }
  return {};
}

}  // namespace

Result<RsaPrivateKey> parse_rsa_private_key(View der, SecurityLimits limits) {
  return parse_private_key(der, limits, {});
}

Result<RsaPrivateKey> parse_rsa_private_key(std::string_view data, SecurityLimits limits) {
  if (data.starts_with('\x30')) {
    return parse_rsa_private_key(bytes(data), limits);
  }
  const auto label = data.find("-----BEGIN RSA PRIVATE KEY-----") == std::string_view::npos
                         ? "PRIVATE KEY"
                         : "RSA PRIVATE KEY";
  auto der = decode_pem_block(data, label, limits);
  if (!der) {
    return der.error();
  }
  auto key = parse_private_key(der.value(), limits, label);
  secure_zero(der.value());
  return key;
}

Result<X509Certificate> parse_x509_certificate(std::string_view data, SecurityLimits limits) {
  if (data.starts_with('\x30')) {
    return parse_x509_certificate(bytes(data), limits);
  }
  const auto der = decode_pem_block(data, "CERTIFICATE", limits);
  if (!der) {
    return der.error();
  }
  return parse_x509_certificate(der.value(), limits);
}

Result<X509Certificate> parse_x509_certificate(View der, SecurityLimits limits) {
  auto seq = sequence_of(der, limits);
  if (!seq) {
    return seq.error();
  }
  auto outer = seq.value().reader();
  const auto tbs = outer.read(0x30);
  const auto algorithm = outer.read(0x30);
  const auto signature = outer.read(0x03);
  if (!tbs || !algorithm || !signature || signature.value().value.size() < 2 ||
      signature.value().value.front() != std::byte{} || !outer.empty() ||
      !is_algorithm_identifier(algorithm.value())) {
    return invalid("Malformed X.509 certificate");
  }

  auto fields = tbs.value().reader();
  unsigned version = 0;
  if (fields.peek_tag() == 0xa0) {
    auto wrapped = fields.read(0xa0);
    if (!wrapped) {
      return wrapped.error();
    }
    auto explicit_version = wrapped.value().reader();
    auto integer = explicit_version.read(0x02);
    if (!integer || !explicit_version.empty() || integer.value().value.size() != 1 ||
        integer.value().value[0] > std::byte{2}) {
      return invalid("Invalid X.509 version");
    }
    version = std::to_integer<unsigned>(integer.value().value[0]);
  }
  const auto serial = fields.read(0x02);
  const auto alg = fields.read(0x30);
  const auto issuer = fields.read(0x30);
  const auto validity = fields.read(0x30);
  const auto subject = fields.read(0x30);
  const auto spki = fields.read(0x30);
  if (!serial || serial.value().value.empty() || serial.value().value.size() > 21 ||
      (serial.value().value.size() == 21 && serial.value().value.front() != std::byte{}) ||
      serial.value().value.front() >= std::byte{0x80} || !alg ||
      !std::ranges::equal(alg.value().encoded, algorithm.value().encoded) || !issuer || !validity ||
      !subject || !spki) {
    return invalid("Malformed X.509 TBSCertificate");
  }

  auto subject_cn = common_name(subject.value());
  auto issuer_cn = common_name(issuer.value());
  auto times = validity.value().reader();
  auto start = read_time(times);
  auto end = read_time(times);
  if (!subject_cn || !issuer_cn || !start || !end || !times.empty()) {
    return invalid("Invalid X.509 name or validity");
  }

  X509Certificate cert;
  auto key = parse_public_key(spki.value(), limits, cert);
  if (key) {
    cert.public_key = std::move(key).value();
  } else {
    auto ec = parse_ec_public_key(spki.value().encoded, limits);
    if (!ec)
      return ec.error();
    cert.ec_public_key = std::make_shared<EcPublicKey>(std::move(ec).value());
  }
  if (version >= 1) {
    for (const auto tag : {0x81, 0x82}) {
      if (fields.peek_tag() == tag && !fields.read()) {
        return invalid("Invalid X.509 unique identifier");
      }
    }
  }
  if (version == 2 && fields.peek_tag() == 0xa3) {
    const auto extensions = fields.read(0xa3);
    if (!extensions) {
      return extensions.error();
    }
    auto id = parse_extensions(extensions.value(), limits, cert);
    if (!id) {
      return id.error();
    }
  }
  if (!fields.empty()) {
    return invalid("Unexpected X.509 TBSCertificate fields");
  }

  cert.subject_der.assign(subject.value().encoded.begin(), subject.value().encoded.end());
  cert.signature_algorithm_der.assign(algorithm.value().encoded.begin(),
                                      algorithm.value().encoded.end());
  cert.signature.assign(signature.value().value.begin() + 1, signature.value().value.end());
  cert.subject_cn = std::move(subject_cn).value();
  cert.issuer_cn = std::move(issuer_cn).value();
  cert.not_before = std::move(start).value();
  cert.not_after = std::move(end).value();
  cert.raw_der.assign(der.begin(), der.end());
  cert.tbs_der.assign(tbs.value().encoded.begin(), tbs.value().encoded.end());
  cert.issuer_der.assign(issuer.value().encoded.begin(), issuer.value().encoded.end());
  cert.serial_der.assign(serial.value().encoded.begin(), serial.value().encoded.end());
  constexpr std::string_view hex = "0123456789ABCDEF";
  auto magnitude = serial.value().value;
  if (magnitude.size() > 1 && magnitude.front() == std::byte{}) {
    magnitude = magnitude.subspan(1);
  }
  for (auto b : magnitude) {
    const unsigned v = std::to_integer<unsigned>(b);
    cert.serial_hex += hex[v >> 4];
    cert.serial_hex += hex[v & 15U];
  }
  return cert;
}

namespace {

// Reconstruct the entire EMSA block (RFC 8017 section 9.2) on verification.
// This enforces the exact padding, DigestInfo lengths, OID and NULL parameter.
Result<Bytes> emsa_encode(DigestAlgorithm algorithm, View digest, std::size_t width) {
  std::string_view oid;
  std::size_t expected_size = 0;
  switch (algorithm) {
    case DigestAlgorithm::Sha1:
      oid = "1.3.14.3.2.26";
      expected_size = 20;
      break;
    case DigestAlgorithm::Sha256:
      oid = "2.16.840.1.101.3.4.2.1";
      expected_size = 32;
      break;
    case DigestAlgorithm::Sha384:
      oid = "2.16.840.1.101.3.4.2.2";
      expected_size = 48;
      break;
    case DigestAlgorithm::Sha512:
      oid = "2.16.840.1.101.3.4.2.3";
      expected_size = 64;
      break;
  }
  if (oid.empty() || digest.size() != expected_size) {
    return invalid("Invalid RSA digest size or algorithm");
  }
  const auto info =
      der_sequence({der_sequence({der_oid(oid), der_null()}), der_octet_string(digest)});
  if (width < info.size() + 11) {
    return invalid("RSA modulus too short for DigestInfo");
  }
  Bytes encoded(width, std::byte{0xff});
  encoded[0] = std::byte{};
  encoded[1] = std::byte{1};
  encoded[width - info.size() - 1] = std::byte{};
  std::copy_backward(info.begin(), info.end(), encoded.end());
  return encoded;
}

}  // namespace

Result<Bytes> rsa_sign_pkcs1_v15(const RsaPrivateKey& key, DigestAlgorithm algorithm, View digest) {
  if (key.pss_only || key.pss_constraints || !valid_public_key(key.n, key.e) ||
      key.d <= BigInt(1) || key.d >= key.n) {
    return invalid("Invalid RSA private key");
  }
  const auto width = (key.n.bit_length() + 7) / 8;
  auto encoded = emsa_encode(algorithm, digest, width);
  if (!encoded) {
    return encoded.error();
  }
  auto signed_value = BigInt::from_bytes(encoded.value()).mod_pow(key.d, key.n);
  if (!signed_value) {
    return signed_value.error();
  }
  auto signature = signed_value.value().to_bytes(width);
  // Check the result with the public exponent before releasing any signature.
  if (!rsa_verify_pkcs1_v15({key.n, key.e}, algorithm, digest, signature)) {
    secure_zero(signature);
    return invalid("RSA signature self-check failed");
  }
  return signature;
}

bool rsa_verify_pkcs1_v15(const RsaPublicKey& key, DigestAlgorithm algorithm, View digest,
                          View signature) {
  const auto width = (key.n.bit_length() + 7) / 8;
  if (!valid_public_key(key.n, key.e) || signature.size() != width) {
    return false;
  }
  const auto expected = emsa_encode(algorithm, digest, width);
  const auto s = BigInt::from_bytes(signature);
  if (!expected || s >= key.n) {
    return false;
  }
  const auto recovered = s.mod_pow(key.e, key.n);
  return recovered && constant_time_equal(expected.value(), recovered.value().to_bytes(width));
}

namespace {

Bytes pss_hash(DigestAlgorithm algorithm, View input, View suffix = {}) {
  auto copy = [](const auto& output) { return Bytes(output.begin(), output.end()); };
  switch (algorithm) {
    case DigestAlgorithm::Sha256:
      return copy(sha256(input, suffix));
    case DigestAlgorithm::Sha384:
      return copy(sha384(input, suffix));
    case DigestAlgorithm::Sha512:
      return copy(sha512(input, suffix));
    case DigestAlgorithm::Sha1:
      return {};
  }
  return {};
}

// RFC 8017 B.2.1. The public modulus bound limits the counter to 16 blocks.
void xor_mgf1(std::span<std::byte> data, View seed, DigestAlgorithm algorithm) {
  unsigned counter = 0;
  while (!data.empty()) {
    std::array<std::byte, 4> suffix{};
    suffix[3] = static_cast<std::byte>(counter++);
    const auto block = pss_hash(algorithm, seed, suffix);
    const auto count = std::min(block.size(), data.size());
    for (std::size_t i = 0; i < count; ++i) data[i] ^= block[i];
    data = data.subspan(count);
  }
}

Bytes salt_hash(DigestAlgorithm algorithm, View digest, View salt) {
  Bytes prefix(8 + digest.size());
  std::ranges::copy(digest, prefix.begin() + 8);
  return pss_hash(algorithm, prefix, salt);
}

}  // namespace

Result<Bytes> rsa_sign_pss(const RsaPrivateKey& key, DigestAlgorithm algorithm, View digest,
                           std::optional<std::size_t> salt_length,
                           std::optional<DigestAlgorithm> mgf_hash) {
  const auto hlen = pss_hash(algorithm, {}).size();
  const auto& restriction = key.pss_constraints;
  const auto mgf = mgf_hash.value_or(restriction ? restriction->mgf : algorithm);
  if (!valid_public_key(key.n, key.e) || key.d <= BigInt(1) || key.d >= key.n || hlen == 0 ||
      digest.size() != hlen || pss_hash(mgf, {}).empty())
    return invalid("Invalid RSA-PSS key or digest");
  const auto bits = key.n.bit_length() - 1;
  const auto size = (bits + 7) / 8;
  const auto slen = salt_length.value_or(restriction ? std::max(hlen, restriction->salt) : hlen);
  if (restriction && !restriction->permits(algorithm, mgf, slen))
    return invalid("RSA-PSS parameters conflict with private key restrictions");
  if (size < hlen + 2 || slen > size - hlen - 2)
    return invalid("RSA modulus too short for PSS salt");
  Bytes encoded(size);
  auto db = std::span(encoded).first(size - hlen - 1);
  db[db.size() - slen - 1] = std::byte{1};
  auto salt = db.last(slen);
  auto random = random_bytes(salt);
  if (!random) {
    secure_zero(encoded);
    return random.error();
  }
  const auto h = salt_hash(algorithm, digest, salt);
  xor_mgf1(db, h, mgf);
  db.front() &= static_cast<std::byte>(255U >> (size * 8 - bits));
  std::ranges::copy(h, std::span(encoded).subspan(db.size()).begin());
  encoded.back() = std::byte{0xbc};
  auto value = BigInt::from_bytes(encoded).mod_pow(key.d, key.n);
  secure_zero(encoded);
  if (!value)
    return value.error();
  auto signature = value.value().to_bytes((bits + 8) / 8);
  if (!rsa_verify_pss({key.n, key.e}, algorithm, digest, signature, slen, mgf)) {
    secure_zero(signature);
    return invalid("RSA-PSS signature self-check failed");
  }
  return signature;
}

bool rsa_verify_pss(const RsaPublicKey& key, DigestAlgorithm algorithm, View digest, View signature,
                    std::optional<std::size_t> salt_length,
                    std::optional<DigestAlgorithm> mgf_hash) {
  const auto mgf = mgf_hash.value_or(algorithm);
  const auto hlen = pss_hash(algorithm, {}).size();
  if (!valid_public_key(key.n, key.e) || signature.size() != (key.n.bit_length() + 7) / 8 ||
      hlen == 0 || digest.size() != hlen || pss_hash(mgf, {}).empty())
    return false;
  const auto bits = key.n.bit_length() - 1;
  const auto size = (bits + 7) / 8;
  const auto slen = salt_length.value_or(hlen);
  const auto s = BigInt::from_bytes(signature);
  if (size < hlen + 2 || slen > size - hlen - 2 || s >= key.n)
    return false;
  auto recovered = s.mod_pow(key.e, key.n);
  if (!recovered || recovered.value().bit_length() > bits)
    return false;
  auto encoded = recovered.value().to_bytes(size);
  if (encoded.back() != std::byte{0xbc})
    return false;
  auto db = std::span(encoded).first(size - hlen - 1);
  const auto h = View(encoded).subspan(db.size(), hlen);
  xor_mgf1(db, h, mgf);
  db.front() &= static_cast<std::byte>(255U >> (size * 8 - bits));
  Bytes prefix(db.size() - slen);
  prefix.back() = std::byte{1};
  const bool padding = constant_time_equal(prefix, db.first(prefix.size()));
  const bool matches = constant_time_equal(h, salt_hash(algorithm, digest, db.last(slen)));
  secure_zero(encoded);
  return padding && matches;
}

Result<Bytes> create_self_signed_x509_der(const RsaPrivateKey& key, std::string_view cn) {
  // A common name can contain up to 64 characters, each with 1-4 UTF-8 bytes.
  if (cn.empty() || cn.size() > 4 * 64 || !valid_public_key(key.n, key.e)) {
    return invalid("Invalid certificate common name or RSA key");
  }
  const auto name_text = der_tlv(0x0c, bytes(cn));
  const auto characters = std::ranges::count_if(
      bytes(cn), [](std::byte octet) { return (octet & std::byte{0xc0}) != std::byte{0x80}; });
  if (!DerReader(name_text).read(0x0c) || characters > 64) {
    return invalid("Expected UTF-8 certificate common name");
  }
  const auto name = der_sequence({der_set({der_sequence({der_oid(kCommonName), name_text})})});
  const auto algorithm = der_sequence({der_oid(kSha256WithRsa), der_null()});
  const auto validity =
      der_sequence({der_tlv(0x17, bytes("200101000000Z")), der_tlv(0x17, bytes("491231235959Z"))});
  const auto rsa = der_sequence({der_integer(key.n.to_bytes()), der_integer(key.e.to_bytes())});
  const auto spki = der_sequence({der_sequence({der_oid(kRsa), der_null()}), der_bit_string(rsa)});
  auto serial = sha256(name, spki);
  serial[0] |= std::byte{1};
  const auto key_id =
      der_sequence({der_oid(kSubjectKeyId), der_octet_string(der_octet_string(sha1(rsa)))});
  const auto critical = der_tlv(0x01, Bytes{std::byte{0xff}});
  const auto constraints =
      der_sequence({der_oid("2.5.29.19"), critical, der_octet_string(der_sequence({}))});
  const auto digital_signature = der_tlv(0x03, Bytes{std::byte{7}, std::byte{0x80}});
  const auto usage =
      der_sequence({der_oid("2.5.29.15"), critical, der_octet_string(digital_signature)});
  const auto tbs =
      der_sequence({der_context_explicit(0, der_integer(2)), der_integer(View(serial).first(16)),
                    algorithm, name, validity, name, spki,
                    der_context_explicit(3, der_sequence({key_id, constraints, usage}))});
  auto signature = rsa_sign_pkcs1_v15(key, DigestAlgorithm::Sha256, sha256(tbs));
  if (!signature) {
    return signature.error();
  }
  return der_sequence({tbs, algorithm, der_bit_string(signature.value())});
}

}  // namespace vellum::crypto
