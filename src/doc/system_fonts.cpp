#include <algorithm>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <tuple>
#include <utility>

#include "../core/font_name.hpp"
#include "../core/sfnt_cmap.hpp"
#include "truetype_subset.hpp"
#include "utf8.hpp"
#include "vellum/doc/document.hpp"

namespace vellum::doc {
namespace {

namespace fs = std::filesystem;
using core::sfnt::Bytes;
using core::sfnt::u16;
using core::sfnt::u32;
using detail::FontBytes;
using detail::SfntFace;

Error invalid(std::string message) {
  return {ErrorCode::InvalidHeader, 0, std::move(message)};
}

Result<void> read_names(Bytes names, SystemFontInfo& info) {
  if (names.size() < 6 || u16(names, 0) > 1 || u16(names, 2) > (names.size() - 6) / 12) {
    return invalid("Invalid OpenType name table");
  }
  const std::size_t count = u16(names, 2), storage = u16(names, 4);
  if (storage < 6 + count * 12 || storage > names.size()) {
    return invalid("Invalid OpenType name storage");
  }
  // Prefer the English full name for a stable label and keep localized
  // names alongside it so the picker can match both 微软雅黑 and YaHei.
  std::map<unsigned, std::pair<int, std::string>> best;
  std::set<std::string> aliases;
  for (std::size_t i = 0; i < count; ++i) {
    const auto record = names.subspan(6 + 12 * i, 12);
    const auto platform = u16(record, 0), encoding = u16(record, 2);
    const auto lang = u16(record, 4), id = u16(record, 6);
    const std::size_t length = u16(record, 8), start = storage + u16(record, 10);
    if (start > names.size() || length > names.size() - start) {
      return invalid("OpenType name exceeds string storage");
    }
    if (!length || length > 1024 || (id != 1 && id != 2 && id != 4 && id != 6 && id != 16)) {
      continue;
    }
    const bool unicode = platform == 0 || (platform == 3 && (encoding <= 1 || encoding == 10));
    if (!unicode && !(platform == 1 && encoding == 0)) {
      continue;
    }
    std::string value(reinterpret_cast<const char*>(names.data() + start), length);
    if (unicode) {
      auto utf8 = decode_text_string("\xfe\xff" + value, 2048);
      if (!utf8)
        continue;
      value = std::move(utf8.value());
    } else if (std::ranges::any_of(value, [](unsigned char c) { return c >= 128; })) {
      continue;  // Only the ASCII subset of legacy Mac names.
    }
    if (std::ranges::any_of(value, [](unsigned char c) { return c < 32 || c == 127; }))
      continue;
    const int score = unicode ? (lang == 0x409 ? 4 : platform == 3 ? 3 : 2) : 1;
    if (score > best[id].first)
      best[id] = {score, value};
    if ((id == 1 || id == 4 || id == 16) && aliases.size() < 128)
      aliases.insert(std::move(value));
  }
  info.family = best[1].second.empty() ? best[16].second : best[1].second;
  info.subfamily = best[2].second;
  info.display_name = best[4].second;
  info.postscript_name = best[6].second;
  if (info.display_name.empty()) {
    info.display_name = info.family;
    if (!info.subfamily.empty() && info.subfamily != "Regular")
      info.display_name += " " + info.subfamily;
  }
  aliases.erase(info.display_name);
  aliases.erase(info.family);
  info.localized_names.assign(aliases.begin(), aliases.end());
  return {};
}

struct Table {
  std::size_t offset = 0;
  std::size_t length = 0;
};

class FontFile {
public:
  explicit FontFile(const fs::path& path) : stream_(path, std::ios::binary | std::ios::ate) {}

  Result<std::vector<std::size_t>> faces(const SecurityLimits& limits) {
    const auto size = static_cast<std::streamoff>(stream_.tellg());
    if (size < 0)
      return Error{ErrorCode::IoError, 0, "Cannot open OpenType font"};
    if (std::cmp_greater(size, limits.max_decompressed_bytes) ||
        !std::in_range<std::uint32_t>(size) || !std::in_range<std::streamsize>(size)) {
      return Error{ErrorCode::DecompressionLimitExceeded, 0, "OpenType file exceeds byte limit"};
    }
    size_ = static_cast<std::size_t>(size);
    auto header = read(0, 12);
    if (!header)
      return header.error();
    if (u32(header.value(), 0) != 0x74746366)  // standalone, not 'ttcf'
      return std::vector<std::size_t>{0};
    const auto version = u32(header.value(), 4), count = u32(header.value(), 8);
    if ((version != 0x10000 && version != 0x20000) || !count ||
        count > limits.max_container_elements || count > 1024) {
      return invalid("Invalid OpenType collection header or face count");
    }
    auto offsets = read(12, count * 4);
    if (!offsets)
      return offsets.error();
    std::vector<std::size_t> faces;
    for (std::size_t i = 0; i < count; ++i) faces.push_back(u32(offsets.value(), i * 4));
    return faces;
  }

