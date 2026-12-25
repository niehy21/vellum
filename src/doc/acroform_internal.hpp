#pragma once

#include <set>

#include "vellum/doc/document.hpp"

namespace vellum::doc::detail {

struct SignatureField {
  std::string name;
  cos::CosObject value;
};

/// Preserve inherited /FT, /V and qualified names, including direct fields.
[[nodiscard]] Result<std::vector<SignatureField>> signature_fields(const Document& doc);

/// Prune redacted widgets from the form tree on a staged document.
[[nodiscard]] Result<void> detach_widgets(Document& doc, const std::set<cos::CosRef>& removed);

}  // namespace vellum::doc::detail
