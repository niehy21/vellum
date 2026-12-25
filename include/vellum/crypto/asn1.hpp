#pragma once

/**
 * @file vellum/crypto/asn1.hpp
 * @ingroup vellum_crypto
 * @brief Strict DER ASN.1 reader and writer for X.509, PKCS#8, PKCS#12, and CMS structures.
 */

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "vellum/core/result.hpp"

namespace vellum::crypto {

using DerBytes = std::vector<std::byte>;
using DerView = std::span<const std::byte>;

class DerReader;

/// Both spans borrow the input. encoded includes the original tag and length.
struct DerValue {
  std::uint8_t tag = 0;
  DerView value;
  DerView encoded;

  [[nodiscard]] DerReader reader() const;
  [[nodiscard]] Result<std::string> oid() const;
  /// UTF-8 for character strings, original ASCII for ASN.1 time values.
  [[nodiscard]] Result<std::string> text() const;

private:
  friend class DerReader;
  SecurityLimits limits_;
  std::size_t value_offset_ = 0;
};

/// Reads one low-tag-number DER value at a time. Constructed values are
/// validated through their full depth before being returned to the caller.
class DerReader {
public:
  explicit DerReader(DerView bytes, SecurityLimits limits = {}) : input_(bytes), limits_(limits) {}

  [[nodiscard]] bool empty() const noexcept { return input_.empty(); }
  [[nodiscard]] std::uint8_t peek_tag() const noexcept {
    return empty() ? 0 : std::to_integer<std::uint8_t>(input_.front());
  }
  [[nodiscard]] Result<DerValue> read();
  [[nodiscard]] Result<DerValue> read(std::uint8_t expected_tag);

private:
  friend struct DerValue;
  DerView input_;
  SecurityLimits limits_;
  std::size_t offset_ = 0;
  std::size_t elements_ = 0;
  bool validated_ = false;
};

[[nodiscard]] Result<std::string> decode_oid(DerView value, SecurityLimits limits = {});
[[nodiscard]] Result<DerBytes> decode_pem_block(std::string_view text,
                                                std::string_view expected_label,
                                                SecurityLimits limits = {});

/// Construct from already encoded children. der_set encodes a sorted SET OF.
[[nodiscard]] DerBytes der_tlv(std::uint8_t tag, DerView value);
[[nodiscard]] DerBytes der_sequence(std::initializer_list<DerView> children);
[[nodiscard]] DerBytes der_set(std::initializer_list<DerView> children);
[[nodiscard]] DerBytes der_integer(std::uint64_t value);
[[nodiscard]] DerBytes der_integer(DerView unsigned_big_endian);
/// Returns an empty vector for an invalid dotted OID or an overflowing arc.
[[nodiscard]] DerBytes der_oid(std::string_view dotted);
[[nodiscard]] DerBytes der_null();
[[nodiscard]] DerBytes der_bit_string(DerView octets);
[[nodiscard]] DerBytes der_octet_string(DerView octets);
[[nodiscard]] DerBytes der_context_explicit(std::uint8_t index, DerView encoded_child);
/// Supply only the value octets of the original type for IMPLICIT tagging.
[[nodiscard]] DerBytes der_context_implicit(std::uint8_t index, DerView value,
                                            bool constructed = true);

}  // namespace vellum::crypto
