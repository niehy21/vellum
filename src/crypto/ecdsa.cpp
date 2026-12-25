#include "vellum/crypto/ecdsa.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <utility>

#include "montgomery.hpp"
#include "vellum/crypto/asn1.hpp"
#include "vellum/crypto/primitives.hpp"

namespace vellum::crypto {
namespace {

using detail::Wide;
using detail::Word;
using Byte = std::byte;

constexpr std::string_view kEcPublicKey = "1.2.840.10045.2.1";
constexpr std::string_view kP256 = "1.2.840.10045.3.1.7";
constexpr std::string_view kP384 = "1.3.132.0.34";

Error invalid(std::string message) {
  return {ErrorCode::SyntaxError, 0, std::move(message)};
}

std::size_t digest_size(DigestAlgorithm algorithm) {
  switch (algorithm) {
    case DigestAlgorithm::Sha1:
      return 20;
    case DigestAlgorithm::Sha256:
      return 32;
    case DigestAlgorithm::Sha384:
      return 48;
    case DigestAlgorithm::Sha512:
      return 64;
  }
  return 0;
}

// Fixed-size storage throughout, including intermediates. Limb count and
// loop bounds depend only on the curve. Never normalize away leading zeros.
struct Number {
  Word limb[12]{};

  ~Number() { secure_zero(std::as_writable_bytes(std::span(limb))); }

  static Number read(DerView bytes) {
    Number result;
    for (std::size_t i = 0; i < bytes.size(); ++i) {
      result.limb[i / 4] |= std::to_integer<Word>(bytes[bytes.size() - i - 1]) << ((i % 4) * 8);
    }
    return result;
  }

  void write(std::span<Byte> bytes) const {
    for (std::size_t i = 0; i < bytes.size(); ++i) {
      bytes[bytes.size() - i - 1] = static_cast<Byte>((limb[i / 4] >> ((i % 4) * 8)) & 255U);
    }
  }

  Word bit(std::size_t i) const { return (limb[i / 32] >> (i % 32)) & 1U; }

  Word nonzero() const {
    Word aggregate = 0;
    for (Word w : limb) {
      aggregate |= w;
    }
    return (aggregate | (0U - aggregate)) >> 31;
  }

  bool operator==(const Number& other) const {
    return constant_time_equal(std::as_bytes(std::span(limb)),
                               std::as_bytes(std::span(other.limb)));
  }
};

// Only used for public domain parameters in RFC 5903 section 3.
Number parameter(std::string_view hex) {
  Number result;
  for (std::size_t i = 0; i < hex.size(); ++i) {
    const char ch = hex[hex.size() - 1 - i];
    const auto nibble = static_cast<Word>(ch <= '9' ? ch - '0' : ch - 'A' + 10);
    result.limb[i / 8] |= nibble << ((i % 8) * 4);
  }
  return result;
}

// F_p for coordinates and F_n for scalars. Both moduli occupy exactly
// 8 or 12 words, so a full-width input needs at most one subtraction.
class Field {
public:
  explicit Field(std::string_view hex) : count_(hex.size() / 8), modulus_(parameter(hex)) {
    Word inverse = 1;
    for (int i = 0; i < 5; ++i) {
      inverse *= 2U - modulus_.limb[0] * inverse;
    }
    negative_inverse_ = 0U - inverse;
    one_ = Number{{1}};
    for (std::size_t i = 0; i < count_ * 32; ++i) {
      one_ = add(one_, one_);
    }
    squared_radix_ = one_;
    for (std::size_t i = 0; i < count_ * 32; ++i) {
      squared_radix_ = add(squared_radix_, squared_radix_);
    }
  }

  std::size_t width() const { return count_ * 4; }
  const Number& one() const { return one_; }

  Word in_range(const Number& a) const {
    Number scratch;
    return detail::subtract(scratch.limb, a.limb, modulus_.limb, count_);
  }

  bool is_scalar(const Number& a) const { return (a.nonzero() & in_range(a)) != 0; }

  Number reduced(const Number& a, Word carry = 0) const {
    Number result;
    const Word borrow = detail::subtract(result.limb, a.limb, modulus_.limb, count_);
    detail::select_words(result.limb, a.limb, result.limb, borrow & (carry ^ 1U), count_);
    return result;
  }

  Number add(const Number& a, const Number& b) const {
    Number result;
    Wide carry = 0;
    for (std::size_t i = 0; i < count_; ++i) {
      const Wide value = static_cast<Wide>(a.limb[i]) + b.limb[i] + carry;
      result.limb[i] = static_cast<Word>(value);
      carry = value >> 32;
    }
    return reduced(result, static_cast<Word>(carry));
  }

