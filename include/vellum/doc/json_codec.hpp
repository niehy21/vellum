#pragma once

/**
 * @file vellum/doc/json_codec.hpp
 * @ingroup vellum_doc
 * @brief Vellum JSON v1 document export, patching, creation, and diagnostic report JSON formatting.
 */

#include <string>
#include <string_view>

#include "vellum/core/json.hpp"
#include "vellum/doc/document.hpp"

namespace vellum::doc {

/// Inline exposes decrypted, still filtered bytes. Decoded runs the filter chain.
enum class StreamDataMode { None, Inline, Decoded };

struct JsonExportOptions {
  StreamDataMode stream_data = StreamDataMode::None;
  bool include_objects = true;
  bool include_pages = true;
  bool include_attachments = true;
  bool include_outlines = true;
  int indent = 2;
};

[[nodiscard]] core::JsonValue encryption_info_json(const EncryptionInfo* info);

struct VerifyOptions;
struct CheckReport;
struct LinearizationReport;
struct PdfAReport;

/// Structured inspection reports, including per-object issues.
[[nodiscard]] core::JsonValue report_json(const CheckReport& report);
[[nodiscard]] core::JsonValue report_json(const LinearizationReport& report);
[[nodiscard]] core::JsonValue report_json(const PdfAReport& report);
[[nodiscard]] Result<std::string> signatures_json(const Document& doc);
[[nodiscard]] Result<std::string> signatures_json(const Document& doc,
                                                  const VerifyOptions& options);

/// Version 1 uses the inspector's COS notation. Object keys are "N G R".
[[nodiscard]] Result<std::string> export_document_json(const Document& doc,
                                                       const JsonExportOptions& opts = {});

/// Merge trailer fields and replace the specified indirect objects atomically.
/// A null object entry deletes it. A stream without data retains its existing bytes.
[[nodiscard]] Result<void> update_document_from_json(Document& doc, std::string_view json_text);

/// Build and validate a document from a trailer and object graph, including stream data.
[[nodiscard]] Result<Document> create_document_from_json(
    std::string_view json_text, ParseOptions options = {},
    codec::CodecRegistry codecs = codec::CodecRegistry::create_default());

}  // namespace vellum::doc
