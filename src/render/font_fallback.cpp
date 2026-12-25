#include "font_fallback.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "../content/sfnt_directory.hpp"
#include "../core/font_name.hpp"
#include "../doc/utf8.hpp"
#include "vellum/content/standard14.hpp"
#include "vellum/doc/font_embed.hpp"

namespace vellum::render::detail {
namespace {

using core::normalized_font_name;
using Font = SubstituteFont;
using Info = doc::SystemFontInfo;

constexpr std::string_view sans[] = {"arial",   "helvetica",  "liberationsans", "nimbussans",
                                     "segoeui", "dejavusans", "notosans"};
constexpr std::string_view serif[] = {"timesnewroman", "times",       "liberationserif",
                                      "georgia",       "dejavuserif", "notoserif"};
constexpr std::string_view mono[] = {"couriernew", "courier", "liberationmono", "consolas",
                                     "dejavusansmono"};
constexpr std::string_view symbols[] = {"symbol", "segoeuisymbol", "wingdings", "dejavusans"};

Font load(const Info& info) {
  // Only paths obtained from discovery are opened. A PDF name is never a path.
  std::ifstream file(info.file_path, std::ios::binary | std::ios::ate);
  const auto size = static_cast<std::streamoff>(file.tellg());
  const SecurityLimits limits;
  if (size <= 0 || std::cmp_greater(size, limits.max_decompressed_bytes) ||
      !std::in_range<std::streamsize>(size)) {
    return {};
  }
  std::vector<std::byte> bytes(static_cast<std::size_t>(size));
  if (!file.seekg(0) ||
      !file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size))) {
    return {};
  }
  auto parsed = content::TrueTypeFont::parse(bytes, limits, info.face_index);
  auto tables = content::sfnt_directory(bytes, limits, info.face_index);
  if (!parsed || !tables) {
    return {};
  }
  Font font;
  if (const auto it = tables.value().find("CFF "); it != tables.value().end()) {
    auto outlines = content::VectorFont::parse_cff(it->second, limits);
    if (!outlines) {
      return {};
    }
    font.cff = std::move(outlines).value();
  }
  font.sfnt = std::make_shared<content::TrueTypeFont>(std::move(parsed).value());
  return font;
}

struct Face {
  explicit Face(const Info& source) : info(source) {}
  const Info& info;
  mutable std::mutex mutex;
  mutable std::optional<Font> cached;

  Font get() const {
    std::lock_guard lock(mutex);
    if (!cached) {
      cached = load(info);  // Cache failures too, including files removed since discovery.
    }
    return *cached;
  }
};

class Catalog {
public:
  Catalog() {
    for (const auto& info : fonts_) {
      const auto key = std::pair{info.file_path, info.face_index};
      const auto& face = faces_.try_emplace(key, info).first->second;
      index(info.family, face);
      index(info.display_name, face);
      index(info.postscript_name, face);
    }
    // Localized and typographic family aliases are less specific. For
    // instance Arial Black also advertises "Arial", just like Arial Bold.
    for (const auto& [key, face] : faces_) {
      for (const auto& name : face.info.localized_names) {
        index(name, face);
      }
    }
  }

  Font match(std::string_view key, bool bold, bool italic) const {
    const auto it = names_.find(key);
    if (it == names_.end()) {
      return {};
    }
    // A missing slant can be synthesized, so prefer the requested weight.
    for (int score = 0; score < 4; ++score) {
      for (const auto* face : it->second) {
        const auto& info = face->info;
        if (2 * (bold != info.is_bold) + (italic != info.is_italic) == score) {
          if (auto font = face->get()) {
            return font;
          }
        }
      }
    }
    return {};
  }

private:
  void index(std::string_view name, const Face& face) {
    if (!name.empty()) {
      auto& matches = names_[normalized_font_name(name)];
      if (std::ranges::find(matches, &face) == matches.end()) {
        matches.push_back(&face);
      }
    }
  }

  const std::vector<Info> fonts_ = doc::discover_system_fonts();
  std::map<std::pair<std::filesystem::path, std::uint32_t>, Face> faces_;
  std::map<std::string, std::vector<const Face*>, std::less<>> names_;
};

