#pragma once

#include <memory>
#include <span>

#include "vellum/render/color.hpp"

namespace vellum::render::detail {

/// Immutable device-to-sRGB transform. Curves and CLUTs reference the owned
/// decoded stream so shared tags never multiply the profile's byte cost.
class IccProfile {
public:
  static Result<IccProfile> parse(const doc::Document& doc, const cos::CosStream& stream,
                                  std::size_t channels);
  [[nodiscard]] std::size_t bytes() const noexcept;
  [[nodiscard]] bool is_srgb() const noexcept;
  [[nodiscard]] bool is_lab() const noexcept;
  [[nodiscard]] Result<RgbaColor> convert(std::span<const double> components) const;

private:
  struct Data;
  explicit IccProfile(std::shared_ptr<const Data> data) : data_(std::move(data)) {}
  std::shared_ptr<const Data> data_;
};

}  // namespace vellum::render::detail
