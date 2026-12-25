#pragma once

#include <map>
#include <optional>
#include <string>
#include <string_view>

#include "vellum/doc/attachments.hpp"

namespace vellum::doc::detail {

// PDF/A validation compares /Info with the actual XMP properties, before fallback.
[[nodiscard]] Result<DocumentMetadata> read_info(const Document& doc);

struct XmpProperties {
  std::map<std::string_view, std::string> values;
  std::optional<std::string_view> get(std::string_view key) const;
  void fill_missing(DocumentMetadata& metadata) const;
};

[[nodiscard]] std::optional<XmpProperties> parse_xmp(std::string_view xml,
                                                     const SecurityLimits& limits);
[[nodiscard]] Result<std::string> sync_xmp_packet(std::string_view xml,
                                                  const DocumentMetadata& metadata,
                                                  const SecurityLimits& limits,
                                                  bool identify_pdfa2b = false);

}  // namespace vellum::doc::detail
