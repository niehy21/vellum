#pragma once

/**
 * @file vellum/doc/attachments.hpp
 * @ingroup vellum_doc
 * @brief Document metadata (/Info and XMP), outline bookmarks, and embedded file attachments.
 */

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "vellum/doc/pages.hpp"

namespace vellum::doc {

/// Text fields in this API use UTF-8. Dates retain PDF date syntax.
struct DocumentMetadata {
  std::optional<std::string> title, author, subject, keywords, creator, producer;
  std::optional<std::string> creation_date, mod_date;
  std::optional<std::string> trapped;                       ///< /Info name: True, False or Unknown.
  std::optional<std::string> language;                      ///< /Catalog /Lang.
  std::vector<std::pair<std::string, std::string>> custom;  ///< Other /Info strings.
  bool create_xmp = false;  ///< Allow synchronization to create a missing XMP stream.
};

/// Prefer /Info and /Lang, falling back to XMP for missing fields.
[[nodiscard]] Result<DocumentMetadata> read_metadata(const Document& doc);
/// Replace the /Info text fields, /Trapped and /Lang, preserving private non-string
/// entries. By default, update standard properties in an existing XMP packet.
[[nodiscard]] Result<void> write_metadata(Document& doc, const DocumentMetadata& metadata,
                                          bool sync_xmp = true);

/// The original decoded XML bytes, or an empty string if no XMP is present.
[[nodiscard]] Result<std::string> read_xmp_metadata(const Document& doc);
[[nodiscard]] Result<void> write_xmp_metadata(Document& doc, std::string_view xml);

struct AttachmentInfo {
  std::string key;
  std::string filename;
  std::optional<std::string> mime_type;
  std::optional<std::string> description;
  // Decoded size, or zero if /Params /Size is missing and no codec is available.
  std::size_t size = 0;
  cos::CosRef filespec_ref{};
  cos::CosRef stream_ref{};
};

[[nodiscard]] Result<std::vector<AttachmentInfo>> list_attachments(const Document& doc);
[[nodiscard]] Result<std::vector<std::byte>> read_attachment(const Document& doc,
                                                             std::string_view key);
/// Adds a new attachment or replaces the attachment with the same key.
[[nodiscard]] Result<void> add_attachment(Document& doc, std::string key, std::string filename,
                                          std::span<const std::byte> data,
                                          std::string_view mime_type = {},
                                          std::string_view description = {});
[[nodiscard]] Result<bool> remove_attachment(Document& doc, std::string_view key);

struct OutlineItem {
  std::string title;
  std::optional<std::size_t> target_page;  // Zero-based for local destinations.
  std::vector<OutlineItem> children;
  std::optional<Destination> destination{};  // If present, target_page is destination->page.
};

[[nodiscard]] Result<std::vector<OutlineItem>> read_outlines(const Document& doc);

}  // namespace vellum::doc
