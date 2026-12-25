#pragma once

/**
 * @file vellum/doc/writer.hpp
 * @ingroup vellum_doc
 * @brief Full-rewrite, incremental, QDF, object-stream, and encrypted PDF writer.
 */

#include <cstddef>
#include <optional>
#include <vector>

#include "vellum/doc/document.hpp"

namespace vellum::doc {

namespace writer_detail {
struct Optimization;
}

enum class ObjectStreamMode {
  Disable,   // Classic xref table and individual indirect objects.
  Preserve,  // Retain compressed membership where possible.
  Generate,  // Pack eligible objects and use a cross-reference stream.
};

enum class StreamCompressionMode { Preserve, Compress, Uncompress };

struct WriteOptions {
  ObjectStreamMode object_streams = ObjectStreamMode::Preserve;
  StreamCompressionMode stream_compression = StreamCompressionMode::Preserve;
  bool qdf_mode = false;  // Pretty, sorted dictionaries and decoded streams.
  bool garbage_collect = true;
  bool renumber_objects = false;
  bool deterministic_id = false;
  int min_pdf_major = 0;
  int min_pdf_minor = 0;
  std::size_t max_objects_per_objstm = 100;
  /// Full writes preserve the original encryption unless explicitly changed.
  std::optional<EncryptOptions> encrypt{};
  bool decrypt = false;
  /// Full rewrite in Annex F order. Linearization always renumbers objects.
  bool linearize = false;
};

class Writer {
public:
  [[nodiscard]] static Result<std::vector<std::byte>> write(const Document& doc,
                                                            const WriteOptions& opts = {});

  /// Keep the original bytes, object numbers and primary xref style. Only edits
  /// are appended. Changes to encryption require a full write.
  /// Open the result to use the new revision as a subsequent base.
  [[nodiscard]] static Result<std::vector<std::byte>> write_incremental(
      const Document& doc, const WriteOptions& opts = {});

private:
  friend struct writer_detail::Optimization;
  friend class Linearizer;
  friend class SignatureSigner;
  class Revision;
};

}  // namespace vellum::doc
