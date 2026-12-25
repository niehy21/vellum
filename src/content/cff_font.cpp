#include <charconv>
#include <cmath>
#include <string>

#include "cff_internal.hpp"
#include "sfnt_directory.hpp"
#include "vellum/content/encoding.hpp"

namespace vellum::content::cff {
namespace {

#include "cff_strings.inc"

std::optional<std::uint32_t> read_uint(ByteReader& in, unsigned width) {
  auto bytes = in.read_slice(width);
  if (!bytes) {
    return {};
  }
  std::uint32_t result = 0;
  for (auto byte : *bytes) {
    result = (result << 8) | std::to_integer<unsigned>(byte);
  }
  return result;
}

// DICT reals use decimal nibbles, with a two-character negative exponent.
std::optional<double> read_real(ByteReader& in) {
  std::string token;
  while (auto byte = in.read_byte()) {
    for (int nibble : {*byte >> 4, *byte & 15}) {
      if (nibble == 15) {
        double value = 0;
        const auto* end = token.data() + token.size();
        auto result = std::from_chars(token.data(), end, value);
        if (result.ec == std::errc{} && result.ptr == end && std::isfinite(value)) {
          return value;
        }
        return {};
      }
      if (nibble == 13 || token.size() >= 64) {
        return {};
      }
      if (nibble == 12) {
        token += "E-";
      } else {
        token += "0123456789.E__-"[nibble];
      }
    }
  }
  return {};
}

}  // namespace

std::optional<double> number(ByteReader& in, std::uint8_t first, bool dict) {
  if (first >= 32 && first <= 246) {
    return first - 139;
  }
  if (first >= 247 && first <= 254) {
    if (auto tail = in.read_byte()) {
      return first < 251 ? (first - 247) * 256 + *tail + 108 : -(first - 251) * 256 - *tail - 108;
    }
  } else if (first == 28) {
    if (auto word = read_uint(in, 2)) {
      return static_cast<std::int16_t>(*word);
    }
  } else if (first == (dict ? 29 : 255)) {
    if (auto word = read_uint(in, 4)) {
      return static_cast<std::int32_t>(*word) / (dict ? 1.0 : 65536.0);
    }
  } else if (dict && first == 30) {
    return read_real(in);
  }
  return {};
}

namespace {

struct Dict {
  std::optional<Matrix3x2> matrix;
  Bytes matrix_entry;
  Rect bbox;
  std::size_t charset = 0;
  std::size_t encoding = 0;
  std::size_t charstrings = 0;
  std::size_t private_size = 0;
  std::size_t private_offset = 0;
  std::size_t subrs = 0;
  std::size_t fd_array = 0;
  std::size_t fd_select = 0;
  bool cid = false;
};

bool offset(double value, std::size_t& out) {
  if (value < 0 || value > 0x7fffffff || std::trunc(value) != value) {
    return false;
  }
  out = static_cast<std::size_t>(value);
  return true;
}

bool read_dict(Bytes bytes, Dict& out, Index* hints = nullptr) {
  ByteReader in(bytes);
  std::array<double, 48> args{};
  std::size_t count = 0;
  std::size_t start = 0;
  while (auto first = in.read_byte()) {
    if (*first >= 28) {
      auto value = number(in, *first, true);
      if (!value || count == args.size()) {
        return false;
      }
      args[count++] = *value;
      continue;
    }
    unsigned op = *first;
    if (op == 12) {
      auto escaped = in.read_byte();
      if (!escaped) {
        return false;
      }
      op = 0x0c00U + *escaped;
    }
    const auto entry = bytes.subspan(start, in.position() - start);
    start = in.position();
    auto single = [&](std::size_t& field) { return count == 1 && offset(args[0], field); };
    switch (op) {
      case 5:
        if (count != 4) {
          return false;
        }
        out.bbox = {args[0], args[1], args[2], args[3]};
        break;
      case 15:
        if (!single(out.charset))
          return false;
        break;
      case 16:
        if (!single(out.encoding))
          return false;
        break;
      case 17:
        if (!single(out.charstrings))
          return false;
        break;
      case 18:
        if (count != 2 || !offset(args[0], out.private_size) ||
            !offset(args[1], out.private_offset)) {
          return false;
        }
        break;
      case 19:
        if (!single(out.subrs))
          return false;
        break;
      case 0x0c06:  // CharstringType
        if (count != 1 || args[0] != 2)
          return false;
        break;
      case 0x0c07:  // FontMatrix
        if (count != 6)
          return false;
        out.matrix = Matrix3x2{args[0], args[1], args[2], args[3], args[4], args[5]};
        out.matrix_entry = entry;
        break;
      case 0x0c1e:  // ROS
        if (count != 3)
          return false;
        out.cid = true;
        break;
      case 0x0c24:
        if (!single(out.fd_array))
          return false;
        break;
      case 0x0c25:
        if (!single(out.fd_select))
          return false;
        break;
      default:
        // Preserve only relocatable Private DICT hint parameters. A subset
        // computes fresh widths and contains no source Subrs offsets.
        if (hints && ((op >= 6 && op <= 11) || (op >= 0x0c09 && op <= 0x0c0e) || op == 0x0c11 ||
                      op == 0x0c12)) {
          if (hints->size() >= 16)
            return false;
          hints->push_back(entry);
        }
        break;
    }
    count = 0;
  }
  return count == 0;
}

class Parser {
public:
  explicit Parser(Font& font)
      : font_(font),
        in_(font.data),
        entries_left_(font.limits.max_container_elements),
        private_bytes_left_(font.data.size()) {}

