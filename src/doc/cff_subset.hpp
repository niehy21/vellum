#pragma once

#include "truetype_subset.hpp"

namespace vellum::doc::detail {

/// Convert a validated OpenType CFF1 face to a standalone CIDFontType0C
/// program, replacing source GIDs with sequential Adobe-Identity CIDs.
Result<void> subset_cff_font(const FontTables& tables, FontSubset& subset,
                             const SecurityLimits& limits);

}  // namespace vellum::doc::detail
