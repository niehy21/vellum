#include "vellum/crypto/pkcs12.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <utility>

#include "../doc/utf8.hpp"
#include "legacy_pbe.hpp"

namespace vellum::crypto {
namespace {

using Byte = std::byte;
using Hash = DigestAlgorithm;
constexpr std::string_view kData = "1.2.840.113549.1.7.1";
constexpr std::string_view kEncrypted = "1.2.840.113549.1.7.6";
constexpr std::string_view kKeyBag = "1.2.840.113549.1.12.10.1.1";
constexpr std::string_view kShroudedKey = "1.2.840.113549.1.12.10.1.2";
constexpr std::string_view kCertBag = "1.2.840.113549.1.12.10.1.3";
constexpr std::string_view kSafeBag = "1.2.840.113549.1.12.10.1.6";

struct Secret {
  DerBytes bytes;
  explicit Secret(DerBytes value = {}) : bytes(std::move(value)) {}
  Secret(const Secret&) = delete;
  Secret& operator=(const Secret&) = delete;
  ~Secret() { secure_zero(bytes); }

  void replace(DerBytes value) {
    secure_zero(bytes);
    bytes = std::move(value);
  }
};

Error malformed(std::string_view item) {
  return {ErrorCode::SyntaxError, 0, "Malformed PKCS#12 " + std::string(item)};
}

Error unsupported(std::string_view item) {
  return {ErrorCode::UnsupportedEncryption, 0, "Unsupported PKCS#12 " + std::string(item)};
}

Error limit_error() {
  return {ErrorCode::ContainerLimitExceeded, 0, "PKCS#12 resource limit exceeded"};
}

Result<DerValue> single(DerReader reader, std::uint8_t tag) {
  auto value = reader.read(tag);
  if (!value)
    return value.error();
  if (!reader.empty())
    return malformed("trailing data");
  return value;
}

std::string read_oid(DerReader& reader) {
  auto oid = reader.read(0x06);
  if (!oid || oid.value().value.size() > 64)
    return {};
  return oid.value().oid().value_or({});
}

std::optional<unsigned> integer(DerReader& reader) {
  auto encoded = reader.read(0x02);
  if (!encoded || encoded.value().value.size() > 4 || encoded.value().value.front() >= Byte{128}) {
    return {};
  }
  unsigned result = 0;
  for (auto b : encoded.value().value) result = (result << 8) | std::to_integer<unsigned>(b);
  return result;
}

std::optional<Hash> hash_algorithm(DerValue sequence, bool prf) {
  auto reader = sequence.reader();
  const auto oid = read_oid(reader);
  if (!reader.empty() && !single(reader, 0x05))
    return {};
  if (oid == (prf ? "1.2.840.113549.2.7" : "1.3.14.3.2.26"))
    return Hash::Sha1;
  if (oid == (prf ? "1.2.840.113549.2.9" : "2.16.840.1.101.3.4.2.1"))
    return Hash::Sha256;
  if (oid == (prf ? "1.2.840.113549.2.10" : "2.16.840.1.101.3.4.2.2"))
    return Hash::Sha384;
  if (oid == (prf ? "1.2.840.113549.2.11" : "2.16.840.1.101.3.4.2.3"))
    return Hash::Sha512;
  return {};
}

std::size_t hash_size(Hash hash) {
  switch (hash) {
    case Hash::Sha1:
      return 20;
    case Hash::Sha256:
      return 32;
    case Hash::Sha384:
      return 48;
    case Hash::Sha512:
      return 64;
  }
  return 0;
}

// PKCS#12 passwords include a UTF-16BE terminator. PBES2 instead uses the
// original UTF-8 bytes, including any embedded NULs but no implicit terminator.
Result<void> encode_password(std::string_view text, DerBytes& out) {
  if (text.size() > 4096)
    return limit_error();
  out.reserve(2 * text.size() + 2);
  const auto append = [&](unsigned unit) {
    out.push_back(static_cast<Byte>(unit >> 8));
    out.push_back(static_cast<Byte>(unit & 255));
  };
  while (!text.empty()) {
    auto scalar = doc::detail::next_scalar(text);
    if (!scalar)
      return scalar.error();
    if (scalar.value() > 0xffff) {
      const auto adjusted = scalar.value() - 0x10000;
      append(0xd800U + (adjusted >> 10));
      append(0xdc00U + (adjusted & 1023U));
    } else {
      append(scalar.value());
    }
  }
  append(0);
  return {};
}

// RFC 7292 appendix B.2, with 1, 2 and 3 selecting key, IV and MAC material.
// I is a sequence of big-endian v-byte integers. Each block after A1 requires
// adding the repeated previous digest and one to every integer independently.
template <std::size_t N>
void derive_pkcs12(std::array<Byte, N> (*hash)(DerView) noexcept, DerView password, DerView salt,
                   unsigned iterations, Byte purpose, std::span<Byte> out) {
  constexpr std::size_t v = N > 32 ? 128 : 64;
  const auto rounded = [](std::size_t n) { return (n + v - 1) / v * v; };
  Secret input(DerBytes(v + rounded(salt.size()) + rounded(password.size()), purpose));
  std::size_t pos = v;
  for (auto source : {salt, password}) {
    for (std::size_t i = 0; i < rounded(source.size()); ++i) {
      input.bytes[pos++] = source[i % source.size()];
    }
  }
  while (!out.empty()) {
    auto a = hash(input.bytes);
    for (unsigned round = 1; round < iterations; ++round) {
      auto next = hash(a);
      a = next;
      secure_zero(next);
    }
    const auto count = std::min(out.size(), a.size());
    std::copy_n(a.begin(), count, out.begin());
    out = out.subspan(count);
    if (!out.empty()) {
      for (std::size_t start = v; start < input.bytes.size(); start += v) {
        unsigned carry = 1;
        for (std::size_t i = v; i > 0; --i) {
          auto& b = input.bytes[start + i - 1];
          const auto sum =
              std::to_integer<unsigned>(b) + std::to_integer<unsigned>(a[(i - 1) % N]) + carry;
          b = static_cast<Byte>(sum & 255);
          carry = sum >> 8;
        }
      }
    }
    secure_zero(a);
  }
}

void pkcs12_kdf(Hash hash, DerView password, DerView salt, unsigned rounds, Byte purpose,
                std::span<Byte> out) {
  switch (hash) {
    case Hash::Sha1:
      derive_pkcs12<20>(sha1, password, salt, rounds, purpose, out);
      break;
    case Hash::Sha256:
      derive_pkcs12<32>(sha256, password, salt, rounds, purpose, out);
      break;
    case Hash::Sha384:
      derive_pkcs12<48>(sha384, password, salt, rounds, purpose, out);
      break;
    case Hash::Sha512:
      derive_pkcs12<64>(sha512, password, salt, rounds, purpose, out);
      break;
  }
}

// RFC 8018 section 5.2. The longest supported key is 32 bytes (at most two blocks).
void pbkdf2(Hash hash, DerView password, DerView salt, unsigned rounds, std::span<Byte> output) {
  DerBytes block(salt.begin(), salt.end());
  block.resize(salt.size() + 4);
  unsigned index = 1;
  while (!output.empty()) {
    block.back() = static_cast<Byte>(index++);
    Secret u(hmac(hash, password, block));
    const auto count = std::min(output.size(), u.bytes.size());
    std::copy_n(u.bytes.begin(), count, output.begin());
    for (unsigned i = 1; i < rounds; ++i) {
      u.replace(hmac(hash, password, u.bytes));
      for (std::size_t j = 0; j < count; ++j) output[j] ^= u.bytes[j];
    }
    output = output.subspan(count);
  }
}

struct BundleReader {
  SecurityLimits limits;
  DerView utf8, wide;
  Pkcs12 bundle;
  // Limit total work across MAC, encrypted SafeContents and shrouded keys.
  std::size_t remaining_rounds = 4'000'000;
  std::size_t remaining_bags = 1024;