  Number sub(const Number& a, const Number& b) const {
    Number result, restored;
    const Word borrow = detail::subtract(result.limb, a.limb, b.limb, count_);
    Wide carry = 0;
    for (std::size_t i = 0; i < count_; ++i) {
      const Wide value = static_cast<Wide>(result.limb[i]) + modulus_.limb[i] + carry;
      restored.limb[i] = static_cast<Word>(value);
      carry = value >> 32;
    }
    detail::select_words(result.limb, restored.limb, result.limb, borrow, count_);
    return result;
  }

  Number triple(const Number& x) const { return add(add(x, x), x); }

  Number mul(const Number& a, const Number& b) const {
    Number product;
    Word scratch[13];
    detail::montgomery(product.limb, a.limb, b.limb, modulus_.limb, negative_inverse_, count_,
                       scratch);
    secure_zero(std::as_writable_bytes(std::span(scratch)));
    return product;
  }

  Number encode(const Number& a) const { return mul(a, squared_radix_); }
  Number decode(const Number& a) const { return mul(a, Number{{1}}); }

  Number inverse(const Number& a) const {
    Number exponent = modulus_;
    exponent.limb[0] -= 2;  // All four moduli have low word >= 3.
    return power(a, exponent);
  }

  // Both coordinate field primes are 3 modulo 4. Check the result by
  // squaring when decoding a compressed point.
  Number square_root(const Number& a) const {
    Number exponent;
    for (std::size_t i = 0; i < count_; ++i) {
      exponent.limb[i] = modulus_.limb[i] >> 2;
      if (i + 1 < count_) {
        exponent.limb[i] |= modulus_.limb[i + 1] << 30;
      }
    }
    return power(a, add(exponent, Number{{1}}));  // (p + 1) / 4
  }

private:
  Number power(const Number& a, const Number& public_exponent) const {
    Number result = one_;
    for (auto i = count_ * 32; i-- > 0;) {
      result = mul(result, result);
      if (public_exponent.bit(i) != 0) {
        result = mul(result, a);
      }
    }
    return result;
  }

  std::size_t count_;
  Number modulus_, one_, squared_radix_;
  Word negative_inverse_;
};

// Homogeneous coordinates (X:Y:Z), represented in Montgomery form.
// The neutral element is (0:1:0).
struct Point {
  Number x, y, z;
};

struct Curve {
  Field p, n;
  Number b;
  Point generator;

  Curve(std::string_view prime, std::string_view order, std::string_view coefficient,
        std::string_view gx, std::string_view gy)
      : p(prime),
        n(order),
        b(p.encode(parameter(coefficient))),
        generator{p.encode(parameter(gx)), p.encode(parameter(gy)), p.one()} {}

  // Complete addition for prime-order short Weierstrass curves with a = -3
  // (Renes, Costello and Batina, Algorithm 4, ePrint 2015/1060).
  // The same formula handles doubling, inverse points and infinity.
  Point add(const Point& a, const Point& c) const {
    const auto xx = p.mul(a.x, c.x);
    const auto yy = p.mul(a.y, c.y);
    const auto zz = p.mul(a.z, c.z);
    const auto xy = p.sub(p.mul(p.add(a.x, a.y), p.add(c.x, c.y)), p.add(xx, yy));
    const auto xz = p.sub(p.mul(p.add(a.x, a.z), p.add(c.x, c.z)), p.add(xx, zz));
    const auto yz = p.sub(p.mul(p.add(a.y, a.z), p.add(c.y, c.z)), p.add(yy, zz));
    const auto delta = p.triple(p.sub(xz, p.mul(b, zz)));
    const auto plus = p.add(yy, delta);
    const auto minus = p.sub(yy, delta);
    const auto u = p.triple(p.sub(p.mul(b, xz), p.add(xx, p.triple(zz))));
    const auto v = p.triple(p.sub(xx, zz));
    return {p.sub(p.mul(xy, plus), p.mul(yz, u)), p.add(p.mul(plus, minus), p.mul(v, u)),
            p.add(p.mul(yz, minus), p.mul(xy, v))};
  }

