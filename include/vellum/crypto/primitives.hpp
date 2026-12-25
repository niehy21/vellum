#pragma once

/**
 * @file vellum/crypto/primitives.hpp
 * @ingroup vellum_crypto
 * @brief Pure C++20 cryptographic primitives: MD5, SHA-1/256/384/512, HMAC, PBKDF2, RC4, AES-CBC, CSPRNG, and secure_zero.
 */

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "vellum/core/result.hpp"

namespace vellum::crypto {

enum class DigestAlgorithm { Sha1, Sha256, Sha384, Sha512 };

/// RFC 2104. The caller owns and must erase the result when used as key material.
[[nodiscard]] std::vector<std::byte> hmac(DigestAlgorithm algorithm, std::span<const std::byte> key,
                                          std::span<const std::byte> data);

// MD5 and RC4 are provided for compatibility with legacy PDF security handlers.
[[nodiscard]] std::array<std::byte, 16> md5(std::span<const std::byte> input) noexcept;
/// Legacy PDF signatures only.
[[nodiscard]] std::array<std::byte, 20> sha1(std::span<const std::byte> input) noexcept;
[[nodiscard]] std::array<std::byte, 32> sha256(std::span<const std::byte> input) noexcept;
[[nodiscard]] std::array<std::byte, 48> sha384(std::span<const std::byte> input) noexcept;
[[nodiscard]] std::array<std::byte, 64> sha512(std::span<const std::byte> input) noexcept;

/// Hash the concatenation of two PDF byte ranges in constant auxiliary space.
[[nodiscard]] std::array<std::byte, 20> sha1(std::span<const std::byte> first,
                                             std::span<const std::byte> second) noexcept;
[[nodiscard]] std::array<std::byte, 32> sha256(std::span<const std::byte> first,
                                               std::span<const std::byte> second) noexcept;
[[nodiscard]] std::array<std::byte, 48> sha384(std::span<const std::byte> first,
                                               std::span<const std::byte> second) noexcept;
[[nodiscard]] std::array<std::byte, 64> sha512(std::span<const std::byte> first,
                                               std::span<const std::byte> second) noexcept;
[[nodiscard]] Result<std::vector<std::byte>> rc4_crypt(std::span<const std::byte> key,
                                                       std::span<const std::byte> input);

// CBC takes a separate 16-byte IV. The caller handles any IV prefix in the PDF.
// The default CBC operations append or validate and remove PKCS#7 padding.
[[nodiscard]] Result<std::vector<std::byte>> aes_128_cbc_encrypt(
    std::span<const std::byte> key, std::span<const std::byte> iv,
    std::span<const std::byte> plaintext);
[[nodiscard]] Result<std::vector<std::byte>> aes_128_cbc_decrypt(
    std::span<const std::byte> key, std::span<const std::byte> iv,
    std::span<const std::byte> ciphertext);
[[nodiscard]] Result<std::vector<std::byte>> aes_192_cbc_decrypt(
    std::span<const std::byte> key, std::span<const std::byte> iv,
    std::span<const std::byte> ciphertext);
[[nodiscard]] Result<std::vector<std::byte>> aes_256_cbc_encrypt(
    std::span<const std::byte> key, std::span<const std::byte> iv,
    std::span<const std::byte> plaintext);
[[nodiscard]] Result<std::vector<std::byte>> aes_256_cbc_decrypt(
    std::span<const std::byte> key, std::span<const std::byte> iv,
    std::span<const std::byte> ciphertext);

// Whole blocks only. Used for Algorithm 2.B, /UE and /OE, and /Perms, respectively.
[[nodiscard]] Result<std::vector<std::byte>> aes_128_cbc_encrypt_nopad(
    std::span<const std::byte> key, std::span<const std::byte> iv,
    std::span<const std::byte> plaintext);
[[nodiscard]] Result<std::vector<std::byte>> aes_256_cbc_encrypt_nopad(
    std::span<const std::byte> key, std::span<const std::byte> iv,
    std::span<const std::byte> plaintext);
[[nodiscard]] Result<std::vector<std::byte>> aes_256_cbc_decrypt_nopad(
    std::span<const std::byte> key, std::span<const std::byte> iv,
    std::span<const std::byte> ciphertext);
[[nodiscard]] Result<std::vector<std::byte>> aes_256_ecb_encrypt(
    std::span<const std::byte> key, std::span<const std::byte> plaintext);
[[nodiscard]] Result<std::vector<std::byte>> aes_256_ecb_decrypt(
    std::span<const std::byte> key, std::span<const std::byte> ciphertext);

/// Lengths are public. All bytes of equal-length inputs are compared.
[[nodiscard]] bool constant_time_equal(std::span<const std::byte> a,
                                       std::span<const std::byte> b) noexcept;
void secure_zero(std::span<std::byte> data) noexcept;

/// One source per write. A seed requests predictable bytes for tests ONLY.
class RandomSource {
public:
  explicit RandomSource(std::optional<std::uint64_t> deterministic_seed = {}) noexcept
      : seed_(deterministic_seed) {}

  [[nodiscard]] Result<void> fill(std::span<std::byte> output);

private:
  std::optional<std::uint64_t> seed_;
  std::uint64_t counter_ = 0;
  std::array<std::byte, 32> buffer_{};
  std::size_t available_ = 0;
};

/// Uses the operating system CSPRNG unless a test seed is supplied.
[[nodiscard]] Result<void> random_bytes(std::span<std::byte> output,
                                        std::optional<std::uint64_t> deterministic_seed = {});

}  // namespace vellum::crypto