  bool charge(DerView salt, unsigned rounds, std::size_t blocks) {
    if (salt.empty() || salt.size() > 4096 || !rounds || rounds > remaining_rounds / blocks) {
      return false;
    }
    remaining_rounds -= rounds * blocks;
    return true;
  }

  Result<void> verify_mac(DerReader data, DerView contents) {
    auto info = data.read(0x30);
    auto salt = data.read(0x04);
    const auto rounds = data.empty() ? 1U : integer(data).value_or(0);
    if (!info || !salt || !data.empty() || !rounds)
      return malformed("MacData");
    auto digest = info.value().reader();
    auto algorithm = digest.read(0x30);
    auto expected = single(digest, 0x04);
    if (!algorithm || !expected)
      return malformed("DigestInfo");
    auto hash = hash_algorithm(algorithm.value(), false);
    if (!hash)
      return unsupported("MAC algorithm");
    const auto length = hash_size(*hash);
    if (expected.value().value.size() != length)
      return malformed("MAC length");
    // Some exporters encode the empty password with zero bytes instead of
    // a two-byte terminator. Select the variant solely by successful MAC.
    for (;;) {
      if (!charge(salt.value().value, rounds, 1))
        return limit_error();
      Secret key{DerBytes(length)};
      pkcs12_kdf(*hash, wide, salt.value().value, rounds, Byte{3}, key.bytes);
      Secret actual(hmac(*hash, key.bytes, contents));
      if (constant_time_equal(actual.bytes, expected.value().value))
        return {};
      if (!utf8.empty() || wide.empty()) {
        return Error{ErrorCode::AuthenticationFailed, 0, "PKCS#12 password or MAC is invalid"};
      }
      wide = {};
    }
  }

