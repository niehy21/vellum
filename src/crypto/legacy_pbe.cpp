#include "legacy_pbe.hpp"

#include <algorithm>
#include <array>
#include <bit>

#include "vellum/crypto/primitives.hpp"

namespace vellum::crypto::detail {
namespace {

using U16 = std::uint16_t;
using U32 = std::uint32_t;
using U64 = std::uint64_t;
using Byte = std::byte;

// FIPS 46-3. Table entries count from 1 at the most significant bit.
template <unsigned Width, std::size_t N>
U64 permute(U64 input, const unsigned (&positions)[N]) {
  U64 result = 0;
  for (unsigned bit : positions) result = (result << 1) | ((input >> (Width - bit)) & 1U);
  return result;
}

U64 load_be(DerView bytes) {
  U64 value = 0;
  for (auto b : bytes) value = (value << 8) | std::to_integer<unsigned>(b);
  return value;
}

// clang-format off
constexpr unsigned kInitial[] = {
  58,50,42,34,26,18,10,2,60,52,44,36,28,20,12,4,
  62,54,46,38,30,22,14,6,64,56,48,40,32,24,16,8,
  57,49,41,33,25,17,9,1,59,51,43,35,27,19,11,3,
  61,53,45,37,29,21,13,5,63,55,47,39,31,23,15,7
};
constexpr unsigned kFinal[] = {
  40,8,48,16,56,24,64,32,39,7,47,15,55,23,63,31,
  38,6,46,14,54,22,62,30,37,5,45,13,53,21,61,29,
  36,4,44,12,52,20,60,28,35,3,43,11,51,19,59,27,
  34,2,42,10,50,18,58,26,33,1,41,9,49,17,57,25
};
constexpr unsigned kPc1[] = {
  57,49,41,33,25,17,9,1,58,50,42,34,26,18,
  10,2,59,51,43,35,27,19,11,3,60,52,44,36,
  63,55,47,39,31,23,15,7,62,54,46,38,30,22,
  14,6,61,53,45,37,29,21,13,5,28,20,12,4
};
constexpr unsigned kPc2[] = {
  14,17,11,24,1,5,3,28,15,6,21,10,23,19,12,4,26,8,16,7,27,20,13,2,
  41,52,31,37,47,55,30,40,51,45,33,48,44,49,39,56,34,53,46,42,50,36,29,32
};
constexpr unsigned kExpansion[] = {
  32,1,2,3,4,5,4,5,6,7,8,9,8,9,10,11,12,13,12,13,14,15,16,17,
  16,17,18,19,20,21,20,21,22,23,24,25,24,25,26,27,28,29,28,29,30,31,32,1
};
constexpr unsigned kPermutation[] = {
  16,7,20,21,29,12,28,17,1,15,23,26,5,18,31,10,
  2,8,24,14,32,27,3,9,19,13,30,6,22,11,4,25
};
constexpr unsigned kBoxes[8][64] = {
  {14,4,13,1,2,15,11,8,3,10,6,12,5,9,0,7,
   0,15,7,4,14,2,13,1,10,6,12,11,9,5,3,8,
   4,1,14,8,13,6,2,11,15,12,9,7,3,10,5,0,
   15,12,8,2,4,9,1,7,5,11,3,14,10,0,6,13},
  {15,1,8,14,6,11,3,4,9,7,2,13,12,0,5,10,
   3,13,4,7,15,2,8,14,12,0,1,10,6,9,11,5,
   0,14,7,11,10,4,13,1,5,8,12,6,9,3,2,15,
   13,8,10,1,3,15,4,2,11,6,7,12,0,5,14,9},
  {10,0,9,14,6,3,15,5,1,13,12,7,11,4,2,8,
   13,7,0,9,3,4,6,10,2,8,5,14,12,11,15,1,
   13,6,4,9,8,15,3,0,11,1,2,12,5,10,14,7,
   1,10,13,0,6,9,8,7,4,15,14,3,11,5,2,12},
  {7,13,14,3,0,6,9,10,1,2,8,5,11,12,4,15,
   13,8,11,5,6,15,0,3,4,7,2,12,1,10,14,9,
   10,6,9,0,12,11,7,13,15,1,3,14,5,2,8,4,
   3,15,0,6,10,1,13,8,9,4,5,11,12,7,2,14},
  {2,12,4,1,7,10,11,6,8,5,3,15,13,0,14,9,
   14,11,2,12,4,7,13,1,5,0,15,10,3,9,8,6,
   4,2,1,11,10,13,7,8,15,9,12,5,6,3,0,14,
   11,8,12,7,1,14,2,13,6,15,0,9,10,4,5,3},
  {12,1,10,15,9,2,6,8,0,13,3,4,14,7,5,11,
   10,15,4,2,7,12,9,5,6,1,13,14,0,11,3,8,
   9,14,15,5,2,8,12,3,7,0,4,10,1,13,11,6,
   4,3,2,12,9,5,15,10,11,14,1,7,6,0,8,13},
  {4,11,2,14,15,0,8,13,3,12,9,7,5,10,6,1,
   13,0,11,7,4,9,1,10,14,3,5,12,2,15,8,6,
   1,4,11,13,12,3,7,14,10,15,6,8,0,5,9,2,
   6,11,13,8,1,4,10,7,9,5,0,15,14,2,3,12},
  {13,2,8,4,6,15,11,1,10,9,3,14,5,0,12,7,
   1,15,13,8,10,3,7,4,12,5,6,11,0,14,9,2,
   7,11,4,1,9,12,14,2,0,6,10,13,15,3,5,8,
   2,1,14,7,4,10,8,13,15,12,9,0,3,5,6,11}
};
// clang-format on

class TripleDes {
public:
  explicit TripleDes(DerView key) {
    constexpr unsigned shifts[] = {1, 1, 2, 2, 2, 2, 2, 2, 1, 2, 2, 2, 2, 2, 2, 1};
    // Decrypt with K3, encrypt with K2, then decrypt with K1. K3 = K1 for two-key TDEA.
    for (unsigned stage = 0; stage < 3; ++stage) {
      const auto offset = (2 - stage) * 8 % key.size();
      U64 selected = permute<64>(load_be(key.subspan(offset, 8)), kPc1);
      U64 c = selected >> 28, d = selected & 0xfffffffU;
      for (unsigned round = 0; round < 16; ++round) {
        const auto s = shifts[round];
        c = ((c << s) | (c >> (28 - s))) & 0xfffffffU;
        d = ((d << s) | (d >> (28 - s))) & 0xfffffffU;
        keys_[stage][stage == 1 ? round : 15 - round] = permute<56>((c << 28) | d, kPc2);
      }
      secure_zero(std::as_writable_bytes(std::span(&selected, 1)));
      secure_zero(std::as_writable_bytes(std::span(&c, 1)));
      secure_zero(std::as_writable_bytes(std::span(&d, 1)));
    }
  }

