#pragma once

#include <array>

#include "vellum/render/color.hpp"

namespace vellum::render::detail {

using Triple = std::array<double, 3>;

Triple lab_to_xyz(Triple lab, Triple white);
/// Scale factors to adapt a source white to D65 in Bradford cone space.
Result<Triple> bradford_to_d65(Triple white);
Result<RgbaColor> xyz_to_srgb(Triple xyz, Triple adaptation);

}  // namespace vellum::render::detail
