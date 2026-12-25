#pragma once

/**
 * @file vellum/doc/linearize.hpp
 * @ingroup vellum_doc
 * @brief Fast Web View (Linearized PDF) writer and structural hint-table validator.
 */

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

#include "vellum/doc/checker.hpp"
#include "vellum/doc/writer.hpp"

namespace vellum::doc {

struct LinearizationInfo {
  bool is_linearized = false;
  std::uint64_t file_length = 0;
  std::uint64_t hint_offset = 0;
  std::uint64_t hint_length = 0;
  std::uint32_t first_page_obj = 0;
  std::uint64_t first_page_end = 0;
  std::uint32_t page_count = 0;
  std::uint64_t main_xref_offset = 0;              // /T, which differs from /Prev for tables.
  std::optional<std::uint32_t> first_page_number;  // /P, zero-based, defaults to page 0.
};

struct LinearizationReport {
  LinearizationInfo info;
  std::vector<CheckIssue> issues;

  [[nodiscard]] bool valid() const noexcept;
};

class Linearizer {
public:
  /// Check the original byte layout, cross-reference sections, and primary hints.
  [[nodiscard]] static LinearizationReport inspect(const Document& doc);
  [[nodiscard]] static Result<std::vector<std::byte>> write_linearized(
      const Document& doc, const WriteOptions& opts = {});
};

}  // namespace vellum::doc
