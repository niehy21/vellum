#pragma once

#include "vellum/render/display_list.hpp"

namespace vellum::render {

[[nodiscard]] Result<DrawImage> decode_image(detail::ResourceStore& cache,
                                             const cos::CosStream& image,
                                             const cos::CosDict* resources, RgbaColor fill);
[[nodiscard]] Result<DrawImage> decode_image(detail::ResourceStore& cache,
                                             const content::InlineImageData& image,
                                             const cos::CosDict* resources, RgbaColor fill);

}  // namespace vellum::render