  Result<void> parse() {
    if (in_.peek() != 1 || in_.remaining() < 4 || *in_.peek_at(2) < 4 || *in_.peek_at(3) < 1 ||
        *in_.peek_at(3) > 4 || !in_.seek(*in_.peek_at(2))) {
      return Error{ErrorCode::InvalidHeader, 0, "Invalid CFF header"};
    }
    Index names, top;
    Dict dict;
    if (!index(names) || names.empty() || !index(top) || names.size() != top.size() ||
        !index(strings_) || !index(font_.globals) || !read_dict(top[0], dict) ||
        !dict.charstrings || !in_.seek(dict.charstrings) || !index(font_.glyphs) ||
        font_.glyphs.empty()) {
      return error("Invalid CFF indices or Top DICT");
    }
    font_.matrix = dict.matrix.value_or(Matrix3x2::scale(0.001, 0.001));
    font_.matrix_entry = dict.matrix_entry;
    font_.box = dict.bbox;
    if (!charset(dict.charset, dict.cid)) {
      return error("Invalid CFF charset");
    }
    font_.selectors.resize(font_.glyphs.size());
    if (dict.cid) {
      Index fds;
      if (!dict.fd_array || !dict.fd_select || !in_.seek(dict.fd_array) || !index(fds) ||
          fds.empty() || fds.size() > 256) {
        return error("Invalid CFF FDArray");
      }
      for (auto bytes : fds) {
        Dict fd;
        if (!read_dict(bytes, fd)) {
          return error("Invalid CFF Font DICT");
        }
        auto matrix = font_.matrix;
        if (fd.matrix) {
          matrix = dict.matrix ? Matrix3x2::multiply(*fd.matrix, *dict.matrix) : *fd.matrix;
        }
        if (!font_dict(fd, matrix)) {
          return error("Invalid CID private DICT");
        }
      }
      if (!fd_select(dict.fd_select)) {
        return error("Invalid CFF FDSelect");
      }
    } else if (!encoding(dict.encoding) || !font_dict(dict, font_.matrix)) {
      return error("Invalid CFF encoding or private DICT");
    }
    return {};
  }

private:
  Error error(const char* message) const { return {code_, in_.position(), message}; }

  // INDEX offsets are one-based relative to the object data immediately after
  // the last offset. Check every boundary before constructing any view.
  bool index(Index& out) {
    auto count = read_uint(in_, 2);
    if (!count || !*count) {
      return count.has_value();
    }
    if (*count > entries_left_) {
      code_ = ErrorCode::ContainerLimitExceeded;
      return false;
    }
    entries_left_ -= *count;
    auto width = in_.read_byte();
    if (!width || *width < 1 || *width > 4) {
      return false;
    }
    auto offsets = in_.read_slice((*count + 1) * *width);
    if (!offsets) {
      return false;
    }
    ByteReader positions(*offsets);
    if (read_uint(positions, *width) != 1) {
      return false;
    }
    out.reserve(*count);
    std::uint32_t start = 1;
    for (std::uint32_t i = 0; i < *count; ++i) {
      auto end = read_uint(positions, *width);
      if (!end || *end < start) {
        return false;
      }
      auto entry = in_.read_slice(*end - start);
      if (!entry) {
        return false;
      }
      out.push_back(*entry);
      start = *end;
    }
    return true;
  }

