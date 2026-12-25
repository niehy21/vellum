#pragma once

#include <map>
#include <span>
#include <string_view>

#include "vellum/core/result.hpp"

namespace vellum::content {

using SfntTables = std::map<std::string_view, std::span<const std::byte>>;

/// Views into the input font, selecting one face of a collection.
Result<SfntTables> sfnt_directory(std::span<const std::byte> bytes, const SecurityLimits& limits,
                                  std::size_t face_index = 0);

}  // namespace vellum::content
