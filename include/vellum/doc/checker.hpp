#pragma once

/**
 * @file vellum/doc/checker.hpp
 * @ingroup vellum_doc
 * @brief Structural PDF integrity validator checking XRef, page trees, streams, and object graphs.
 */

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "vellum/doc/document.hpp"

namespace vellum::doc {

struct CheckIssue {
  enum class Severity { Error, Warning };

  Severity severity = Severity::Error;
  ErrorCode code = ErrorCode::None;
  std::optional<cos::CosRef> ref;
  std::string message;
};

struct CheckStats {
  std::size_t object_count = 0;
  std::size_t stream_count = 0;
  std::size_t page_count = 0;
  bool used_recovery_scan = false;
  bool is_encrypted = false;
  bool is_linearized = false;
};

struct CheckReport {
  std::vector<CheckIssue> issues;
  CheckStats stats;

  /// Unsupported codecs, recovery and unused objects are non-fatal warnings.
  [[nodiscard]] bool ok() const noexcept;
};

class Checker {
public:
  /// Check the current document, including unsaved edits and all live objects.
  [[nodiscard]] static CheckReport check(const Document& doc);

private:
  class Validation;
};

}  // namespace vellum::doc