  ~TripleDes() { secure_zero(std::as_writable_bytes(std::span(keys_))); }

  void decrypt(DerView input, std::span<Byte> output) const {
    const U64 block = permute<64>(load_be(input), kInitial);
    U32 left = static_cast<U32>(block >> 32), right = static_cast<U32>(block);
    // Final and initial permutations cancel between DES stages.
    for (const auto& stage : keys_) {
      for (auto subkey : stage) {
        const auto expanded = permute<32>(right, kExpansion) ^ subkey;
        unsigned substituted = 0;
        for (unsigned i = 0; i < 8; ++i) {
          const auto group = static_cast<unsigned>((expanded >> (42 - 6 * i)) & 63U);
          const auto row = ((group & 32U) >> 4) | (group & 1U);
          substituted = (substituted << 4) | kBoxes[i][16 * row + ((group >> 1) & 15U)];
        }
        left ^= static_cast<U32>(permute<32>(substituted, kPermutation));
        std::swap(left, right);
      }
      std::swap(left, right);
    }
    const auto plain = permute<64>((static_cast<U64>(left) << 32) | right, kFinal);
    for (unsigned i = 0; i < 8; ++i) output[i] = static_cast<Byte>((plain >> (56 - 8 * i)) & 255U);
  }

private:
  U64 keys_[3][16];
};

// RFC 2268 sections 2 and 4. Both PKCS#12 RC2 profiles use T1 = 8*T.
class Rc2 {
public:
  explicit Rc2(DerView key) {
    // clang-format off
    constexpr std::uint8_t pi[256] = {
      0xd9,0x78,0xf9,0xc4,0x19,0xdd,0xb5,0xed,0x28,0xe9,0xfd,0x79,0x4a,0xa0,0xd8,0x9d,
      0xc6,0x7e,0x37,0x83,0x2b,0x76,0x53,0x8e,0x62,0x4c,0x64,0x88,0x44,0x8b,0xfb,0xa2,
      0x17,0x9a,0x59,0xf5,0x87,0xb3,0x4f,0x13,0x61,0x45,0x6d,0x8d,0x09,0x81,0x7d,0x32,
      0xbd,0x8f,0x40,0xeb,0x86,0xb7,0x7b,0x0b,0xf0,0x95,0x21,0x22,0x5c,0x6b,0x4e,0x82,
      0x54,0xd6,0x65,0x93,0xce,0x60,0xb2,0x1c,0x73,0x56,0xc0,0x14,0xa7,0x8c,0xf1,0xdc,
      0x12,0x75,0xca,0x1f,0x3b,0xbe,0xe4,0xd1,0x42,0x3d,0xd4,0x30,0xa3,0x3c,0xb6,0x26,
      0x6f,0xbf,0x0e,0xda,0x46,0x69,0x07,0x57,0x27,0xf2,0x1d,0x9b,0xbc,0x94,0x43,0x03,
      0xf8,0x11,0xc7,0xf6,0x90,0xef,0x3e,0xe7,0x06,0xc3,0xd5,0x2f,0xc8,0x66,0x1e,0xd7,
      0x08,0xe8,0xea,0xde,0x80,0x52,0xee,0xf7,0x84,0xaa,0x72,0xac,0x35,0x4d,0x6a,0x2a,
      0x96,0x1a,0xd2,0x71,0x5a,0x15,0x49,0x74,0x4b,0x9f,0xd0,0x5e,0x04,0x18,0xa4,0xec,
      0xc2,0xe0,0x41,0x6e,0x0f,0x51,0xcb,0xcc,0x24,0x91,0xaf,0x50,0xa1,0xf4,0x70,0x39,
      0x99,0x7c,0x3a,0x85,0x23,0xb8,0xb4,0x7a,0xfc,0x02,0x36,0x5b,0x25,0x55,0x97,0x31,
      0x2d,0x5d,0xfa,0x98,0xe3,0x8a,0x92,0xae,0x05,0xdf,0x29,0x10,0x67,0x6c,0xba,0xc9,
      0xd3,0x00,0xe6,0xcf,0xe1,0x9e,0xa8,0x2c,0x63,0x16,0x01,0x3f,0x58,0xe2,0x89,0xa9,
      0x0d,0x38,0x34,0x1b,0xab,0x33,0xff,0xb0,0xbb,0x48,0x0c,0x5f,0xb9,0xb1,0xcd,0x2e,
      0xc5,0xf3,0xdb,0x47,0xe5,0xa5,0x9c,0x77,0x0a,0xa6,0x20,0x68,0xfe,0x7f,0xc1,0xad
    };
    // clang-format on
    std::uint8_t bytes[128];
    const auto t = key.size();
    for (std::size_t i = 0; i < t; ++i) bytes[i] = std::to_integer<std::uint8_t>(key[i]);
    for (std::size_t i = t; i < 128; ++i) {
      bytes[i] = pi[(bytes[i - 1] + bytes[i - t]) & 255];
    }
    bytes[128 - t] = pi[bytes[128 - t]];
    for (std::size_t i = 128 - t; i > 0; --i) bytes[i - 1] = pi[bytes[i] ^ bytes[i - 1 + t]];
    for (unsigned i = 0; i < 64; ++i) {
      keys_[i] = static_cast<U16>(bytes[2 * i] | (bytes[2 * i + 1] << 8));
    }
    secure_zero(std::as_writable_bytes(std::span(bytes)));
  }
  ~Rc2() { secure_zero(std::as_writable_bytes(std::span(keys_))); }