  Result<DerBytes> decrypt_pbes2(DerReader parameters, DerView ciphertext) {
    auto kdf = parameters.read(0x30);
    auto scheme = single(parameters, 0x30);
    if (!kdf || !scheme)
      return malformed("PBES2 parameters");
    auto cipher = scheme.value().reader();
    const auto oid = read_oid(cipher);
    const auto iv = single(cipher, 0x04);
    const bool triple_des = oid == "1.2.840.113549.3.7";
    const std::size_t length = oid == "2.16.840.1.101.3.4.1.2"                  ? 16
                               : oid == "2.16.840.1.101.3.4.1.22" || triple_des ? 24
                               : oid == "2.16.840.1.101.3.4.1.42"               ? 32
                                                                                : 0;
    if (!length)
      return unsupported("PBES2 cipher");
    if (!iv || iv.value().value.size() != (triple_des ? 8U : 16U))
      return malformed("PBES2 IV");
    auto kdf_info = kdf.value().reader();
    if (read_oid(kdf_info) != "1.2.840.113549.1.5.12")
      return unsupported("PBES2 KDF");
    auto params = single(kdf_info, 0x30);
    if (!params)
      return params.error();
    auto fields = params.value().reader();
    auto salt = fields.read(0x04);
    const auto rounds = integer(fields);
    if (!salt || !rounds || !*rounds)
      return malformed("PBKDF2 parameters");
    if (fields.peek_tag() == 0x02 && integer(fields) != length)
      return malformed("PBKDF2 keyLength");
    std::optional<Hash> prf = Hash::Sha1;
    if (!fields.empty()) {
      auto alg = single(fields, 0x30);
      if (!alg)
        return alg.error();
      prf = hash_algorithm(alg.value(), true);
      if (!prf)
        return unsupported("PBKDF2 PRF");
    }
    if (!charge(salt.value().value, *rounds, length > hash_size(*prf) ? 2 : 1))
      return limit_error();
    Secret key{DerBytes(length)};
    pbkdf2(*prf, utf8, salt.value().value, *rounds, key.bytes);
    const auto nonce = iv.value().value;
    if (triple_des) {
      return detail::decrypt_legacy_pbe(detail::LegacyCipher::TripleDes, key.bytes, nonce,
                                        ciphertext);
    }
    if (length == 16)
      return aes_128_cbc_decrypt(key.bytes, nonce, ciphertext);
    if (length == 24)
      return aes_192_cbc_decrypt(key.bytes, nonce, ciphertext);
    return aes_256_cbc_decrypt(key.bytes, nonce, ciphertext);
  }

