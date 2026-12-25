#pragma once

/**
 * @file vellum/convert/convert.hpp
 * @ingroup vellum_convert
 * @brief Bidirectional format conversions: Images/Markdown/HTML to PDF and PDF to HTML/DOCX/XLSX.
 */

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "vellum/doc/document.hpp"

namespace vellum::convert {

/// Distances are PDF points (1/72 inch). Fit centers and scales proportionally
/// inside the margins. Native pages have one point per pixel, with no border.
struct ImageOptions {
  bool fit_to_page = true;
  double page_width = 595.28;
  double page_height = 841.89;
  double margin = 36;
  SecurityLimits limits{};
};

/// One input buffer per page, in reading order. PNG and JPEG may be mixed.
[[nodiscard]] Result<doc::Document> images_to_pdf(std::span<const std::vector<std::byte>> images,
                                                  const ImageOptions& options = {});

struct TextOptions {
  double page_width = 595.28;
  double page_height = 841.89;
  double margin = 54;
  double font_size = 11;
  SecurityLimits limits{};
};

/// UTF-8 input. Embeddable system fonts are selected by style and coverage.
/// Fails with NotFound if a required character cannot be drawn losslessly.
[[nodiscard]] Result<doc::Document> markdown_to_pdf(std::string_view markdown,
                                                    const TextOptions& options = {});
/// Clean semantic HTML. Does not execute scripts, load URLs or evaluate CSS.
[[nodiscard]] Result<doc::Document> html_to_pdf(std::string_view html,
                                                const TextOptions& options = {});

[[nodiscard]] Result<std::string> export_pdf_to_html(const doc::Document& document);
[[nodiscard]] Result<std::vector<std::byte>> export_pdf_to_docx(const doc::Document& document);
[[nodiscard]] Result<std::vector<std::byte>> export_pdf_to_xlsx(const doc::Document& document);

}  // namespace vellum::convert
