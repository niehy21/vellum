#pragma once

#include "vellum/doc/pages.hpp"

namespace vellum::doc::detail {

[[nodiscard]] cos::CosObject box_object(PageBox box);
[[nodiscard]] Result<PageBox> read_box(const Document& doc, const cos::CosObject& value);

}  // namespace vellum::doc::detail