  Result<DerBytes> decrypt(DerReader info, DerView ciphertext) {
    const auto oid = read_oid(info);
    auto params = single(info, 0x30);
    if (!params)
      return params.error();
    if (oid == "1.2.840.113549.1.5.13") {
      return decrypt_pbes2(params.value().reader(), ciphertext);
    }
    using Cipher = detail::LegacyCipher;
    const std::size_t length = oid == "1.2.840.113549.1.12.1.3"   ? 24
                               : oid == "1.2.840.113549.1.12.1.4" ? 16
                               : oid == "1.2.840.113549.1.12.1.5" ? 16
                               : oid == "1.2.840.113549.1.12.1.6" ? 5
                                                                  : 0;
    if (!length)
      return unsupported("password encryption algorithm");
    auto legacy = params.value().reader();
    auto salt = legacy.read(0x04);
    const auto rounds = integer(legacy);
    if (!salt || !rounds || !*rounds || !legacy.empty())
      return malformed("PBE parameters");
    if (!charge(salt.value().value, *rounds, length > 20 ? 3 : 2))
      return limit_error();
    Secret key{DerBytes(length)}, iv{DerBytes(8)};
    pkcs12_kdf(Hash::Sha1, wide, salt.value().value, *rounds, Byte{1}, key.bytes);
    pkcs12_kdf(Hash::Sha1, wide, salt.value().value, *rounds, Byte{2}, iv.bytes);
    const auto cipher = oid.back() < '5' ? Cipher::TripleDes : Cipher::Rc2;
    return detail::decrypt_legacy_pbe(cipher, key.bytes, iv.bytes, ciphertext);
  }

  Result<void> key_bag(DerValue payload, bool encrypted) {
    if (!bundle.key_der.empty())
      return unsupported("multiple private keys");
    if (encrypted) {
      auto body = payload.reader();
      auto algorithm = body.read(0x30);
      auto ciphertext = single(body, 0x04);
      if (!algorithm || !ciphertext)
        return malformed("EncryptedPrivateKeyInfo");
      auto key = decrypt(algorithm.value().reader(), ciphertext.value().value);
      if (!key)
        return key.error();
      bundle.key_der = std::move(key.value());
    } else {
      bundle.key_der.assign(payload.encoded.begin(), payload.encoded.end());
    }
    auto key = single(DerReader(bundle.key_der, limits), 0x30);
    if (!key)
      return key.error();
    auto info = key.value().reader();
    const auto version = integer(info);
    if (!version || *version > 1 || !info.read(0x30) || !info.read(0x04)) {
      return malformed("PrivateKeyInfo");
    }
    if (info.peek_tag() == 0xa0 && !info.read(0xa0))
      return malformed("key attributes");
    if (*version == 1 && !info.read(0x81))
      return malformed("public key");
    if (!info.empty())
      return malformed("private key fields");
    return {};
  }

  Result<void> cert_bag(DerReader bag) {
    if (read_oid(bag) != "1.2.840.113549.1.9.22.1")
      return unsupported("certificate type");
    auto wrapper = single(bag, 0xa0);
    if (!wrapper)
      return wrapper.error();
    auto cert = single(wrapper.value().reader(), 0x04);
    if (!cert)
      return cert.error();
    auto bytes = cert.value().value;
    if (!single(DerReader(bytes, limits), 0x30))
      return malformed("certificate");
    bundle.certificates.emplace_back(bytes.begin(), bytes.end());
    return {};
  }

  Result<void> bags(DerReader contents, std::size_t depth) {
    if (depth >= std::min<std::size_t>(limits.max_nesting_depth, 32)) {
      return Error{ErrorCode::NestingDepthExceeded, 0, "Excessive PKCS#12 SafeContents depth"};
    }
    while (!contents.empty()) {
      if (!remaining_bags)
        return limit_error();
      --remaining_bags;
      auto item = contents.read(0x30);
      if (!item)
        return item.error();
      auto bag = item.value().reader();
      const auto type = read_oid(bag);
      auto wrapper = bag.read(0xa0);
      if (type.empty() || !wrapper || (!bag.empty() && !single(bag, 0x31))) {
        return malformed("SafeBag");
      }
      // CRLs, secret bags and unrelated vendor metadata cannot select a signer.
      if (type != kKeyBag && type != kShroudedKey && type != kCertBag && type != kSafeBag)
        continue;
      auto payload = single(wrapper.value().reader(), 0x30);
      if (!payload)
        return payload.error();
      auto status = type == kSafeBag   ? bags(payload.value().reader(), depth + 1)
                    : type == kCertBag ? cert_bag(payload.value().reader())
                                       : key_bag(payload.value(), type == kShroudedKey);
      if (!status)
        return status.error();
    }
    return {};
  }