  bool font_dict(const Dict& dict, Matrix3x2 matrix) {
    if (!std::isfinite(matrix.a) || !std::isfinite(matrix.b) || !std::isfinite(matrix.c) ||
        !std::isfinite(matrix.d) || !std::isfinite(matrix.e) || !std::isfinite(matrix.f)) {
      return false;
    }
    auto& fd = font_.dictionaries.emplace_back();
    fd.matrix = matrix;
    if (!font_.cids.empty())
      fd.matrix_entry = dict.matrix_entry;
    if (!dict.private_size) {
      return true;
    }
    auto data = in_.slice(dict.private_offset, dict.private_size);
    Dict priv;
    // Multiple FDs may point into the same data. Bound their aggregate work.
    if (!data || dict.private_size > private_bytes_left_ || !read_dict(*data, priv, &fd.hints)) {
      return false;
    }
    private_bytes_left_ -= dict.private_size;
    return !priv.subrs ||
           (in_.seek(dict.private_offset) && in_.skip(priv.subrs) && index(fd.subrs));
  }

  bool fd_select(std::size_t offset) {
    if (!in_.seek(offset)) {
      return false;
    }
    auto format = in_.read_byte();
    auto& ids = font_.selectors;
    if (format == 0) {
      for (auto& selector : ids) {
        auto id = in_.read_byte();
        if (!id || *id >= font_.dictionaries.size()) {
          return false;
        }
        selector = *id;
      }
      return true;
    }
    if (format != 3) {
      return false;
    }
    auto ranges = read_uint(in_, 2);
    if (!ranges || *ranges > ids.size() || read_uint(in_, 2) != 0) {
      return false;
    }
    std::size_t first = 0;
    for (std::uint32_t i = 0; i < *ranges; ++i) {
      auto id = in_.read_byte();
      auto end = read_uint(in_, 2);
      if (!id || *id >= font_.dictionaries.size() || !end || *end <= first || *end > ids.size()) {
        return false;
      }
      while (first < *end) {
        ids[first++] = *id;
      }
    }
    return first == ids.size();  // Last range must end at the glyph count sentinel.
  }

  std::string_view string(std::size_t sid) const {
    if (sid < std::size(kStandardStrings)) {
      return kStandardStrings[sid];
    }
    sid -= std::size(kStandardStrings);
    if (sid >= strings_.size() || strings_[sid].size() > 255 ||
        strings_[sid].size() > font_.limits.max_string_bytes) {
      return {};
    }
    auto bytes = strings_[sid];
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
  }

  bool charset(std::size_t offset, bool cid) {
    const auto size = font_.glyphs.size();
    std::vector<std::uint16_t> sids(size);
    if (offset <= 2) {
      if (offset == 0) {
        if (!cid && size > 229) {
          return false;
        }
        for (std::size_t gid = 1; gid < size; ++gid) {
          sids[gid] = static_cast<std::uint16_t>(gid);
        }
      } else {
        const std::span<const std::uint16_t> predefined =
            offset == 1 ? std::span<const std::uint16_t>(kExpertCharset)
                        : std::span<const std::uint16_t>(kExpertSubset);
        if (cid || size > predefined.size()) {
          return false;
        }
        std::copy_n(predefined.begin(), size, sids.begin());
      }
    } else {
      if (!in_.seek(offset)) {
        return false;
      }
      auto format = in_.read_byte();
      if (!format || *format > 2) {
        return false;
      }
      for (std::size_t gid = 1; gid < size;) {
        auto sid = read_uint(in_, 2);
        // Format 0 is a list of individual SIDs. A zero-width nLeft field
        // naturally gives one glyph per range.
        auto left = read_uint(in_, *format);
        if (!sid || !left || *left >= size - gid || *sid + *left > 65535) {
          return false;
        }
        for (std::uint32_t i = 0; i <= *left; ++i) {
          sids[gid++] = static_cast<std::uint16_t>(*sid + i);
        }
      }
    }
    // Include the GID in the sort order so duplicate keys keep selecting
    // the first glyph. Large CID-keyed fonts are often sorted already.
    if (cid) {
      font_.cids.reserve(size);
      for (std::size_t gid = 0; gid < size; ++gid) {
        font_.cids.emplace_back(sids[gid], static_cast<std::uint16_t>(gid));
      }
      if (!std::ranges::is_sorted(font_.cids)) {
        std::ranges::sort(font_.cids);
      }
      return true;
    }
    names_.reserve(size);
    font_.gids.reserve(size);
    for (std::size_t gid = 0; gid < size; ++gid) {
      auto name = string(sids[gid]);
      if (name.empty()) {
        return false;
      }
      names_.push_back(name);
      font_.gids.emplace_back(name, static_cast<std::uint16_t>(gid));
    }
    std::ranges::sort(font_.gids);
    return true;
  }