  // TTC records are absolute file offsets. Discovery reads only small
  // metadata tables, even for multi-face collections sharing large outlines.
  Result<SfntFace> face(std::size_t base, const SecurityLimits& limits, bool metadata) {
    auto header = read(base, 12);
    if (!header)
      return header.error();
    const auto scaler = u32(header.value(), 0);
    const auto count = u16(header.value(), 4);
    if ((scaler != 0x10000 && scaler != 0x74727565 && scaler != 0x4f54544f) || !count ||
        count > 4095 || count > limits.max_container_elements) {
      return invalid("Invalid or unsupported OpenType face");
    }
    auto directory = read(base + 12, 16U * count);
    if (!directory)
      return directory.error();
    std::map<std::string_view, Table> records;
    // Different faces may share tables in a collection, but two records
    // within this face must not overlap each other or the directory.
    std::vector<std::pair<std::size_t, std::size_t>> extents{{base, base + 12 + count * 16U}};
    for (std::size_t i = 0; i < count; ++i) {
      const auto record = Bytes(directory.value()).subspan(i * 16, 16);
      const std::string_view tag(reinterpret_cast<const char*>(record.data()), 4);
      const Table table{u32(record, 8), u32(record, 12)};
      if (table.offset > size_ || table.length > size_ - table.offset ||
          !records.emplace(tag, table).second) {
        return invalid("Invalid or duplicate OpenType table");
      }
      if (table.length)
        extents.emplace_back(table.offset, table.offset + table.length);
    }
    std::ranges::sort(extents);
    for (std::size_t i = 1; i < extents.size(); ++i) {
      if (extents[i - 1].second > extents[i].first)
        return invalid("Overlapping OpenType tables");
    }
    // Select the outline format per face, including mixed collections.
    const bool cff = records.contains("CFF ");
    const bool outlines =
        cff ? records["CFF "].length >= 4 : records.contains("glyf") && records["loca"].length >= 4;
    if (records["head"].length < 54 || records["hhea"].length < 36 || records["maxp"].length < 6 ||
        records["hmtx"].length < 4 || records["cmap"].length < 12 || !outlines ||
        (records.contains("OS/2") && records["OS/2"].length < 78) ||
        (records.contains("post") && records["post"].length < 32) ||
        records["name"].length > 1'048'576 || records["hmtx"].length > 262144 ||
        records["loca"].length > 262144 || records["cmap"].length > 16 * 1024 * 1024) {
      return invalid("Missing or invalid OpenType outline or metrics table");
    }
    // Keep hint programs and their dependencies together. A large table
    // cannot be dropped in isolation while retaining glyph instructions.
    if (records["cvt "].length > 131072 || records["cvt "].length % 2 ||
        records["fpgm"].length > 65535 || records["prep"].length > 65535)
      return invalid("Invalid or oversized OpenType hint tables");

    SfntFace result;
    auto& tables = result.tables;
    // Keys in the returned map refer to literals, never the directory buffer.
    for (const auto tag : {"head", "hhea", "maxp", "OS/2", "name", "post", "cmap", "glyf", "loca",
                           "hmtx", "cvt ", "fpgm", "prep", "CFF "}) {
      const auto [offset, length] = records[tag];
      const std::string_view key(tag);
      if (!length)
        continue;
      std::size_t bytes = length;
      if (key == "head")
        bytes = 54;
      else if (key == "hhea")
        bytes = 36;
      else if (key == "maxp" || key == "post")
        bytes = std::min<std::size_t>(length, 32);
      else if (key == "OS/2")
        bytes = std::min<std::size_t>(length, 100);
      else if (metadata && key != "name" && key != "cmap")
        continue;
      auto data = read(offset, bytes);
      if (!data)
        return data.error();
      tables[key] = std::move(data.value());
    }

    const Bytes head = tables["head"], os2 = tables["OS/2"];
    const auto units = u16(head, 18), format = u16(head, 50);
    const std::size_t glyphs = u16(tables["maxp"], 4), metrics = u16(tables["hhea"], 34);
    if (u32(head, 12) != 0x5F0F3CF5 || units < 16 || units > 16384 || format > 1 || !metrics ||
        metrics > glyphs || glyphs > limits.max_container_elements ||
        records["hmtx"].length < 2 * (glyphs + metrics) ||
        (!cff && records["loca"].length < (glyphs + 1) * (format ? 4 : 2))) {
      return invalid("Invalid OpenType metrics or glyph offsets");
    }
    if (metadata) {
      auto maps = core::sfnt::cmaps(tables["cmap"], limits);
      if (!maps || (maps.value().full.data.empty() && maps.value().bmp.data.empty()))
        return invalid("OpenType font has no supported character map");
    }

    auto& info = result.info;
    info.is_bold = (u16(head, 44) & 1) != 0;
    info.is_italic = (u16(head, 44) & 2) != 0;
    if (!os2.empty()) {
      const auto version = u16(os2, 0);
      const std::size_t min_size = version == 0 ? 78 : version == 1 ? 86 : version <= 4 ? 96 : 100;
      if (os2.size() < min_size)
        return invalid("Truncated OpenType OS/2 table");
      const auto restrictions = u16(os2, 8);
      if ((restrictions & 0x300) || (restrictions & 0xe) == 2)
        return invalid("OpenType font forbids embedding outline subsets");
      info.is_bold |= (u16(os2, 62) & 0x20) != 0 || u16(os2, 4) >= 700;
      info.is_italic |= (u16(os2, 62) & 0x201) != 0;
    }
    if (!tables["name"].empty()) {
      if (auto status = read_names(tables["name"], info); !status)
        return status.error();
    }
    return result;
  }

private:
  std::ifstream stream_;
  std::size_t size_ = 0;

