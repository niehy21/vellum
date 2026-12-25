#pragma once

/**
 * @file vellum/render/color.hpp
 * @ingroup vellum_render
 * @brief PDF color spaces (Device, CIE, ICC v2/v4, Indexed, Separation, DeviceN) and Functions (Types 0, 2, 3, 4).
 */

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include "vellum/core/result.hpp"
#include "vellum/cos/object.hpp"

namespace vellum::doc {
class Document;
}

namespace vellum::render {

namespace detail {
class ResourceStore;
}

/// Straight (unpremultiplied) sRGB. Alpha defaults to opaque.
struct RgbaColor {
  float r = 0, g = 0, b = 0, a = 1;

  constexpr RgbaColor() = default;
  constexpr RgbaColor(float red, float green, float blue, float alpha = 1)
      : r(unit(red)), g(unit(green)), b(unit(blue)), a(unit(alpha)) {}
  [[nodiscard]] std::array<std::uint8_t, 4> to_u8() const noexcept;
  bool operator==(const RgbaColor&) const = default;

private:
  static constexpr float unit(float x) { return x > 0 ? (x < 1 ? x : 1) : 0; }
};

/// Parsed functions and color spaces own their data and may outlive the document.
class PdfFunction {
public:
  [[nodiscard]] static Result<PdfFunction> parse(const doc::Document& doc,
                                                 const cos::CosObject& object);
  /// Charge decoded function streams to a shared display list budget.
  [[nodiscard]] static Result<PdfFunction> parse(const doc::Document& doc,
                                                 const cos::CosObject& object,
                                                 std::size_t& bytes_left);
  [[nodiscard]] std::size_t inputs() const noexcept;
  [[nodiscard]] std::size_t outputs() const noexcept;
  [[nodiscard]] Result<std::vector<double>> evaluate(std::span<const double> values) const;
  [[nodiscard]] Result<std::vector<double>> evaluate(std::initializer_list<double> values) const {
    return evaluate(std::span<const double>(values));
  }

private:
  struct Data;
  explicit PdfFunction(std::shared_ptr<const Data> data) : data_(std::move(data)) {}
  std::shared_ptr<const Data> data_;
};

class PdfColorSpace {
public:
  PdfColorSpace() = default;  // DeviceGray
  [[nodiscard]] static Result<PdfColorSpace> resolve(const doc::Document& doc,
                                                     const cos::CosObject& object,
                                                     const cos::CosDict* resources = nullptr);
  [[nodiscard]] std::size_t components() const noexcept;
  [[nodiscard]] bool is_device_gray() const noexcept;
  [[nodiscard]] bool is_device_rgb() const noexcept;
  /// True for DeviceGray/RGB, canonical sRGB ICC, or an identical ICC fallback.
  [[nodiscard]] bool has_direct_samples() const noexcept;
  [[nodiscard]] bool is_indexed() const noexcept;
  // Colored patterns have zero components. For uncolored patterns convert()
  // and initial_color() operate on the underlying color space.
  [[nodiscard]] bool is_pattern() const noexcept;
  [[nodiscard]] std::vector<double> initial_color() const;
  [[nodiscard]] std::vector<double> default_decode(unsigned bits) const;
  [[nodiscard]] Result<RgbaColor> convert(std::span<const double> values) const;
  [[nodiscard]] Result<RgbaColor> convert(std::initializer_list<double> values) const {
    return convert(std::span<const double>(values));
  }

private:
  friend class detail::ResourceStore;
  struct Data;
  explicit PdfColorSpace(std::shared_ptr<const Data> data) : data_(std::move(data)) {}
  std::shared_ptr<const Data> data_;
};

}  // namespace vellum::render