  void decrypt(DerView input, std::span<Byte> output) const {
    constexpr int shifts[] = {1, 2, 3, 5};
    U16 r[4];
    for (unsigned i = 0; i < 4; ++i) {
      r[i] = static_cast<U16>(std::to_integer<unsigned>(input[2 * i]) |
                              (std::to_integer<unsigned>(input[2 * i + 1]) << 8));
    }
    for (int round = 15; round >= 0; --round) {
      if (round == 10 || round == 4) {
        for (int i = 3; i >= 0; --i) r[i] -= keys_[r[(i + 3) % 4] & 63];
      }
      for (int i = 3; i >= 0; --i) {
        const auto prev = r[(i + 3) % 4];
        const auto mix = (prev & r[(i + 2) % 4]) | (~prev & r[(i + 1) % 4]);
        r[i] = static_cast<U16>(std::rotr(r[i], shifts[i]) - keys_[4 * round + i] - mix);
      }
    }
    for (unsigned i = 0; i < 4; ++i) {
      output[2 * i] = static_cast<Byte>(r[i] & 255);
      output[2 * i + 1] = static_cast<Byte>(r[i] >> 8);
    }
    secure_zero(std::as_writable_bytes(std::span(r)));
  }

private:
  U16 keys_[64];
};

}  // namespace

Result<DerBytes> decrypt_legacy_pbe(LegacyCipher cipher, DerView key, DerView iv,
                                    DerView ciphertext) {
  const bool des = cipher == LegacyCipher::TripleDes;
  if (iv.size() != 8 || ciphertext.empty() || ciphertext.size() % 8 != 0 ||
      (key.size() != 16 && key.size() != (des ? 24U : 5U))) {
    return Error{ErrorCode::SyntaxError, 0, "Invalid legacy PBE parameters"};
  }
  DerBytes output(ciphertext.size());
  const auto cbc = [&](const auto& block_cipher) {
    for (std::size_t i = 0; i < ciphertext.size(); i += 8) {
      const auto block = ciphertext.subspan(i, 8);
      block_cipher.decrypt(block, std::span(output).subspan(i, 8));
      for (unsigned j = 0; j < 8; ++j) output[i + j] ^= iv[j];
      iv = block;
    }
  };
  if (des) {
    cbc(TripleDes(key));
  } else {
    cbc(Rc2(key));
  }
  const auto padding = std::to_integer<unsigned>(output.back());
  unsigned invalid = (padding - 1U) >> 3U;
  for (unsigned i = 0; i < 8; ++i) {
    const unsigned mask = 0U - ((i - padding) >> 31);
    invalid |= mask & (std::to_integer<unsigned>(output[output.size() - 1 - i]) ^ padding);
  }
  if (invalid) {
    secure_zero(output);
    return Error{ErrorCode::SyntaxError, 0, "Invalid legacy PBE padding"};
  }
  output.resize(output.size() - padding);
  return output;
}

}  // namespace vellum::crypto::detail
