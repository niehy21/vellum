#pragma once

/**
 * @file vellum/content/ocr.hpp
 * @ingroup vellum_content
 * @brief Invisible (3 Tr) Unicode OCR text-layer injector and Tesseract TSV parser.
 */

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "vellum/content/geometry.hpp"
#include "vellum/doc/document.hpp"

namespace vellum::content {

struct OcrWord {
  std::string text;        // UTF-8
  Rect bbox;               // Visual page points, top left origin after crop and rotation.
  double confidence = -1;  // 0..100, or -1 if not supplied.
};

struct OcrPageResult {
  std::size_t page_index = 0;
  std::vector<OcrWord> words;
};

/// Parse the TSV produced by Tesseract for one rendered page. Scale is in points per pixel.
[[nodiscard]] Result<OcrPageResult> parse_tesseract_tsv(std::string_view tsv,
                                                        std::size_t page_index = 0,
                                                        double scale = 1,
                                                        const SecurityLimits& limits = {});

/// Add invisible, selectable text without repainting or resampling the scan.
/// Words should be supplied in reading order. On error the document is unchanged.
[[nodiscard]] Result<void> inject_ocr_text_layer(doc::Document& doc, std::size_t page_index,
                                                 std::span<const OcrWord> words);

}  // namespace vellum::content
