#include "vellum/crypto/primitives.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// The Windows types above must be visible before bcrypt.h.
#include <bcrypt.h>
#else
#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#endif

namespace vellum::crypto {
namespace {

using View = std::span<const std::byte>;
using Bytes = std::vector<std::byte>;
using U32 = std::uint32_t;
using U64 = std::uint64_t;

template <typename Word, bool Little = false>
Word load_word(const std::byte* src) noexcept {
  Word word = 0;
  for (std::size_t i = 0; i < sizeof(Word); ++i) {
    word = (word << 8U) | std::to_integer<Word>(src[Little ? sizeof(Word) - 1 - i : i]);
  }
  return word;
}

template <bool Little = false, typename Word>
void store_word(std::byte* dest, Word word) noexcept {
  for (std::size_t i = 0; i < sizeof(Word); ++i) {
    dest[Little ? i : sizeof(Word) - 1 - i] = static_cast<std::byte>(word & 255U);
    word >>= 8U;
  }
}

// RFC 1321 and FIPS 180-4 use the same bit padding with different length fields.
// Pass complete blocks straight through and construct only the final one or two.
template <std::size_t BlockSize, bool Little = false, typename Compress>
void hash_blocks(View input, View second, Compress compress) noexcept {
  const auto size = static_cast<U64>(input.size()) + second.size();
  std::byte tail[BlockSize * 2]{};
  std::size_t used = 0;
  for (auto part : {input, second}) {
    if (part.empty()) {
      continue;
    }
    if (used != 0) {
      const auto count = std::min(BlockSize - used, part.size());
      std::memcpy(tail + used, part.data(), count);
      used += count;
      if (used < BlockSize) {
        continue;
      }
      compress(tail);
      std::fill_n(tail, BlockSize, std::byte{});
      used = 0;
      part = part.subspan(count);
    }
    while (part.size() >= BlockSize) {
      compress(part.data());
      part = part.subspan(BlockSize);
    }
    if (!part.empty()) {
      std::memcpy(tail, part.data(), part.size());
      used = part.size();
    }
  }
  tail[used] = std::byte{0x80};
  constexpr auto length_bytes = BlockSize / 8;
  const auto end = used < BlockSize - length_bytes ? BlockSize : 2 * BlockSize;
  if constexpr (length_bytes == 16) {
    store_word(tail + end - 16, size >> 61U);
  }
  store_word<Little>(tail + end - 8, size << 3U);
  compress(tail);
  if (end > BlockSize) {
    compress(tail + BlockSize);
  }
  secure_zero(tail);
}

constexpr U32 kMd5[] = {
    0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
    0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
    0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
    0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
    0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
    0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
    0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
    0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
};

constexpr int kMd5Shift[4][4] = {{7, 12, 17, 22}, {5, 9, 14, 20}, {4, 11, 16, 23}, {6, 10, 15, 21}};

// FIPS 180-4 section 4.2. SHA-256 uses the upper halves of the first 64 constants.
constexpr U64 kSha[] = {
    0x428a2f98d728ae22, 0x7137449123ef65cd, 0xb5c0fbcfec4d3b2f, 0xe9b5dba58189dbbc,
    0x3956c25bf348b538, 0x59f111f1b605d019, 0x923f82a4af194f9b, 0xab1c5ed5da6d8118,
    0xd807aa98a3030242, 0x12835b0145706fbe, 0x243185be4ee4b28c, 0x550c7dc3d5ffb4e2,
    0x72be5d74f27b896f, 0x80deb1fe3b1696b1, 0x9bdc06a725c71235, 0xc19bf174cf692694,
    0xe49b69c19ef14ad2, 0xefbe4786384f25e3, 0x0fc19dc68b8cd5b5, 0x240ca1cc77ac9c65,
    0x2de92c6f592b0275, 0x4a7484aa6ea6e483, 0x5cb0a9dcbd41fbd4, 0x76f988da831153b5,
    0x983e5152ee66dfab, 0xa831c66d2db43210, 0xb00327c898fb213f, 0xbf597fc7beef0ee4,
    0xc6e00bf33da88fc2, 0xd5a79147930aa725, 0x06ca6351e003826f, 0x142929670a0e6e70,
    0x27b70a8546d22ffc, 0x2e1b21385c26c926, 0x4d2c6dfc5ac42aed, 0x53380d139d95b3df,
    0x650a73548baf63de, 0x766a0abb3c77b2a8, 0x81c2c92e47edaee6, 0x92722c851482353b,
    0xa2bfe8a14cf10364, 0xa81a664bbc423001, 0xc24b8b70d0f89791, 0xc76c51a30654be30,
    0xd192e819d6ef5218, 0xd69906245565a910, 0xf40e35855771202a, 0x106aa07032bbd1b8,
    0x19a4c116b8d2d0c8, 0x1e376c085141ab53, 0x2748774cdf8eeb99, 0x34b0bcb5e19b48a8,
    0x391c0cb3c5c95a63, 0x4ed8aa4ae3418acb, 0x5b9cca4f7763e373, 0x682e6ff3d6b2b8a3,
    0x748f82ee5defb2fc, 0x78a5636f43172f60, 0x84c87814a1f0ab72, 0x8cc702081a6439ec,
    0x90befffa23631e28, 0xa4506cebde82bde9, 0xbef9a3f7b2c67915, 0xc67178f2e372532b,
    0xca273eceea26619c, 0xd186b8c721c0c207, 0xeada7dd6cde0eb1e, 0xf57d4f7fee6ed178,
    0x06f067aa72176fba, 0x0a637dc5a2c898a6, 0x113f9804bef90dae, 0x1b710b35131c471b,
    0x28db77f523047d84, 0x32caab7b40c72493, 0x3c9ebe0a15c9bebc, 0x431d67c49c100d4c,
    0x4cc5d4becb3e42b6, 0x597f299cfc657e2a, 0x5fcb6fab3ad6faec, 0x6c44198c4a475817,
};

template <std::size_t DigestSize, typename Word>
std::array<std::byte, DigestSize> sha2(View input, View second, std::array<Word, 8> state) noexcept {
  constexpr bool wide = sizeof(Word) == 8;
  constexpr unsigned rounds = wide ? 80 : 64;
  Word schedule[rounds];
  hash_blocks<16 * sizeof(Word)>(input, second, [&](const std::byte* block) {
    for (unsigned i = 0; i < 16; ++i) {
      schedule[i] = load_word<Word>(block + i * sizeof(Word));
    }
    for (unsigned i = 16; i < rounds; ++i) {
      const Word x = schedule[i - 15];
      const Word y = schedule[i - 2];
      const Word s0 =
          std::rotr(x, wide ? 1 : 7) ^ std::rotr(x, wide ? 8 : 18) ^ (x >> (wide ? 7 : 3));
      const Word s1 =
          std::rotr(y, wide ? 19 : 17) ^ std::rotr(y, wide ? 61 : 19) ^ (y >> (wide ? 6 : 10));
      schedule[i] = schedule[i - 16] + s0 + schedule[i - 7] + s1;
    }
    auto [a, b, c, d, e, f, g, h] = state;
    for (unsigned i = 0; i < rounds; ++i) {
      const Word k = static_cast<Word>(kSha[i] >> (wide ? 0 : 32));
      const Word sum1 =
          std::rotr(e, wide ? 14 : 6) ^ std::rotr(e, wide ? 18 : 11) ^ std::rotr(e, wide ? 41 : 25);
      const Word sum0 =
          std::rotr(a, wide ? 28 : 2) ^ std::rotr(a, wide ? 34 : 13) ^ std::rotr(a, wide ? 39 : 22);
      const Word choose = (e & f) ^ (~e & g);
      const Word majority = (a & b) ^ (a & c) ^ (b & c);
      const Word t1 = h + sum1 + choose + k + schedule[i];
      const Word t2 = sum0 + majority;
      h = g;
      g = f;
      f = e;
      e = d + t1;
      d = c;
      c = b;
      b = a;
      a = t1 + t2;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
  });
  std::array<std::byte, DigestSize> digest;
  for (std::size_t i = 0; i < DigestSize / sizeof(Word); ++i) {
    store_word(digest.data() + i * sizeof(Word), state[i]);
  }
  secure_zero(std::as_writable_bytes(std::span(schedule)));
  secure_zero(std::as_writable_bytes(std::span(state)));
  return digest;
}

}  // namespace

std::array<std::byte, 16> md5(View input) noexcept {
  U32 state[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
  U32 words[16];
  hash_blocks<64, true>(input, {}, [&](const std::byte* block) {
    for (unsigned i = 0; i < 16; ++i) {
      words[i] = load_word<U32, true>(block + 4 * i);
    }
    auto [a, b, c, d] = state;
    for (unsigned i = 0; i < 64; ++i) {
      U32 f;
      unsigned index;
      if (i < 16) {
        f = (b & c) | (~b & d);
        index = i;
      } else if (i < 32) {
        f = (b & d) | (c & ~d);
        index = (5 * i + 1) % 16;
      } else if (i < 48) {
        f = b ^ c ^ d;
        index = (3 * i + 5) % 16;
      } else {
        f = c ^ (b | ~d);
        index = (7 * i) % 16;
      }
      const U32 t = a + f + kMd5[i] + words[index];
      a = d;
      d = c;
      c = b;
      b += std::rotl(t, kMd5Shift[i / 16][i % 4]);
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
  });
  std::array<std::byte, 16> digest;
  for (unsigned i = 0; i < 4; ++i) {
    store_word<true>(digest.data() + 4 * i, state[i]);
  }
  secure_zero(std::as_writable_bytes(std::span(words)));
  secure_zero(std::as_writable_bytes(std::span(state)));
  return digest;
}

std::array<std::byte, 20> sha1(View input) noexcept {
  return sha1(input, {});
}

std::array<std::byte, 20> sha1(View input, View second) noexcept {
  U32 state[5] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0};
  constexpr U32 constants[] = {0x5a827999, 0x6ed9eba1, 0x8f1bbcdc, 0xca62c1d6};
  U32 words[80];
  hash_blocks<64>(input, second, [&](const std::byte* block) {
    for (unsigned i = 0; i < 16; ++i) {
      words[i] = load_word<U32>(block + i * 4);
    }
    for (unsigned i = 16; i < 80; ++i) {
      words[i] = std::rotl(words[i - 3] ^ words[i - 8] ^ words[i - 14] ^ words[i - 16], 1);
    }
    auto [a, b, c, d, e] = state;
    for (unsigned i = 0; i < 80; ++i) {
      U32 f = b ^ c ^ d;
      if (i < 20) {
        f = (b & c) | (~b & d);
      } else if (i >= 40 && i < 60) {
        f = (b & c) | (b & d) | (c & d);
      }
      const U32 t = std::rotl(a, 5) + f + e + constants[i / 20] + words[i];
      e = d;
      d = c;
      c = std::rotl(b, 30);
      b = a;
      a = t;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
  });
  std::array<std::byte, 20> digest;
  for (unsigned i = 0; i < 5; ++i) {
    store_word(digest.data() + 4 * i, state[i]);
  }
  secure_zero(std::as_writable_bytes(std::span(words)));
  secure_zero(std::as_writable_bytes(std::span(state)));
  return digest;
}

std::array<std::byte, 32> sha256(View input) noexcept {
  return sha256(input, {});
}
std::array<std::byte, 48> sha384(View input) noexcept {
  return sha384(input, {});
}
std::array<std::byte, 64> sha512(View input) noexcept {
  return sha512(input, {});
}

std::array<std::byte, 32> sha256(View input, View second) noexcept {
  return sha2<32, U32>(input, second,
                       {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c,
                        0x1f83d9ab, 0x5be0cd19});
}

std::array<std::byte, 48> sha384(View input, View second) noexcept {
  return sha2<48, U64>(
      input, second,
      {0xcbbb9d5dc1059ed8, 0x629a292a367cd507, 0x9159015a3070dd17, 0x152fecd8f70e5939,
       0x67332667ffc00b31, 0x8eb44a8768581511, 0xdb0c2e0d64f98fa7, 0x47b5481dbefa4fa4});
}

std::array<std::byte, 64> sha512(View input, View second) noexcept {
  return sha2<64, U64>(
      input, second,
      {0x6a09e667f3bcc908, 0xbb67ae8584caa73b, 0x3c6ef372fe94f82b, 0xa54ff53a5f1d36f1,
       0x510e527fade682d1, 0x9b05688c2b3e6c1f, 0x1f83d9abfb41bd6b, 0x5be0cd19137e2179});
}

Result<Bytes> rc4_crypt(View key, View input) {
  if (key.empty() || key.size() > 256) {
    return Error{ErrorCode::UnsupportedEncryption, 0, "RC4 key must contain 1 to 256 bytes"};
  }
  std::byte s[256];
  for (unsigned i = 0; i < 256; ++i) {
    s[i] = static_cast<std::byte>(i);
  }
  unsigned j = 0;
  for (unsigned i = 0; i < 256; ++i) {
    j = (j + std::to_integer<unsigned>(s[i]) + std::to_integer<unsigned>(key[i % key.size()])) &
        255U;
    std::swap(s[i], s[j]);
  }
  Bytes output(input.begin(), input.end());
  unsigned i = 0;
  j = 0;
  for (auto& byte : output) {
    i = (i + 1) & 255U;
    j = (j + std::to_integer<unsigned>(s[i])) & 255U;
    std::swap(s[i], s[j]);
    byte ^= s[(std::to_integer<unsigned>(s[i]) + std::to_integer<unsigned>(s[j])) & 255U];
  }
  secure_zero(s);
  return output;
}

namespace {

// FIPS 197, section 4.2. Multiply each of the four bytes independently by {02}.
constexpr U32 xtime(U32 x) noexcept {
  return ((x & 0x7f7f7f7fU) << 1U) ^ (((x & 0x80808080U) >> 7U) * 0x1bU);
}

struct SBoxes {
  U32 forward[256]{};
  U32 inverse[256]{};
};

constexpr SBoxes make_sboxes() noexcept {
  // The nonzero field elements are powers of {03}. Complementary exponents
  // modulo 255 give multiplicative inverses. Map zero to zero before the affine map.
  U32 powers[256]{1};
  for (unsigned i = 1; i < 256; ++i) {
    powers[i] = powers[i - 1] ^ xtime(powers[i - 1]);
  }
  SBoxes tables;
  for (unsigned i = 0; i < 256; ++i) {
    const U32 x = i == 255 ? 0 : powers[i];
    const U32 y = i == 255 ? 0 : powers[255 - i];
    U32 value = y ^ 0x63U;
    for (unsigned shift = 1; shift <= 4; ++shift) {
      value ^= ((y << shift) | (y >> (8U - shift))) & 255U;
    }
    tables.forward[x] = value;
    tables.inverse[value] = x;
  }
  return tables;
}

constexpr auto kSBoxes = make_sboxes();

// Each state word is one column, row 0 in its most significant byte.
// Selecting each row from a different column folds ShiftRows into SubBytes.
U32 substitute(const U32* box, U32 a, U32 b, U32 c, U32 d) noexcept {
  return (box[a >> 24U] << 24U) | (box[(b >> 16U) & 255U] << 16U) | (box[(c >> 8U) & 255U] << 8U) |
         box[d & 255U];
}

U32 mix_column(U32 x) noexcept {
  const U32 adjacent = x ^ std::rotl(x, 8);
  const U32 all_rows = adjacent ^ std::rotl(adjacent, 16);
  return x ^ all_rows ^ xtime(adjacent);
}

U32 inverse_mix_column(U32 x) noexcept {
  // Multiplying by the square of the MixColumns matrix first gives M^3 = M^-1.
  return mix_column(x ^ xtime(xtime(x ^ std::rotl(x, 16))));
}

class Aes {
public:
  explicit Aes(View key) noexcept : rounds_(6U + static_cast<unsigned>(key.size() / 4)) {
    const unsigned nk = rounds_ - 6;
    for (unsigned i = 0; i < nk; ++i) {
      words_[i] = load_word<U32>(key.data() + i * 4);
    }
    U32 rcon = 0x01000000;
    for (unsigned i = nk; i < (rounds_ + 1) * 4; ++i) {
      U32 temp = words_[i - 1];
      if (i % nk == 0) {
        temp = std::rotl(temp, 8);
        temp = substitute(kSBoxes.forward, temp, temp, temp, temp) ^ rcon;
        rcon = xtime(rcon);
      } else if (nk == 8 && i % nk == 4) {
        temp = substitute(kSBoxes.forward, temp, temp, temp, temp);
      }
      words_[i] = words_[i - nk] ^ temp;
    }
  }

  ~Aes() { secure_zero(std::as_writable_bytes(std::span(words_))); }

  void transform(std::byte* block, bool decrypt) const noexcept {
    const U32* box = decrypt ? kSBoxes.inverse : kSBoxes.forward;
    const unsigned step = decrypt ? 3 : 1;
    U32 state[4], next[4];
    const U32* initial = words_ + (decrypt ? rounds_ * 4 : 0);
    for (unsigned i = 0; i < 4; ++i) {
      state[i] = load_word<U32>(block + i * 4) ^ initial[i];
    }
    for (unsigned round = 1; round <= rounds_; ++round) {
      const U32* key = words_ + (decrypt ? rounds_ - round : round) * 4;
      for (unsigned i = 0; i < 4; ++i) {
        const U32 value = substitute(box, state[i], state[(i + step) % 4], state[(i + 2) % 4],
                                     state[(i + 4 - step) % 4]);
        if (round == rounds_) {
          next[i] = value ^ key[i];
        } else if (decrypt) {
          next[i] = inverse_mix_column(value ^ key[i]);
        } else {
          next[i] = mix_column(value) ^ key[i];
        }
      }
      std::memcpy(state, next, sizeof(state));
    }
    for (unsigned i = 0; i < 4; ++i) {
      store_word(block + i * 4, state[i]);
    }
    secure_zero(std::as_writable_bytes(std::span(state)));
    secure_zero(std::as_writable_bytes(std::span(next)));
  }

private:
  unsigned rounds_;
  U32 words_[60];
};

enum class Mode { Cbc, CbcNoPad, Ecb };
enum class Operation { Encrypt, Decrypt };

bool remove_padding(Bytes& output) noexcept {
  // Scan the entire last block even when the claimed padding length is invalid.
  const volatile std::byte* end = output.data() + output.size();
  const auto padding = std::to_integer<U32>(end[-1]);
  U32 invalid = (padding - 1U) >> 4U;  // Valid exactly for 1..16.
  for (U32 i = 0; i < 16; ++i) {
    const U32 mask = 0U - ((i - padding) >> 31U);
    invalid |= mask & (std::to_integer<U32>(*(end - 1 - i)) ^ padding);
  }
  if (invalid != 0) {
    secure_zero(output);
    return false;
  }
  output.resize(output.size() - padding);
  return true;
}

Result<Bytes> aes(Mode mode, Operation operation, std::size_t key_size, View key, View iv,
                  View input) {
  if (key.size() != key_size || (mode != Mode::Ecb && iv.size() != 16)) {
    return Error{ErrorCode::UnsupportedEncryption, 0, "Invalid AES key or IV length"};
  }
  const bool decrypt = operation == Operation::Decrypt;
  const bool padded = mode == Mode::Cbc;
  if (((decrypt || !padded) && input.size() % 16 != 0) || (padded && decrypt && input.empty())) {
    return Error{ErrorCode::SyntaxError, 0, "Invalid AES block length"};
  }
  const std::size_t padding = padded && !decrypt ? 16 - input.size() % 16 : 0;
  Bytes output;
  if (input.size() > output.max_size() - padding) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "AES output too large"};
  }
  output.reserve(input.size() + padding);
  output.assign(input.begin(), input.end());
  output.insert(output.end(), padding, static_cast<std::byte>(padding));
  const Aes cipher(key);
  const std::byte* previous = iv.data();
  for (std::size_t offset = 0; offset < output.size(); offset += 16) {
    std::byte* block = output.data() + offset;
    if (decrypt) {
      cipher.transform(block, true);
    }
    if (mode != Mode::Ecb) {
      for (unsigned i = 0; i < 16; ++i) {
        block[i] ^= previous[i];
      }
      previous = decrypt ? input.data() + offset : block;
    }
    if (!decrypt) {
      cipher.transform(block, false);
    }
  }
  if (padded && decrypt && !remove_padding(output)) {
    return Error{ErrorCode::SyntaxError, 0, "Invalid AES padding"};
  }
  return output;
}

}  // namespace

Result<Bytes> aes_128_cbc_encrypt(View key, View iv, View plaintext) {
  return aes(Mode::Cbc, Operation::Encrypt, 16, key, iv, plaintext);
}

Result<Bytes> aes_128_cbc_decrypt(View key, View iv, View ciphertext) {
  return aes(Mode::Cbc, Operation::Decrypt, 16, key, iv, ciphertext);
}

Result<Bytes> aes_192_cbc_decrypt(View key, View iv, View ciphertext) {
  return aes(Mode::Cbc, Operation::Decrypt, 24, key, iv, ciphertext);
}

Result<Bytes> aes_256_cbc_encrypt(View key, View iv, View plaintext) {
  return aes(Mode::Cbc, Operation::Encrypt, 32, key, iv, plaintext);
}

Result<Bytes> aes_256_cbc_decrypt(View key, View iv, View ciphertext) {
  return aes(Mode::Cbc, Operation::Decrypt, 32, key, iv, ciphertext);
}

Result<Bytes> aes_128_cbc_encrypt_nopad(View key, View iv, View plaintext) {
  return aes(Mode::CbcNoPad, Operation::Encrypt, 16, key, iv, plaintext);
}

Result<Bytes> aes_256_cbc_encrypt_nopad(View key, View iv, View plaintext) {
  return aes(Mode::CbcNoPad, Operation::Encrypt, 32, key, iv, plaintext);
}

Result<Bytes> aes_256_cbc_decrypt_nopad(View key, View iv, View ciphertext) {
  return aes(Mode::CbcNoPad, Operation::Decrypt, 32, key, iv, ciphertext);
}

Result<Bytes> aes_256_ecb_encrypt(View key, View plaintext) {
  return aes(Mode::Ecb, Operation::Encrypt, 32, key, {}, plaintext);
}

Result<Bytes> aes_256_ecb_decrypt(View key, View ciphertext) {
  return aes(Mode::Ecb, Operation::Decrypt, 32, key, {}, ciphertext);
}

Bytes hmac(DigestAlgorithm algorithm, View key, View data) {
  // The two-part SHA APIs keep the padded key separate from potentially large inputs.
  const auto compute = [&]<std::size_t Block, std::size_t N>(
                           std::array<std::byte, N> (*hash)(View, View) noexcept) {
    Bytes result(N);
    std::array<std::byte, Block> pad{};
    if (key.size() > Block) {
      auto reduced = hash(key, {});
      std::ranges::copy(reduced, pad.begin());
      secure_zero(reduced);
    } else {
      std::ranges::copy(key, pad.begin());
    }
    for (auto& b : pad) {
      b ^= std::byte{0x36};
    }
    auto inner = hash(pad, data);
    for (auto& b : pad) {
      b ^= std::byte{0x36 ^ 0x5c};
    }
    auto outer = hash(pad, inner);
    std::ranges::copy(outer, result.begin());
    secure_zero(pad);
    secure_zero(inner);
    secure_zero(outer);
    return result;
  };
  switch (algorithm) {
    case DigestAlgorithm::Sha1:
      return compute.operator()<64, 20>(sha1);
    case DigestAlgorithm::Sha256:
      return compute.operator()<64, 32>(sha256);
    case DigestAlgorithm::Sha384:
      return compute.operator()<128, 48>(sha384);
    case DigestAlgorithm::Sha512:
      return compute.operator()<128, 64>(sha512);
  }
  return {};
}

bool constant_time_equal(View a, View b) noexcept {
  if (a.size() != b.size()) {
    return false;
  }
  const volatile std::byte* left = a.data();
  const volatile std::byte* right = b.data();
  std::byte difference{};
  for (std::size_t i = 0; i < a.size(); ++i) {
    difference |= left[i] ^ right[i];
  }
  return difference == std::byte{};
}

void secure_zero(std::span<std::byte> data) noexcept {
  volatile std::byte* ptr = data.data();
  for (std::size_t i = 0; i < data.size(); ++i) {
    ptr[i] = std::byte{};
  }
}

Result<void> RandomSource::fill(std::span<std::byte> output) {
  if (output.empty()) {
    return {};
  }
  if (seed_) {
    while (!output.empty()) {
      if (available_ == 0) {
        std::byte input[16];
        store_word(input, *seed_);
        store_word(input + 8, counter_++);
        buffer_ = sha256(input);
        available_ = buffer_.size();
      }
      const auto count = std::min(output.size(), available_);
      std::memcpy(output.data(), buffer_.data() + buffer_.size() - available_, count);
      available_ -= count;
      output = output.subspan(count);
    }
    return {};
  }
#ifdef _WIN32
  while (!output.empty()) {
    const auto count =
        static_cast<ULONG>(std::min<std::size_t>(output.size(), std::numeric_limits<ULONG>::max()));
    if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(output.data()), count,
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
      return Error{ErrorCode::IoError, 0, "BCryptGenRandom failed"};
    }
    output = output.subspan(count);
  }
#else
  int fd;
  do {
    fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
  } while (fd < 0 && errno == EINTR);
  if (fd < 0) {
    return Error{ErrorCode::IoError, 0, "Cannot open /dev/urandom"};
  }
  while (!output.empty()) {
    const auto count = ::read(fd, output.data(), std::min<std::size_t>(output.size(), 65536));
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count <= 0) {
      ::close(fd);
      return Error{ErrorCode::IoError, 0, "Cannot read /dev/urandom"};
    }
    output = output.subspan(static_cast<std::size_t>(count));
  }
  ::close(fd);
#endif
  return {};
}

Result<void> random_bytes(std::span<std::byte> output, std::optional<U64> deterministic_seed) {
  return RandomSource(deterministic_seed).fill(output);
}

}  // namespace vellum::crypto