  bool encoding(std::size_t offset) {
    auto& table = font_.encoding;
    if (offset <= 1) {
      for (std::size_t code = 0; code < table.size(); ++code) {
        table[code] = offset == 0 ? standard_glyph_name(static_cast<std::uint8_t>(code))
                                  : kStandardStrings[kExpertEncoding[code]];
      }
      return true;
    }
    if (!in_.seek(offset)) {
      return false;
    }
    table.fill(".notdef");
    auto format = in_.read_byte();
    auto ranges = in_.read_byte();
    if (!format || (*format & 127) > 1 || !ranges) {
      return false;
    }
    std::size_t gid = 1;
    for (int r = 0; r < *ranges; ++r) {
      auto first = in_.read_byte();
      auto left = read_uint(in_, *format & 1U);
      if (!first || !left || *first + *left > 255 || *left >= names_.size() - gid) {
        return false;
      }
      for (std::uint32_t i = 0; i <= *left; ++i) {
        table[*first + i] = names_[gid++];
      }
    }
    if (*format & 128) {
      auto count = in_.read_byte();
      if (!count) {
        return false;
      }
      for (int i = 0; i < *count; ++i) {
        auto code = in_.read_byte();
        auto sid = read_uint(in_, 2);
        if (!code || !sid || (table[*code] = string(*sid)).empty()) {
          return false;
        }
      }
    }
    return true;
  }

  Font& font_;
  ByteReader in_;
  Index strings_;
  std::vector<std::string_view> names_;
  std::size_t entries_left_;
  std::size_t private_bytes_left_;
  ErrorCode code_ = ErrorCode::SyntaxError;
};

}  // namespace

Result<void> Font::parse() {
  return Parser(*this).parse();
}

}  // namespace vellum::content::cff

namespace vellum::content {

std::string_view standard_glyph_name(std::uint8_t code) noexcept {
  static const auto* table = standard_encoding("StandardEncoding");
  return (*table)[code];
}

Result<std::shared_ptr<const VectorFont>> VectorFont::parse_cff(std::span<const std::byte> data,
                                                                SecurityLimits limits) {
  return parse_cff({}, data, limits);
}

Result<std::shared_ptr<const VectorFont>> VectorFont::parse_cff(
    std::shared_ptr<const std::vector<std::byte>> storage, std::span<const std::byte> data,
    SecurityLimits limits) {
  if (data.size() > limits.max_decompressed_bytes) {
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "CFF exceeds byte limit"};
  }
  if (ByteReader(data).peek() != 1) {
    auto tables = sfnt_directory(data, limits);
    if (!tables) {
      return tables.error();
    }
    auto table = tables.value().find("CFF ");
    if (table == tables.value().end()) {
      return Error{ErrorCode::NotFound, 0, "SFNT has no CFF table"};
    }
    data = table->second;
  }
  if (!storage) {
    storage = std::make_shared<const std::vector<std::byte>>(data.begin(), data.end());
    data = *storage;
  }
  auto font = std::make_shared<cff::Font>(std::move(storage), data, limits);
  auto result = font->parse();
  if (!result) {
    return result.error();
  }
  return std::shared_ptr<const VectorFont>(std::move(font));
}

}  // namespace vellum::content
