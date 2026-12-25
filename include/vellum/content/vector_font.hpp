#pragma once

/**
 * @file vellum/content/vector_font.hpp
 * @ingroup vellum_content
 * @brief Type 1 and CFF Type 2 vector glyph outline representation and parser.
 */

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "vellum/content/geometry.hpp"
#include "vellum/core/result.hpp"

namespace vellum::content {

struct OutlineOp {
  enum class Kind { MoveTo, LineTo, QuadTo, CubicTo, Close };
  Kind kind;
  Point p{}, c1{}, c2{};
};

/// Closed, unhinted contours in the original font coordinate system.
struct VectorOutline {
  std::vector<OutlineOp> ops;
  void move_to(Point p) { ops.push_back({OutlineOp::Kind::MoveTo, p}); }
  void line_to(Point p) { ops.push_back({OutlineOp::Kind::LineTo, p}); }
  void quad_to(Point c, Point p) { ops.push_back({OutlineOp::Kind::QuadTo, p, c}); }
  void cubic_to(Point c1, Point c2, Point p) {
    ops.push_back({OutlineOp::Kind::CubicTo, p, c1, c2});
  }
  void close() { ops.push_back({OutlineOp::Kind::Close}); }
};

/// Immutable, self-contained font program. Names belong to the font, and
/// character codes select glyphs independently of PDF text extraction.
class VectorFont {
public:
  virtual ~VectorFont() = default;
  [[nodiscard]] static Result<std::shared_ptr<const VectorFont>> parse_type1(
      std::span<const std::byte> data, SecurityLimits limits = {}, std::size_t length1 = 0,
      std::size_t length2 = 0, std::size_t length3 = 0);
  [[nodiscard]] static Result<std::shared_ptr<const VectorFont>> parse_cff(
      std::span<const std::byte> data, SecurityLimits limits = {});

  [[nodiscard]] virtual Matrix3x2 font_matrix() const noexcept = 0;
  /// A CID-keyed CFF may add a per-dictionary transform.
  [[nodiscard]] virtual Matrix3x2 glyph_matrix(std::uint32_t) const noexcept {
    return font_matrix();
  }
  [[nodiscard]] virtual Rect bbox() const noexcept = 0;
  [[nodiscard]] virtual std::string_view builtin_encoding(std::uint8_t code) const noexcept = 0;
  [[nodiscard]] virtual std::optional<std::uint16_t> name_to_gid(
      std::string_view name) const noexcept = 0;
  [[nodiscard]] virtual std::uint16_t cid_to_gid(std::uint32_t cid) const noexcept {
    return cid <= 65535 ? static_cast<std::uint16_t>(cid) : 0;
  }
  [[nodiscard]] virtual Result<VectorOutline> glyph_outline(std::uint32_t gid) const = 0;

private:
  friend class FontReader;
  // A checked view into the decoded font stream, including SFNT sub-tables.
  [[nodiscard]] static Result<std::shared_ptr<const VectorFont>> parse_cff(
      std::shared_ptr<const std::vector<std::byte>> storage, std::span<const std::byte> table,
      SecurityLimits limits);
};

[[nodiscard]] std::string_view standard_glyph_name(std::uint8_t code) noexcept;

}  // namespace vellum::content