  Result<FontBytes> read(std::size_t pos, std::size_t n) {
    if (pos > size_ || n > size_ - pos)
      return Error{ErrorCode::UnexpectedEof, pos, "Truncated OpenType file"};
    FontBytes bytes(n);
    if (!stream_.seekg(static_cast<std::streamoff>(pos)) ||
        !stream_.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(n)))
      return Error{ErrorCode::IoError, pos, "Cannot read OpenType file"};
    return bytes;
  }
};

std::vector<fs::path> font_directories() {
#ifdef _WIN32
  std::vector<fs::path> paths{L"C:\\Windows\\Fonts"};
  if (const auto* local = _wgetenv(L"LOCALAPPDATA"))
    paths.push_back(fs::path(local) / L"Microsoft\\Windows\\Fonts");
#elif defined(__APPLE__)
  std::vector<fs::path> paths{"/System/Library/Fonts", "/Library/Fonts"};
  if (const auto* home = std::getenv("HOME"))
    paths.push_back(fs::path(home) / "Library/Fonts");
#else
  std::vector<fs::path> paths{"/usr/share/fonts", "/usr/local/share/fonts"};
  if (const auto* home = std::getenv("HOME")) {
    paths.push_back(fs::path(home) / ".local/share/fonts");
    paths.push_back(fs::path(home) / ".fonts");
  }
#endif
  return paths;
}

void inspect_file(const fs::path& path, std::vector<SystemFontInfo>& fonts) {
  auto extension = path.extension().native();
  for (auto& c : extension) {
    if (c >= 'A' && c <= 'Z')
      c = static_cast<fs::path::value_type>(c + ('a' - 'A'));
  }
  if (extension != fs::path(".ttf").native() && extension != fs::path(".ttc").native() &&
      extension != fs::path(".otf").native() && extension != fs::path(".otc").native())
    return;
  FontFile file(path);
  auto offsets = file.faces({});
  if (!offsets)
    return;
  for (std::size_t i = 0; i < offsets.value().size(); ++i) {
    auto face = file.face(offsets.value()[i], {}, true);
    if (!face || face.value().info.display_name.empty())
      continue;
    auto& info = face.value().info;
    info.file_path = path;
    info.face_index = static_cast<std::uint32_t>(i);
    fonts.push_back(std::move(info));
  }
}

// Probe cmap metadata lazily. Missing characters must not trigger reading the
// entire outline program of every installed font, especially large TTCs.
class InstalledFace {
public:
  explicit InstalledFace(SystemFontInfo source) : info(std::move(source)) {}
  const SystemFontInfo info;
  const std::string family = core::normalized_font_name(info.family);
  const std::string postscript = core::normalized_font_name(info.postscript_name);
  const std::string display = core::normalized_font_name(info.display_name);

  bool supports(std::uint32_t cp) const {
    std::call_once(ready_, [this] { read_coverage(); });
    const auto it = std::ranges::lower_bound(ranges_, cp, {}, &Range::last);
    return it != ranges_.end() && it->first <= cp;
  }

private:
  struct Range {
    std::uint32_t first, last;
  };
  mutable std::once_flag ready_;
  mutable std::vector<Range> ranges_;

