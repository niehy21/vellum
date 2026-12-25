#pragma once

/**
 * @file vellum/doc/optimizer.hpp
 * @ingroup vellum_doc
 * @brief PDF optimizer with image area-downsampling, JPEG/Flate re-encoding, stream deduplication, and GC.
 */

#include <cstddef>
#include <vector>

#include "vellum/doc/document.hpp"

namespace vellum::doc {

struct OptimizeOptions {
  /// Cap effective image resolution at its largest placement. Zero disables resizing.
  int max_image_dpi = 150;
  /// Allow lossy re-encoding of eligible 8-bit DeviceGray and DeviceRGB images.
  bool jpeg = false;
  int jpeg_quality = 85;  ///< 50 through 95 inclusive.
  bool deduplicate = true;
  /// Stripping private data always collects orphans, even when this is false.
  bool garbage_collect = true;
  bool object_streams = true;
  bool strip_metadata = false;
  bool strip_thumbnails = false;
  bool strip_piece_info = false;
};

struct OptimizeStats {
  std::size_t before_bytes = 0;
  std::size_t after_bytes = 0;
  /// Image counters report work performed after folding identical source images.
  std::size_t images_downsampled = 0;
  std::size_t images_reencoded = 0;
  std::size_t streams_deduplicated = 0;
  std::size_t objects_removed = 0;  ///< Excludes obsolete xref and object stream containers.

  [[nodiscard]] double savings_percent() const noexcept {
    return before_bytes ? 100.0 * (1.0 - static_cast<double>(after_bytes) /
                                             static_cast<double>(before_bytes))
                        : 0.0;
  }
};

struct OptimizeResult {
  std::vector<std::byte> bytes;
  OptimizeStats stats;
};

/// Return a full PDF rewrite without modifying the input. Preserves encryption.
/// As with any full rewrite, existing digital signatures will no longer verify.
[[nodiscard]] Result<OptimizeResult> optimize_document(const Document& doc,
                                                       const OptimizeOptions& options = {});

}  // namespace vellum::doc