  Point multiply_generator(const Number& scalar) const {
    Point out{{}, p.one(), {}};
    for (auto i = n.width() * 8; i-- > 0;) {
      const auto doubled = add(out, out);
      const auto increased = add(doubled, generator);
      const auto bit = scalar.bit(i);
      for (auto coordinate : {&Point::x, &Point::y, &Point::z}) {
        detail::select_words((out.*coordinate).limb, (increased.*coordinate).limb,
                             (doubled.*coordinate).limb, bit, n.width() / 4);
      }
    }
    return out;
  }

  // Simultaneous double-and-add. All table indices here are public values
  // derived from the hash and signature, exclusively during verification.
  Point verify_sum(const Number& u, const Number& v, const Point& q) const {
    const Point table[] = {{{}, p.one(), {}}, generator, q, add(generator, q)};
    Point out = table[0];
    for (auto i = n.width() * 8; i-- > 0;) {
      out = add(add(out, out), table[u.bit(i) + 2 * v.bit(i)]);
    }
    return out;
  }

  Number x_mod_n(const Point& a) const { return n.reduced(p.decode(p.mul(a.x, p.inverse(a.z)))); }

  DerBytes serialize(const Point& a) const {
    const auto inv = p.inverse(a.z);
    DerBytes result(1 + 2 * p.width());
    result.front() = Byte{4};
    p.decode(p.mul(a.x, inv)).write(std::span(result).subspan(1, p.width()));
    p.decode(p.mul(a.y, inv)).write(std::span(result).last(p.width()));
    return result;
  }

  std::optional<Point> deserialize(DerView point) const {
    const auto width = p.width();
    const bool compressed =
        point.size() == 1 + width && (point[0] == Byte{2} || point[0] == Byte{3});
    if (!compressed && (point.size() != 1 + 2 * width || point[0] != Byte{4})) {
      return {};
    }
    const Number x = Number::read(point.subspan(1, width));
    if (!p.in_range(x)) {
      return {};
    }
    Point result{p.encode(x), {}, p.one()};
    const auto rhs =
        p.add(p.sub(p.mul(p.mul(result.x, result.x), result.x), p.triple(result.x)), b);
    if (compressed) {
      result.y = p.square_root(rhs);
      if (p.decode(result.y).bit(0) != (std::to_integer<Word>(point[0]) & 1U)) {
        result.y = p.sub({}, result.y);
      }
    } else {
      const Number y = Number::read(point.last(width));
      if (!p.in_range(y)) {
        return {};
      }
      result.y = p.encode(y);
    }
    // Both curves have cofactor one. A finite point satisfying the curve
    // equation is already in the required prime-order subgroup.
    if (p.mul(result.y, result.y) != rhs) {
      return {};
    }
    return result;
  }

  Number bits_to_octets(DerView hash) const {
    return n.reduced(Number::read(hash.first(std::min(n.width(), hash.size()))));
  }
};

const Curve* domain(EcCurve curve) {
  switch (curve) {
    case EcCurve::P256: {
      static const Curve p256("FFFFFFFF00000001000000000000000000000000FFFFFFFFFFFFFFFFFFFFFFFF",
                              "FFFFFFFF00000000FFFFFFFFFFFFFFFFBCE6FAADA7179E84F3B9CAC2FC632551",
                              "5AC635D8AA3A93E7B3EBBD55769886BC651D06B0CC53B0F63BCE3C3E27D2604B",
                              "6B17D1F2E12C4247F8BCE6E563A440F277037D812DEB33A0F4A13945D898C296",
                              "4FE342E2FE1A7F9B8EE7EB4A7C0F9E162BCE33576B315ECECBB6406837BF51F5");
      return &p256;
    }
    case EcCurve::P384: {
      static const Curve p384(
          "FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFE"
          "FFFFFFFF0000000000000000FFFFFFFF",
          "FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFC7634D81F4372DDF"
          "581A0DB248B0A77AECEC196ACCC52973",
          "B3312FA7E23EE7E4988E056BE3F82D19181D9C6EFE8141120314088F5013875A"
          "C656398D8A2ED19D2A85C8EDD3EC2AEF",
          "AA87CA22BE8B05378EB1C71EF320AD746E1D3B628BA79B9859F741E082542A38"
          "5502F25DBF55296C3A545E3872760AB7",
          "3617DE4A96262C6F5D9E98BF9292DC29F8F41DBD289A147CE9DA3113B5F0B8C0"
          "0A60B1CE1D7E819D7A431D7C90EA0E5F");
      return &p384;
    }
  }
  return nullptr;
}

// Ownership never leaves a wiped scope, including on parse or signing errors.
struct SecretBytes {
  DerBytes bytes;
  ~SecretBytes() { secure_zero(bytes); }
  void replace(DerBytes next) {
    secure_zero(bytes);
    bytes.swap(next);
  }
};

// RFC 6979 section 3.2. V can be shorter than qlen, e.g. P-384 with SHA-256.
class NonceGenerator {
public:
  NonceGenerator(DigestAlgorithm algorithm, DerView scalar, const Number& z)
      : algorithm_(algorithm),
        width_(scalar.size()),
        key_{DerBytes(digest_size(algorithm))},
        v_{DerBytes(digest_size(algorithm), Byte{1})} {
    SecretBytes seed{DerBytes(2 * width_)};
    std::ranges::copy(scalar, seed.bytes.begin());
    z.write(std::span(seed.bytes).last(width_));
    update(Byte{}, seed.bytes);
    update(Byte{1}, seed.bytes);
  }

