#pragma once

/**
 * @file vellum/doc/security.hpp
 * @ingroup vellum_doc
 * @brief PDF Standard Security Handler revisions R2-R6 (RC4-40/128, AES-128/256) authentication and encryption.
 */

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "vellum/core/result.hpp"
#include "vellum/cos/object.hpp"
#include "vellum/crypto/primitives.hpp"

namespace vellum::doc {

enum class CipherMethod { Identity, RC4, AESV2, AESV3 };

struct EncryptionInfo {
  int V = 0;
  int R = 0;
  int key_bits = 0;
  std::int32_t permissions = -4;
  bool encrypt_metadata = true;
  CipherMethod stream_method = CipherMethod::Identity;
  CipherMethod string_method = CipherMethod::Identity;
  CipherMethod embedded_file_method = CipherMethod::Identity;
  bool authenticated_as_owner = false;
};

struct EncryptOptions {
  // Supply password bytes in PDFDocEncoding for R2-R4 and UTF-8 for R5-R6.
  std::string user_password{};
  std::string owner_password{};  // Empty uses the user password.
  int key_bits = 256;
  bool use_aes = true;            // At 128 bits, choose AESV2 or RC4.
  std::optional<int> revision{};  // Explicit R2-R6 selects the corresponding key size.
  std::int32_t permissions = -4;
  bool encrypt_metadata = true;
  // Reproduces file keys, salts, and IVs. For tests only.
  std::optional<std::uint64_t> deterministic_seed{};
};

/// ISO 32000-2 Algorithm 2.B. The owner hash includes the full 48-byte /U entry.
[[nodiscard]] Result<std::array<std::byte, 32>> algorithm_2b(
    std::string_view password, std::span<const std::byte> salt,
    std::span<const std::byte> user_data = {});

/// One authenticated file key and its Standard encryption dictionary. The
/// caller owns the per-write random source and selects the applicable filter.
class StandardSecurityHandler {
public:
  [[nodiscard]] static Result<StandardSecurityHandler> authenticate(const cos::CosDict& dictionary,
                                                                    std::string_view first_id,
                                                                    std::string_view password);
  [[nodiscard]] static Result<StandardSecurityHandler> create(const EncryptOptions& options,
                                                              std::string_view first_id,
                                                              crypto::RandomSource& rng);

  StandardSecurityHandler(const StandardSecurityHandler&) = default;
  StandardSecurityHandler(StandardSecurityHandler&&) noexcept = default;
  StandardSecurityHandler& operator=(const StandardSecurityHandler&) = default;
  StandardSecurityHandler& operator=(StandardSecurityHandler&&) noexcept = default;
  ~StandardSecurityHandler();

  [[nodiscard]] const EncryptionInfo& info() const noexcept { return info_; }
  [[nodiscard]] const cos::CosDict& dictionary() const noexcept { return dictionary_; }
  [[nodiscard]] Result<CipherMethod> crypt_filter(std::string_view name) const;

  [[nodiscard]] Result<std::vector<std::byte>> decrypt(cos::CosRef ref, CipherMethod method,
                                                       std::span<const std::byte> data) const;
  [[nodiscard]] Result<std::vector<std::byte>> encrypt(cos::CosRef ref, CipherMethod method,
                                                       std::span<const std::byte> data,
                                                       crypto::RandomSource& rng) const;

private:
  StandardSecurityHandler() = default;
  [[nodiscard]] Result<void> read_parameters();
  [[nodiscard]] Result<std::vector<std::byte>> transform(cos::CosRef ref, CipherMethod method,
                                                         std::span<const std::byte> data,
                                                         crypto::RandomSource* encrypt_rng) const;

  EncryptionInfo info_;
  cos::CosDict dictionary_;
  std::array<std::byte, 32> key_{};
};

}  // namespace vellum::doc
