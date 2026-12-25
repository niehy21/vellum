#pragma once

/**
 * @file vellum/doc/document.hpp
 * @ingroup vellum_doc
 * @brief High-level PDF Document model with lazy object resolution, stream decoding, and mutation APIs.
 */

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "vellum/codec/codec.hpp"
#include "vellum/core/result.hpp"
#include "vellum/cos/parser.hpp"
#include "vellum/doc/security.hpp"
#include "vellum/doc/xref.hpp"

namespace vellum::doc {

/// Decode a PDF text string (UTF-16BE or UTF-8 with BOM, otherwise PDFDocEncoding).
[[nodiscard]] Result<std::string> decode_text_string(std::string_view bytes, std::size_t limit);

struct DocumentSummary {
  cos::PdfHeader header{};
  std::size_t startxref_offset = 0;
  std::size_t file_size = 0;
};

/// Lazy resolution updates per-document caches and diagnostics.
class Document {
public:
  /// Borrows data. Keep it alive and unchanged for the lifetime of the document and its copies.
  [[nodiscard]] static Result<Document> open(
      std::span<const std::byte> data, ParseOptions options = {},
      codec::CodecRegistry codecs = codec::CodecRegistry::create_default());
  /// Takes ownership of data. Copies share immutable input bytes, but track edits separately.
  [[nodiscard]] static Result<Document> open_copy(
      std::vector<std::byte> data, ParseOptions options = {},
      codec::CodecRegistry codecs = codec::CodecRegistry::create_default());
  /// A blank PDF 1.4 document. Allocate a catalog and set /Root before writing.
  [[nodiscard]] static Document create_empty(
      ParseOptions options = {},
      codec::CodecRegistry codecs = codec::CodecRegistry::create_default());

  [[nodiscard]] const DocumentSummary& summary() const noexcept { return summary_; }
  [[nodiscard]] std::span<const std::byte> original_bytes() const noexcept { return data_; }
  /// Retain the immutable bytes owned by open_copy. Empty for borrowed or new documents.
  [[nodiscard]] std::shared_ptr<const std::vector<std::byte>> shared_input() const noexcept {
    return backing_;
  }
  [[nodiscard]] const SecurityLimits& limits() const noexcept { return options_.limits; }
  [[nodiscard]] ParseMode parse_mode() const noexcept { return options_.mode; }
  [[nodiscard]] const std::vector<Diagnostic>& diagnostics() const noexcept { return diagnostics_; }
  void add_diagnostic(Diagnostic diagnostic) const {
    if (diagnostics_.size() < limits().max_container_elements) {
      diagnostics_.push_back(std::move(diagnostic));
    }
  }
  [[nodiscard]] const codec::CodecRegistry& codecs() const noexcept { return codecs_; }
  [[nodiscard]] const XRefTable& xref() const noexcept { return xref_; }
  [[nodiscard]] const cos::CosDict& trailer() const noexcept { return xref_.trailer; }
  [[nodiscard]] bool is_encrypted() const noexcept { return security_ != nullptr; }
  [[nodiscard]] const EncryptionInfo* encryption_info() const noexcept {
    return security_ ? &security_->info() : nullptr;
  }
  [[nodiscard]] std::vector<std::uint32_t> object_numbers() const;

  /// Allocates at or above /Size, past all existing entries. Returns the invalid
  /// reference {0, 0} and records a diagnostic if no number is available within limits.
  [[nodiscard]] cos::CosRef alloc_object(cos::CosObject value);
  [[nodiscard]] Result<void> replace_object(cos::CosRef ref, cos::CosObject value);
  [[nodiscard]] Result<void> delete_object(cos::CosRef ref);
  void set_trailer_entry(std::string key, cos::CosObject value);
  /// Replaces the entire stream. Decoded data supersedes any old /Filter and /DecodeParms.
  [[nodiscard]] Result<void> set_stream_data(cos::CosRef ref, cos::CosDict dict,
                                             std::vector<std::byte> data, bool is_encoded);

  /// Sorted union of new, replaced, and deleted object numbers since opening.
  [[nodiscard]] const std::set<std::uint32_t>& dirty_objects() const noexcept { return dirty_; }
  [[nodiscard]] const std::unordered_map<std::uint32_t, cos::CosObject>& modified_objects()
      const noexcept {
    return modified_;
  }
  [[nodiscard]] const std::set<std::uint32_t>& deleted_objects() const noexcept { return deleted_; }
  [[nodiscard]] bool trailer_dirty() const noexcept { return trailer_dirty_; }

  /// Sensitive removals must not be saved with old revisions or orphaned objects.
  void require_clean_rewrite() noexcept { clean_rewrite_required_ = true; }

  /// One lookup. Missing, free, and stale references yield the PDF null object.
  [[nodiscard]] Result<cos::CosObject> resolve_object(cos::CosRef ref) const;
  /// Follow references until a direct object is reached.
  [[nodiscard]] Result<cos::CosObject> dereference(const cos::CosObject& obj) const;
  /// Decrypted but still encoded. Borrows the input, stream, or document's decryption cache.
  [[nodiscard]] Result<std::span<const std::byte>> raw_stream_data(
      const cos::CosStream& stream) const;
  [[nodiscard]] Result<std::vector<std::byte>> decode_stream(
      const cos::CosStream& stream, codec::ImageInfo* image = nullptr) const;

private:
  friend class Checker;
  friend class ForeignObjectCopier;
  friend class JsonImporter;
  friend class Writer;
  class Resolver;
  using ObjectStream = std::vector<std::pair<std::uint32_t, cos::CosObject>>;

  Document(std::span<const std::byte> data, const ParseOptions& options,
           codec::CodecRegistry codecs)
      : data_(data), options_{options.mode, options.limits}, codecs_(std::move(codecs)) {}

  [[nodiscard]] Result<void> load_xref();
  [[nodiscard]] Result<void> authenticate(std::string_view password);
  [[nodiscard]] Result<std::vector<std::byte>> encode_stream(
      const cos::CosDict& dict, std::span<const std::byte> decoded) const;
  [[nodiscard]] Result<void> validate_object_stream(cos::CosRef ref) const;
  [[nodiscard]] const XRefEntry* live_entry(cos::CosRef ref) const noexcept;
  void mark_dirty(std::uint32_t number);

  std::shared_ptr<const std::vector<std::byte>> backing_;
  std::span<const std::byte> data_;
  DocumentSummary summary_{};
  ParseOptions options_{};
  codec::CodecRegistry codecs_;
  XRefTable xref_;
  std::shared_ptr<const StandardSecurityHandler> security_;
  std::optional<cos::CosRef> encrypt_ref_;
  cos::CosObject original_id_;
  // Keep the source cipher independent of subsequent edits to /Type or /Crypt.
  struct StreamSource {
    CipherMethod method;
    std::shared_ptr<const std::vector<std::byte>> decrypted{};
  };
  using StreamKey = std::tuple<cos::CosRef, std::size_t, std::size_t>;
  mutable std::map<StreamKey, StreamSource> stream_sources_;
  std::uint64_t next_object_number_ = 0;
  std::set<std::uint32_t> dirty_;
  std::unordered_map<std::uint32_t, cos::CosObject> modified_;
  std::set<std::uint32_t> deleted_;
  bool trailer_dirty_ = false;
  bool clean_rewrite_required_ = false;
  mutable std::vector<Diagnostic> diagnostics_;
  mutable std::unordered_map<std::uint32_t, cos::CosObject> objects_;
  mutable std::unordered_map<std::uint32_t, ObjectStream> object_streams_;
};

}  // namespace vellum::doc

namespace vellum {
namespace doc_model = doc;
}
