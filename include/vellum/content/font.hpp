#pragma once

/**
 * @file vellum/content/font.hpp
 * @ingroup vellum_content
 * @brief Unified PDF font decoder supporting Type 1, TrueType, Type 0/CID, CFF, and Type 3 fonts.
 */

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "vellum/content/cmap.hpp"
#include "vellum/content/geometry.hpp"
#include "vellum/content/truetype.hpp"
#include "vellum/content/vector_font.hpp"
#include "vellum/cos/object.hpp"

namespace vellum::doc {
class Document;
}

namespace vellum::content {

struct DecodedGlyph {
  std::uint32_t char_code = 0;
  std::uint32_t cid = 0;
  std::uint32_t gid = 0;
  std::string utf8;
  double width_em = 0;
  double vy_em = 0;             // Signed w1y advance in vertical writing mode.
  bool is_space = false;        // Only a single-byte code 32 receives PDF word spacing.
  std::size_t byte_length = 1;  // Original code length, including leading zero bytes.
};

struct FontMetrics {
  double ascent_em = 0.8;
  double descent_em = -0.2;
  double space_width_em = 0;
  bool vertical_mode = false;
  bool is_bold = false;
  bool is_italic = false;
  std::string base_font;
  Matrix3x2 font_matrix = Matrix3x2::scale(0.001, 0.001);
  std::shared_ptr<const TrueTypeFont> truetype;
  std::shared_ptr<const VectorFont> vector_font;
  bool is_serif = false;
  bool is_monospace = false;
};

/// An immutable, self-contained snapshot. The document may be released after parsing.
class PdfFont {
public:
  [[nodiscard]] static Result<PdfFont> parse(const doc::Document& document,
                                             const cos::CosDict& font);
  [[nodiscard]] const FontMetrics& metrics() const noexcept { return metrics_; }
  [[nodiscard]] bool is_type3() const noexcept { return type3_; }

  /// Missing character mappings yield U+FFFD. The convenience overload returns an
  /// empty vector on budget exhaustion. Use the checked form to propagate errors.
  [[nodiscard]] std::vector<DecodedGlyph> decode_string(std::string_view raw) const;
  [[nodiscard]] Result<std::vector<DecodedGlyph>> decode_string_checked(std::string_view raw) const;

  /// Explicit single-scalar /ToUnicode mappings available for Identity-H edits.
  [[nodiscard]] std::map<std::uint32_t, std::uint16_t> identity_codes() const {
    if (identity_h_ && to_unicode_) {
      return to_unicode_->identity_codes();
    }
    return {};
  }

  /// CIDFont position vector (v1x, v1y) from /W2 or the /DW2 default.
  [[nodiscard]] Point vertical_origin_em(std::uint32_t cid) const noexcept;
  /// Type 3 metric box before /FontMatrix. Preserving glyph space avoids
  /// bounding an already rotated or skewed rectangle a second time.
  [[nodiscard]] std::optional<Rect> type3_box(std::uint32_t code) const noexcept {
    if (code < type3_boxes_.size()) {
      return type3_boxes_[code];
    }
    return {};
  }

private:
  friend class FontReader;
  friend class FontCache;
  PdfFont() = default;

  struct WidthRange {
    std::uint32_t first;
    std::uint32_t last;
    double advance;
    Point origin;
  };
  using Widths = std::vector<WidthRange>;
  [[nodiscard]] static const WidthRange* find(const Widths&, std::uint32_t cid) noexcept;
  [[nodiscard]] double cid_width(std::uint32_t cid) const noexcept;
  [[nodiscard]] DecodedGlyph composite_glyph(CMapCode code) const;

  SecurityLimits limits_;
  std::size_t stream_bytes_ = 0;
  FontMetrics metrics_;
  std::vector<DecodedGlyph> simple_;
  std::vector<Rect> type3_boxes_;
  std::optional<CMap> encoding_;
  std::optional<CMap> to_unicode_;
  std::optional<std::vector<std::byte>> cid_to_gid_;
  bool identity_h_ = false;
  bool identity_gid_ = false;
  bool type3_ = false;
  Widths horizontal_;
  Widths vertical_;
  double default_width_ = 1;
  double default_vy_ = -1;
  double default_origin_y_ = 0.88;
};

/// For one unchanged document. Clear on revision changes. References are shared
/// across resource dictionaries. Direct fonts are scoped to their dictionary,
/// including in Forms. The budget charges decoded streams and PDF font tables.
class FontCache {
public:
  using Font = std::shared_ptr<const PdfFont>;
  explicit FontCache(const doc::Document& document, std::size_t budget = 128U * 1024U * 1024U)
      : document_(document), budget_(budget) {}

  [[nodiscard]] const doc::Document& document() const noexcept { return document_; }
  [[nodiscard]] std::size_t size() const noexcept { return indirect_.size() + direct_.size(); }
  [[nodiscard]] std::size_t bytes() const noexcept { return bytes_; }
  void clear() noexcept;

  [[nodiscard]] Result<Font> get(cos::CosRef ref);
  [[nodiscard]] Result<Font> get_object(const cos::CosObject& entry);
  [[nodiscard]] Result<Font> get(const cos::CosDict& resources, std::string_view key);

private:
  [[nodiscard]] bool admit(const PdfFont& font);

  const doc::Document& document_;
  std::size_t budget_;
  std::size_t bytes_ = 0;
  std::map<cos::CosRef, Font> indirect_;
  std::map<std::shared_ptr<const cos::CosDict>, Font> direct_;
};

}  // namespace vellum::content
