#pragma once

#include <filesystem>
#include <string_view>
#include <vector>

#include "vellum/content/ocr.hpp"

namespace vellum::studio {

/// Render only image pages without selectable text. Send a PNG to a local
/// Tesseract-compatible executable on stdin and parse its TSV stdout. An empty
/// executable searches absolute PATH entries, never the working directory.
/// The caller can apply the results to a single undoable document snapshot.
[[nodiscard]] Result<std::vector<content::OcrPageResult>> recognize_scans(
    const doc::Document& pdf, const std::filesystem::path& executable, std::string_view languages);

}  // namespace vellum::studio
