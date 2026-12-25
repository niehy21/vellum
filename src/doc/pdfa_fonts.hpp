#pragma once

#include <map>

#include "vellum/doc/pdfa.hpp"

namespace vellum::doc::detail {

// Keyed by immutable source dictionary identity so direct, inherited and
// indirect resources all use the same code assignments during the rewrite.
using FontReplacements = std::map<const cos::CosDict*, cos::CosObject>;

[[nodiscard]] Result<FontReplacements> archival_fonts(const Document& source, Document& draft,
                                                      std::vector<CheckIssue>& issues);

}  // namespace vellum::doc::detail
