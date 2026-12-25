#pragma once

/**
 * @file vellum/doc/xref.hpp
 * @ingroup vellum_doc
 * @brief Cross-reference table, cross-reference stream, and hybrid XRef representation.
 */

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "vellum/cos/object.hpp"

namespace vellum::doc {

enum class XRefEntryType : std::uint8_t {
  Free = 0,
  InUse = 1,
  Compressed = 2,
};

struct XRefEntry {
  XRefEntryType type = XRefEntryType::Free;
  std::uint64_t field1 = 0;  // Next free object, byte offset, or object stream number.
  std::uint32_t field2 = 0;  // Generation, or index in the object stream (generation zero).
};

struct XRefTable {
  std::unordered_map<std::uint32_t, XRefEntry> entries;
  cos::CosDict trailer;
  std::vector<std::size_t> xref_offsets;  // Newest revision first, including hybrid sections.
  bool used_recovery_scan = false;
  bool has_xref_streams = false;
};

}  // namespace vellum::doc