const Catalog& catalog() {
  static const Catalog fonts;
  return fonts;
}

std::optional<std::uint32_t> scalar(std::string_view text) {
  // A ligature still occupies exactly one PDF glyph slot.
  if (text.size() > 1 && text.size() <= 3) {
    constexpr std::string_view ligatures[] = {"ff", "fi", "fl", "ffi", "ffl", "ſt", "st"};
    for (std::uint32_t i = 0; i < std::size(ligatures); ++i) {
      if (text == ligatures[i]) {
        return 0xfb00 + i;
      }
    }
  }
  auto cp = doc::detail::next_scalar(text);
  if (!cp || !text.empty()) {
    return {};
  }
  return cp.value();
}

}  // namespace

FontFallback::FontFallback(const content::FontMetrics& metrics)
    : bold_(metrics.is_bold), italic_(metrics.is_italic) {
  const auto& fonts = catalog();
  const auto first = [&](const auto& families) -> Font {
    for (auto family : families) {
      if (auto font = fonts.match(family, bold_, italic_)) {
        return font;
      }
    }
    return {};
  };
  if (const auto* standard = content::standard14_metrics(metrics.base_font)) {
    symbol_ = standard->name == "Symbol";
    if (symbol_ || standard->name == "ZapfDingbats") {
      primary_ = first(symbols);
      return;
    }
  } else {
    const auto normalized = normalized_font_name(metrics.base_font);
    std::string_view name = normalized;
    primary_ = fonts.match(name, bold_, italic_);
    if (!primary_) {
      for (std::string_view suffix : {"mt", "oblique", "italic", "bold", "regular", "ps"}) {
        if (name.ends_with(suffix)) {
          name.remove_suffix(suffix.size());
        }
      }
      primary_ = fonts.match(name, bold_, italic_);
    }
    if (primary_) {
      return;
    }
    if (name.starts_with("stsong") || name.starts_with("fangsong") || name.starts_with("simsun") ||
        name.starts_with("kaiti") || name.starts_with("simhei") || name.starts_with("msmincho") ||
        name.starts_with("msgothic") || name.starts_with("yugothic") ||
        name.starts_with("microsoftyahei") || name.starts_with("pingfang") ||
        name.starts_with("notosanscjk")) {
      primary_ = first(core::cjk_families);
      return;
    }
  }
  primary_ = metrics.is_monospace ? first(mono) : metrics.is_serif ? first(serif) : first(sans);
}

SubstituteGlyph FontFallback::glyph(const content::DecodedGlyph& code) const {
  const auto cp = scalar(code.utf8);
  if (!cp) {
    return {};
  }
  if (primary_) {
    if (auto gid = primary_.sfnt->unicode_to_gid(*cp)) {
      return {primary_.sfnt, gid, primary_.cff};
    }
    // Windows Symbol encodes its original byte repertoire on the F000 page.
    if (symbol_ && code.char_code <= 255) {
      if (auto gid = primary_.sfnt->unicode_to_gid(0xf000 + code.char_code)) {
        return {primary_.sfnt, gid, primary_.cff};
      }
    }
  }
  const auto find = [&](const auto& families) -> SubstituteGlyph {
    for (auto family : families) {
      auto face = catalog().match(family, bold_, italic_);
      if (face && face.sfnt != primary_.sfnt) {
        if (auto gid = face.sfnt->unicode_to_gid(*cp)) {
          return {std::move(face.sfnt), gid, std::move(face.cff)};
        }
      }
    }
    return {};
  };
  if ((*cp >= 0x2e80 && *cp <= 0xd7ff) || (*cp >= 0xf900 && *cp <= 0xfaff) ||
      (*cp >= 0xff00 && *cp <= 0xffef) || (*cp >= 0x20000 && *cp <= 0x323af)) {
    if (auto result = find(core::cjk_families); result.font) {
      return result;
    }
  }
  if (auto result = find(symbols); result.font) {
    return result;
  }
  return find(sans);
}

}  // namespace vellum::render::detail