  Number next() {
    SecretBytes candidate{DerBytes(width_)};
    std::span rest(candidate.bytes);
    while (!rest.empty()) {
      v_.replace(hmac(algorithm_, key_.bytes, v_.bytes));
      const auto count = std::min(rest.size(), v_.bytes.size());
      std::ranges::copy(DerView(v_.bytes).first(count), rest.begin());
      rest = rest.subspan(count);
    }
    return Number::read(candidate.bytes);
  }

  void reject() { update(Byte{}, {}); }

private:
  void update(Byte separator, DerView seed) {
    SecretBytes input{DerBytes(v_.bytes.size() + 1 + seed.size())};
    auto next = std::ranges::copy(v_.bytes, input.bytes.begin()).out;
    *next++ = separator;
    std::ranges::copy(seed, next);
    key_.replace(hmac(algorithm_, key_.bytes, input.bytes));
    v_.replace(hmac(algorithm_, key_.bytes, v_.bytes));
  }

  DigestAlgorithm algorithm_;
  std::size_t width_;
  SecretBytes key_, v_;
};

bool read_signature_integer(DerReader& fields, const Field& n, Number& output) {
  auto integer = fields.read(0x02);
  if (!integer || integer.value().value.front() >= Byte{0x80}) {
    return false;
  }
  auto bytes = integer.value().value;
  if (bytes.front() == Byte{}) {
    bytes = bytes.subspan(1);
  }
  if (bytes.size() > n.width()) {
    return false;
  }
  output = Number::read(bytes);
  return n.is_scalar(output);
}

Result<DerReader> sequence(DerView der, SecurityLimits limits) {
  DerReader input(der, limits);
  auto value = input.read(0x30);
  if (!value) {
    return value.error();
  }
  if (!input.empty()) {
    return invalid("Unexpected trailing data after EC sequence");
  }
  return value.value().reader();
}

Result<EcCurve> named_curve(DerReader fields) {
  const auto name = fields.read(0x06);
  if (!name || !fields.empty()) {
    return invalid("Expected a single EC named curve OID");
  }
  const auto oid = name.value().oid().value_or({});
  if (oid == kP256) {
    return EcCurve::P256;
  }
  if (oid == kP384) {
    return EcCurve::P384;
  }
  return Error{ErrorCode::NotImplemented, 0, "Unsupported EC named curve"};
}

Result<EcCurve> read_algorithm(DerReader& fields) {
  const auto sequence_value = fields.read(0x30);
  if (!sequence_value) {
    return sequence_value.error();
  }
  auto algorithm = sequence_value.value().reader();
  const auto oid = algorithm.read(0x06);
  if (!oid || oid.value().oid().value_or({}) != kEcPublicKey) {
    return invalid("Expected id-ecPublicKey");
  }
  return named_curve(algorithm);
}

Result<EcPublicKey> read_point(EcCurve curve, DerView bits) {
  if (bits.empty() || bits.front() != Byte{}) {
    return invalid("EC public key is not an octet-aligned BIT STRING");
  }
  const auto* params = domain(curve);
  const auto encoded = bits.subspan(1);
  auto point = params->deserialize(encoded);
  if (!point) {
    return invalid("Invalid EC public point");
  }
  if (encoded.front() == Byte{4}) {
    return EcPublicKey{curve, DerBytes(encoded.begin(), encoded.end())};
  }
  return EcPublicKey{curve, params->serialize(*point)};
}

Result<EcPrivateKey> parse_private(DerView der, SecurityLimits limits, std::string_view label) {
  auto outer = sequence(der, limits);
  if (!outer) {
    return outer.error();
  }
  auto fields = outer.value();
  auto version = fields.read(0x02);
  std::optional<EcCurve> curve;
  std::optional<DerView> outer_point;
  if (fields.peek_tag() == 0x30) {
    // PrivateKeyInfo (RFC 5208) or OneAsymmetricKey (RFC 5958).
    if (label == "EC PRIVATE KEY" || !version || version.value().value.size() != 1 ||
        version.value().value.front() > Byte{1}) {
      return invalid("Invalid PKCS#8 EC key version or label");
    }
    const auto algorithm = read_algorithm(fields);
    if (!algorithm) {
      return algorithm.error();
    }
    curve = algorithm.value();
    auto wrapped = fields.read(0x04);
    if (!wrapped || (fields.peek_tag() == 0xa0 && !fields.read(0xa0))) {
      return invalid("Malformed PKCS#8 EC key");
    }
    if (version.value().value.front() == Byte{1}) {
      const auto point = fields.read(0x81);
      if (!point) {
        return invalid("Expected public key in version 2 OneAsymmetricKey");
      }
      outer_point = point.value().value;
    }
    if (!fields.empty()) {
      return invalid("Unexpected PKCS#8 EC key fields");
    }
    auto inner = sequence(wrapped.value().value, limits);
    if (!inner) {
      return inner.error();
    }
    fields = inner.value();
    version = fields.read(0x02);
  } else if (label == "PRIVATE KEY") {
    return invalid("Expected PKCS#8 EC key");
  }

  const auto secret = fields.read(0x04);
  if (!version || version.value().value.size() != 1 || version.value().value.front() != Byte{1} ||
      !secret) {
    return invalid("Invalid SEC 1 ECPrivateKey");
  }
  if (fields.peek_tag() == 0xa0) {
    auto parameters = fields.read(0xa0);
    if (!parameters) {
      return parameters.error();
    }
    auto inner_curve = named_curve(parameters.value().reader());
    if (!inner_curve || (curve && *curve != inner_curve.value())) {
      return invalid("Unknown or conflicting EC named curve");
    }
    curve = inner_curve.value();
  }
  if (!curve) {
    return invalid("EC private key has no named curve");
  }
  std::optional<DerView> inner_point;
  if (fields.peek_tag() == 0xa1) {
    auto wrapper = fields.read(0xa1);
    if (!wrapper) {
      return wrapper.error();
    }
    auto payload = wrapper.value().reader();
    auto bits = payload.read(0x03);
    if (!bits || !payload.empty()) {
      return invalid("Malformed SEC 1 public key");
    }
    inner_point = bits.value().value;
  }
  if (!fields.empty()) {
    return invalid("Unexpected SEC 1 private key fields");
  }
  auto key = ec_private_key_from_scalar(*curve, secret.value().value);
  if (!key) {
    return key.error();
  }
  for (const auto& encoded : {inner_point, outer_point}) {
    if (encoded) {
      const auto point = read_point(*curve, *encoded);
      if (!point || point.value() != key.value().public_key) {
        return invalid("EC public key does not match private scalar");
      }
    }
  }
  return key;
}

}  // namespace

bool EcPublicKey::operator==(const EcPublicKey& other) const noexcept {
  return curve == other.curve && constant_time_equal(point, other.point);
}

EcPrivateKey::~EcPrivateKey() {
  secure_zero(secret_);
}

DerView EcPrivateKey::scalar() const noexcept {
  return DerView(secret_).first(public_key.curve == EcCurve::P256 ? 32 : 48);
}

Result<EcPrivateKey> ec_private_key_from_scalar(EcCurve curve, DerView scalar) {
  const auto* params = domain(curve);
  if (!params || scalar.size() != params->n.width()) {
    return invalid("Incorrect EC scalar size or unsupported curve");
  }
  const auto d = Number::read(scalar);
  if (!params->n.is_scalar(d)) {
    return invalid("EC private scalar must be in [1, n-1]");
  }
  EcPrivateKey key;
  key.public_key = {curve, params->serialize(params->multiply_generator(d))};
  std::ranges::copy(scalar, key.secret_.begin());
  return key;
}

Result<EcPrivateKey> parse_ec_private_key(DerView der, SecurityLimits limits) {
  return parse_private(der, limits, {});
}

Result<EcPrivateKey> parse_ec_private_key(std::string_view data, SecurityLimits limits) {
  if (data.starts_with('\x30')) {
    return parse_ec_private_key(std::as_bytes(std::span(data)), limits);
  }
  const auto label = data.find("-----BEGIN EC PRIVATE KEY-----") == std::string_view::npos
                         ? "PRIVATE KEY"
                         : "EC PRIVATE KEY";
  auto decoded = decode_pem_block(data, label, limits);
  if (!decoded) {
    return decoded.error();
  }
  const SecretBytes der{std::move(decoded).value()};
  return parse_private(der.bytes, limits, label);
}

Result<EcPublicKey> parse_ec_public_key(DerView der, SecurityLimits limits) {
  auto fields = sequence(der, limits);
  if (!fields) {
    return fields.error();
  }
  const auto curve = read_algorithm(fields.value());
  if (!curve) {
    return curve.error();
  }
  const auto bits = fields.value().read(0x03);
  if (!bits || !fields.value().empty()) {
    return invalid("Invalid EC SubjectPublicKeyInfo");
  }
  return read_point(curve.value(), bits.value().value);
}

Result<EcPublicKey> parse_ec_public_key(std::string_view data, SecurityLimits limits) {
  if (data.starts_with('\x30')) {
    return parse_ec_public_key(std::as_bytes(std::span(data)), limits);
  }
  const auto decoded = decode_pem_block(data, "PUBLIC KEY", limits);
  if (!decoded) {
    return decoded.error();
  }
  return parse_ec_public_key(decoded.value(), limits);
}

DerBytes ec_subject_public_key_info(const EcPublicKey& key) {
  const auto* params = domain(key.curve);
  if (!params || !params->deserialize(key.point)) {
    return {};
  }
  auto curve = der_oid(key.curve == EcCurve::P256 ? kP256 : kP384);
  return der_sequence({der_sequence({der_oid(kEcPublicKey), curve}), der_bit_string(key.point)});
}

Result<DerBytes> ecdsa_sign(const EcPrivateKey& key, DigestAlgorithm algorithm, DerView digest) {
  const auto* params = domain(key.public_key.curve);
  if (!params || digest.empty() || digest.size() != digest_size(algorithm)) {
    return invalid("Invalid ECDSA curve or digest");
  }
  const Field& n = params->n;
  const auto d = Number::read(key.scalar());
  if (!n.is_scalar(d)) {
    return invalid("Invalid ECDSA private key");
  }
  const auto z = params->bits_to_octets(digest);
  NonceGenerator nonces(algorithm, key.scalar(), z);
  for (;;) {
    const auto k = nonces.next();
    if (n.is_scalar(k)) {
      const auto r = params->x_mod_n(params->multiply_generator(k));
      const auto sum = n.add(n.encode(z), n.mul(n.encode(r), n.encode(d)));
      const auto s = n.decode(n.mul(n.inverse(n.encode(k)), sum));
      if ((r.nonzero() & s.nonzero()) != 0) {
        DerBytes raw_r(n.width()), raw_s(n.width());
        r.write(raw_r);
        s.write(raw_s);
        auto signature = der_sequence({der_integer(raw_r), der_integer(raw_s)});
        secure_zero(raw_r);
        secure_zero(raw_s);
        if (!ecdsa_verify(key.public_key, algorithm, digest, signature)) {
          secure_zero(signature);
          return invalid("ECDSA signature self-check failed");
        }
        return signature;
      }
    }
    // RFC 6979 3.2(h). Rejection must advance the HMAC state, never
    // reduce a candidate modulo n.
    nonces.reject();
  }
}

bool ecdsa_verify(const EcPublicKey& key, DigestAlgorithm algorithm, DerView digest,
                  DerView signature) {
  const auto* params = domain(key.curve);
  if (!params || digest.empty() || digest.size() != digest_size(algorithm) ||
      signature.size() > 2 * params->n.width() + 8) {
    return false;
  }
  const Field& n = params->n;
  auto fields = sequence(signature, {});
  Number r, s;
  if (!fields || !read_signature_integer(fields.value(), n, r) ||
      !read_signature_integer(fields.value(), n, s) || !fields.value().empty()) {
    return false;
  }
  const auto point = params->deserialize(key.point);
  if (!point) {
    return false;
  }
  const auto w = n.inverse(n.encode(s));
  const auto u = n.decode(n.mul(n.encode(params->bits_to_octets(digest)), w));
  const auto v = n.decode(n.mul(n.encode(r), w));
  const auto sum = params->verify_sum(u, v, *point);
  return sum.z.nonzero() && params->x_mod_n(sum) == r;
}

}  // namespace vellum::crypto
