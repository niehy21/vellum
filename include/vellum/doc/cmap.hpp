#pragma once

/**
 * @file vellum/doc/cmap.hpp
 * @ingroup vellum_doc
 * @brief PostScript CMap and /ToUnicode stream parser and bidirectional CID/Unicode mapper.
 */

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "vellum/core/result.hpp"

namespace vellum::doc {

struct CMapCode {
  std::uint32_t value = 0;
  std::size_t length = 0;
  bool valid = false;
};

struct CMapCodeSpace {
  std::uint32_t low;
  std::uint32_t high;
  std::size_t length;
};

/// A code's byte length participates in the lookup, so <41> and <0041> are distinct.
/// Copies share immutable parsed tables. A stream dictionary's resolved /UseCMap
/// can be supplied as the base, with local entries taking precedence.
class CMap {
public:
  [[nodiscard]] static Result<CMap> parse(std::span<const std::byte> program,
                                          ParseOptions opts = {},
                                          std::shared_ptr<const CMap> base = {},
                                          std::vector<Diagnostic>* diagnostics = nullptr);
  [[nodiscard]] static Result<CMap> parse(std::string_view program, ParseOptions opts = {},
                                          std::shared_ptr<const CMap> base = {},
                                          std::vector<Diagnostic>* diagnostics = nullptr);

  /// Identity-H/V have full CID mappings. Common CJK names supply code boundaries
  /// and writing mode, plus Unicode for UCS2 and UTF16 encodings. Collection-specific
  /// CID tables must come from a CMap program.
  [[nodiscard]] static Result<CMap> predefined(std::string_view name);

  [[nodiscard]] bool vertical_mode() const noexcept { return vertical_; }
  void set_vertical_mode(bool vertical) noexcept { vertical_ = vertical; }

  /// A malformed or incomplete code consumes at least one byte of nonempty input.
  [[nodiscard]] CMapCode read_code(std::string_view remaining) const noexcept;
  /// Inclusive byte ranges used to segment codes, including inherited ranges.
  [[nodiscard]] std::vector<CMapCodeSpace> code_spaces() const;
  [[nodiscard]] std::optional<std::uint32_t> lookup_cid(std::uint32_t code,
                                                        std::size_t length) const noexcept;
  /// UTF-8, or an empty string if no mapping exists.
  [[nodiscard]] std::string lookup_unicode(std::uint32_t code, std::size_t length) const;
  /// Invert the explicit single-scalar, two-byte /ToUnicode mappings of an
  /// Identity-H font. A local redefinition hides its inherited mapping.
  [[nodiscard]] std::map<std::uint32_t, std::uint16_t> identity_codes() const;

private:
  struct Data;
  class Parser;
  std::shared_ptr<const Data> data_;
  bool vertical_ = false;
};

}  // namespace vellum::doc
