#pragma once

/**
 * @file vellum/content/encoding.hpp
 * @ingroup vellum_content
 * @brief Content-layer alias header re-exporting simple font encoding resolution.
 */

#include "vellum/doc/encoding.hpp"

namespace vellum::content {

using doc::EncodingTable;
using doc::glyph_name_to_utf8;
using doc::resolve_encoding;
using doc::SimpleEncoding;
using doc::standard_encoding;

}  // namespace vellum::content