  Result<DerBytes> encrypted_data(DerReader data) {
    const auto version = integer(data);
    auto info = data.read(0x30);
    if (!info || !version || (*version != 0 && *version != 2) ||
        (*version == 2 && !data.read(0xa1)) || !data.empty())
      return malformed("EncryptedData");
    auto fields = info.value().reader();
    if (read_oid(fields) != kData)
      return unsupported("encrypted content type");
    auto algorithm = fields.read(0x30);
    auto ciphertext = single(fields, 0x80);
    if (!algorithm || !ciphertext)
      return malformed("EncryptedContentInfo");
    return decrypt(algorithm.value().reader(), ciphertext.value().value);
  }

  Result<void> authenticated_safe(DerView bytes) {
    auto contents = single(DerReader(bytes, limits), 0x30);
    if (!contents)
      return contents.error();
    auto items = contents.value().reader();
    while (!items.empty()) {
      auto item = items.read(0x30);
      if (!item)
        return item.error();
      auto fields = item.value().reader();
      const auto type = read_oid(fields);
      auto content = single(fields, 0xa0);
      if (!content)
        return content.error();
      Secret decrypted;
      DerView safe;
      if (type == kData) {
        auto data = single(content.value().reader(), 0x04);
        if (!data)
          return data.error();
        safe = data.value().value;
      } else if (type == kEncrypted) {
        auto data = single(content.value().reader(), 0x30);
        if (!data)
          return data.error();
        auto plain = encrypted_data(data.value().reader());
        if (!plain)
          return plain.error();
        decrypted.bytes = std::move(plain.value());
        safe = decrypted.bytes;
      } else {
        return unsupported("AuthenticatedSafe content type");
      }
      auto sequence = single(DerReader(safe, limits), 0x30);
      if (!sequence)
        return sequence.error();
      auto status = bags(sequence.value().reader(), 0);
      if (!status)
        return status.error();
    }
    if (bundle.key_der.empty() || bundle.certificates.empty()) {
      return Error{ErrorCode::NotFound, 0, "PKCS#12 requires a private key and certificate"};
    }
    return {};
  }
};

}  // namespace

Result<Pkcs12> parse_pkcs12(DerView bytes, std::string_view password, SecurityLimits limits) {
  if (bytes.size() > limits.max_string_bytes)
    return limit_error();
  auto pfx = single(DerReader(bytes, limits), 0x30);
  if (!pfx)
    return pfx.error();
  auto fields = pfx.value().reader();
  if (integer(fields) != 3)
    return unsupported("version");
  auto info = fields.read(0x30);
  if (!info)
    return info.error();
  if (fields.empty()) {
    return Error{ErrorCode::AuthenticationFailed, 0,
                 "PKCS#12 requires password integrity protection"};
  }
  auto mac = single(fields, 0x30);
  if (!mac)
    return mac.error();
  auto content = info.value().reader();
  if (read_oid(content) != kData)
    return unsupported("integrity mode");
  auto wrapper = single(content, 0xa0);
  if (!wrapper)
    return wrapper.error();
  auto safe = single(wrapper.value().reader(), 0x04);
  if (!safe)
    return safe.error();
  Secret wide;
  auto encoded = encode_password(password, wide.bytes);
  if (!encoded)
    return encoded.error();
  BundleReader reader{limits, std::as_bytes(std::span(password)), wide.bytes, {}};
  auto auth = reader.verify_mac(mac.value().reader(), safe.value().value);
  if (!auth)
    return auth.error();
  auto decoded = reader.authenticated_safe(safe.value().value);
  if (!decoded)
    return decoded.error();
  return std::move(reader.bundle);
}

}  // namespace vellum::crypto
