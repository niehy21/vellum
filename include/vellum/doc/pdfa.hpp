#pragma once

/**
 * @file vellum/doc/pdfa.hpp
 * @ingroup vellum_doc
 * @brief PDF/A-1b and PDF/A-2b compliance checker and automated PDF/A-2b archival converter.
 */

#include <vector>

#include "vellum/doc/checker.hpp"

namespace vellum::doc {

enum class PdfALevel { PdfA_1b, PdfA_2b };
enum class PdfAProfile { PdfA1b, PdfA2b };

struct PdfAReport {
  PdfALevel level = PdfALevel::PdfA_1b;
  bool compliant = false;
  std::vector<CheckIssue> issues;
};

class PdfAChecker {
public:
  /// Structural checks plus the archival rules in Spec 17. Archival issues
  /// start with a stable [pdfa.*] rule name and retain the object reference.
  [[nodiscard]] static PdfAReport check(const Document& doc, PdfALevel level);
};

[[nodiscard]] inline PdfAReport check_pdfa(const Document& doc, PdfAProfile profile) {
  return PdfAChecker::check(
      doc, profile == PdfAProfile::PdfA2b ? PdfALevel::PdfA_2b : PdfALevel::PdfA_1b);
}

/// Fully rewrite and reopen the document as an unencrypted PDF 1.7, then run
/// the structural and PDF/A-2b checks. Only a compliant result replaces doc.
/// Save doc.original_bytes() for the exact checked file. Non-repairable
/// findings are returned in issues. Input and resource errors fail the operation.
[[nodiscard]] Result<PdfAReport> convert_to_pdfa2b(Document& doc);

}  // namespace vellum::doc