  void read_coverage() const {
    const SecurityLimits limits;
    FontFile file(info.file_path);
    const auto offsets = file.faces(limits);
    if (!offsets || info.face_index >= offsets.value().size())
      return;
    auto face = file.face(offsets.value()[info.face_index], limits, true);
    if (!face)
      return;
    auto& tables = face.value().tables;
    const auto maps = core::sfnt::cmaps(tables["cmap"], limits);
    if (!maps)
      return;
    const auto& [full, bmp] = maps.value();
    const auto count = u16(tables["maxp"], 4);
    auto remaining = limits.max_container_elements;
    std::vector<std::uint32_t> codes;
    auto collect = [&](std::uint32_t cp, std::uint16_t) { codes.push_back(cp); };
    if (!visit_cmap(full, count, limits, remaining, collect) ||
        ((full.data.empty() || bmp.priority >= 8) &&
         !visit_cmap(bmp, count, limits, remaining, collect)))
      return;
    std::ranges::sort(codes);
    for (auto cp : codes) {
      if (ranges_.empty() || ranges_.back().last + 1 < cp)
        ranges_.push_back({cp, cp});
      else
        ranges_.back().last = cp;
    }
  }
};

}  // namespace

Result<detail::SfntFace> detail::load_sfnt(const FontSpec& spec, const SecurityLimits& limits) {
  FontFile file(spec.file_path);
  auto offsets = file.faces(limits);
  if (!offsets)
    return offsets.error();
  if (spec.face_index >= offsets.value().size())
    return invalid("OpenType face index out of range");
  return file.face(offsets.value()[spec.face_index], limits, false);
}

std::vector<SystemFontInfo> discover_system_fonts() {
  std::vector<SystemFontInfo> fonts;
  for (const auto& dir : font_directories()) {
    std::error_code ec;
    fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec),
        end;
    for (; it != end; it.increment(ec)) {
      if (it->is_regular_file(ec))
        inspect_file(it->path(), fonts);
    }
  }
  std::ranges::sort(fonts, {}, &SystemFontInfo::display_name);
  fonts.erase(std::ranges::unique(fonts, {}, &SystemFontInfo::display_name).begin(), fonts.end());
  return fonts;
}

Result<std::vector<EmbeddedFont>> detail::embed_system_fonts(Document& doc, std::string_view base,
                                                             std::set<std::uint32_t> required,
                                                             bool cjk) {
  static const auto catalog = [] {
    std::deque<InstalledFace> faces;
    for (auto& info : discover_system_fonts()) faces.emplace_back(std::move(info));
    return faces;
  }();
  const auto name = core::normalized_font_name(base);
  const bool bold = name.find("bold") != name.npos;
  const bool italic = name.find("italic") != name.npos || name.find("oblique") != name.npos;
  constexpr std::string_view latin[] = {"arial",      "helvetica", "liberationsans",
                                        "dejavusans", "segoeui",   "notosans"};
  const std::span<const std::string_view> preferred =
      cjk ? std::span<const std::string_view>(core::cjk_families)
          : std::span<const std::string_view>(latin);
  using Rank = std::tuple<bool, bool, int, std::ptrdiff_t>;
  std::vector<std::pair<Rank, const InstalledFace*>> candidates;
  for (const auto& face : catalog) {
    const auto& info = face.info;
    const bool matches =
        name == face.postscript || name == face.display || name == face.family ||
        std::ranges::find(info.localized_names, base) != info.localized_names.end();
    const auto pos = std::ranges::find(preferred, face.family);
    const int style = 2 * (bold != info.is_bold) + (italic != info.is_italic);
    candidates.emplace_back(Rank{!matches, pos == preferred.end(), style, pos - preferred.begin()},
                            &face);
  }
  std::ranges::stable_sort(candidates, {}, &decltype(candidates)::value_type::first);

  std::vector<EmbeddedFont> fonts;
  auto embed = [&](const SystemFontInfo& info, std::string_view characters) -> Result<void> {
    auto font = embed_font_for_text(
        doc, {FontKind::System, info.display_name, info.file_path, info.face_index}, characters);
    if (!font) {
      // The file may be inaccessible or have invalid outlines. Document
      // budgets and codec failures must still abort the entire field edit.
      const auto code = font.error().code;
      if (code == ErrorCode::InvalidHeader || code == ErrorCode::IoError ||
          code == ErrorCode::SyntaxError || code == ErrorCode::NotFound)
        return {};
      return font.error();
    }
    for (const auto& [cp, gid] : font.value().unicode_to_code) required.erase(cp);
    fonts.push_back(std::move(font.value()));
    return {};
  };
  for (const auto& [score, face] : candidates) {
    if (required.empty())
      break;
    std::string characters;
    for (const auto cp : required) {
      if (face->supports(cp))
        append_utf8(characters, cp);
    }
    if (!characters.empty()) {
      if (auto status = embed(face->info, characters); !status)
        return status.error();
    }
  }
  if (fonts.empty() && !required.empty()) {
    // Keep a real .notdef glyph and its width even if the entire string
    // lies outside installed coverage. The caller supplies /ActualText.
    for (const auto& [score, face] : candidates) {
      if (auto status = embed(face->info, ""); !status)
        return status.error();
      if (!fonts.empty())
        break;
    }
  }
  return fonts;
}

}  // namespace vellum::doc
