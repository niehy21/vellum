#pragma once

#include <filesystem>
#include <optional>
#include <string_view>
#include <vector>

#include "vellum/i18n/i18n.hpp"

namespace vellum::studio {

struct FileChoice {
  // An empty path means cancellation. A missing result requests an in-app path prompt.
  std::optional<std::filesystem::path> path;
  bool picker_confirms_overwrite = false;
};

[[nodiscard]] FileChoice file_dialog(const i18n::Translator& ui, bool save,
                                     std::string_view extension, std::string_view title_key = {},
                                     std::vector<std::filesystem::path>* multiple = nullptr);
[[nodiscard]] bool open_url(std::string_view uri);

}  // namespace vellum::studio
