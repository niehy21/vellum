#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <map>
#include <string>

#include "vellum/content/vector_font.hpp"

namespace vellum::content {
namespace {

using View = std::string_view;

bool space(char c) {
  return c == ' ' || c == '\n' || c == '\r' || c == '\t' || c == '\f' || c == '\0';
}

int hex(char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  return -1;
}

// The same stream transform is used by eexec and encrypted CharStrings.
// Discard the random prefix only after incorporating it in the running key.
std::string decrypt(View data, unsigned key, std::size_t skip) {
  std::string plain;
  plain.reserve(data.size() - skip);
  for (char c : data) {
    const auto byte = static_cast<unsigned char>(c);
    if (skip) {
      --skip;
    } else {
      plain.push_back(static_cast<char>(byte ^ (key >> 8)));
    }
    key = ((byte + key) * 52845U + 22719U) & 65535U;
  }
  return plain;
}

// PFB segments can split a token or an encrypted string. Reassemble them before
// tokenization, retaining the exact binary boundaries (including whitespace).
Result<void> unpack_pfb(View file, std::string& output, std::size_t& clear, std::size_t& binary) {
  const Error invalid{ErrorCode::InvalidHeader, 0, "Invalid Type 1 PFB framing"};
  bool trailer = false;
  while (file.size() >= 2 && file[0] == '\x80') {
    const char kind = file[1];
    if (kind == 3) {
      if (!clear) {
        return invalid;
      }
      return {};
    }
    if ((kind != 1 && kind != 2) || file.size() < 6) {
      return invalid;
    }
    std::size_t length = 0;
    for (unsigned i = 0; i < 4; ++i) {
      length |= static_cast<std::size_t>(static_cast<unsigned char>(file[i + 2])) << (8 * i);
    }
    file.remove_prefix(6);
    if (length > file.size()) {
      return invalid;
    }
    if (kind == 2) {
      if (trailer || !clear) {
        return invalid;
      }
      binary += length;
    } else if (binary) {
      trailer = true;
    } else {
      clear += length;
    }
    if (!trailer) {
      output.append(file.substr(0, length));
    }
    file.remove_prefix(length);
  }
  return invalid;
}

// Recognize the declarative portions of a Type 1 font. In particular, never
// execute the PostScript procedures in the private dictionary.
struct Reader {
  View data;

  View next() {
    while (!data.empty()) {
      const char c = data.front();
      if (space(c)) {
        data.remove_prefix(1);
      } else if (c == '%') {
        data.remove_prefix(std::min(data.find_first_of("\r\n"), data.size()));
      } else if (c == '(') {
        data.remove_prefix(1);
        std::size_t depth = 1;
        while (!data.empty() && depth) {
          const auto ch = data.front();
          data.remove_prefix(1);
          if (ch == '\\' && !data.empty()) {
            data.remove_prefix(1);
          } else if (ch == '(') {
            ++depth;
          } else if (ch == ')') {
            --depth;
          }
        }
      } else {
        constexpr View delimiters = "()<>[]{}/%";
        std::size_t size = 1;
        if (c == '/' || delimiters.find(c) == View::npos) {
          while (size < data.size() && !space(data[size]) &&
                 delimiters.find(data[size]) == View::npos) {
            ++size;
          }
        }
        const auto token = data.substr(0, size);
        data.remove_prefix(size);
        return token;
      }
    }
    return {};
  }

  template <typename T>
  static bool number(View token, T& value) {
    if (token.starts_with('+')) {
      token.remove_prefix(1);
    }
    if (token.empty()) {
      return false;
    }
    const auto end = token.data() + token.size();
    const auto result = std::from_chars(token.data(), end, value);
    return result.ec == std::errc{} && result.ptr == end;
  }

  bool array(std::span<double> values) {
    const auto open = next();
    if (open != "[" && open != "{") {
      return false;
    }
    for (auto& value : values) {
      if (!number(next(), value) || !std::isfinite(value)) {
        return false;
      }
    }
    return next() == (open == "[" ? "]" : "}");
  }
};

struct Type1 final : VectorFont {
  Matrix3x2 matrix = Matrix3x2::scale(0.001, 0.001);
  Rect bounds{};
  std::array<std::string, 256> encoding;
  std::map<std::string, std::uint16_t, std::less<>> names;
  std::vector<std::string> glyphs{1};  // Reserve GID zero for .notdef.
  std::vector<std::string> subrs;
  SecurityLimits limits;

  Matrix3x2 font_matrix() const noexcept override { return matrix; }
  Rect bbox() const noexcept override { return bounds; }
  View builtin_encoding(std::uint8_t code) const noexcept override { return encoding[code]; }
  std::optional<std::uint16_t> name_to_gid(View name) const noexcept override {
    const auto it = names.find(name);
    if (it == names.end()) {
      return {};
    }
    return it->second;
  }
  Result<VectorOutline> glyph_outline(std::uint32_t gid) const override;

  Result<std::size_t> read_header(View data);
  Result<void> read_private(View plain);
};

Result<std::size_t> Type1::read_header(View data) {
  Reader reader{data};
  const Error invalid{ErrorCode::InvalidHeader, 0, "Malformed Type 1 header"};
  const auto use_standard_encoding = [&] {
    for (std::size_t i = 0; i < encoding.size(); ++i) {
      encoding[i] = standard_glyph_name(static_cast<std::uint8_t>(i));
    }
  };
  bool in_encoding = false;
  bool have_encoding = false;
  while (true) {
    auto token = reader.next();
    if (token.empty()) {
      return invalid;
    }
    if (token == "eexec") {
      if (!have_encoding) {
        use_standard_encoding();
      }
      auto& tail = reader.data;
      if (!tail.empty() && space(tail.front())) {
        tail.remove_prefix(tail.starts_with("\r\n") ? 2 : 1);
      }
      return data.size() - tail.size();
    }
    if (token == "/FontMatrix" || token == "/FontBBox") {
      std::array<double, 6> v{};
      if (!reader.array(std::span(v).first(token == "/FontMatrix" ? 6 : 4))) {
        return invalid;
      }
      if (token == "/FontMatrix") {
        matrix = {v[0], v[1], v[2], v[3], v[4], v[5]};
      } else {
        bounds = {v[0], v[1], v[2], v[3]};
      }
    } else if (token == "/Encoding") {
      have_encoding = in_encoding = true;
      const auto base = reader.next();
      if (base == "StandardEncoding") {
        use_standard_encoding();
      } else if (base == "[") {
        std::size_t pos = 0;
        for (auto name = reader.next(); name != "]"; name = reader.next()) {
          if (!name.starts_with('/') || pos >= encoding.size() || name.size() > 128) {
            return invalid;
          }
          encoding[pos++] = name.substr(1);
        }
      }
    } else if (in_encoding && token == "dup") {
      unsigned code = 0;
      Reader look = reader;
      if (Reader::number(look.next(), code) && code < encoding.size()) {
        const auto name = look.next();
        if (name.starts_with('/') && name.size() <= 128 && look.next() == "put") {
          encoding[code] = name.substr(1);
          reader = look;
        }
      }
    } else if (token == "def") {
      in_encoding = false;
    }
  }
}

Result<void> Type1::read_private(View plain) {
  const Error invalid{ErrorCode::SyntaxError, 0, "Malformed Type 1 private dictionary"};
  const Error limit{ErrorCode::ContainerLimitExceeded, 0, "Type 1 dictionary limit exceeded"};
  Reader reader{plain};
  int len_iv = 4;
  bool in_glyphs = false;
  bool in_subrs = false;
  View key, length;
  while (true) {
    const auto token = reader.next();
    if (token.empty() || (in_glyphs && token == "end")) {
      break;
    }
    if (token == "/lenIV" && !in_glyphs) {
      if (!Reader::number(reader.next(), len_iv) || len_iv < -1) {
        return invalid;
      }
    } else if (token == "/Subrs" && !in_glyphs) {
      std::size_t count = 0;
      if (in_subrs || !Reader::number(reader.next(), count)) {
        return invalid;
      }
      if (count > 65536 || count > limits.max_container_elements) {
        return limit;
      }
      subrs.resize(count);
      in_subrs = true;
    } else if (token == "/CharStrings" && !in_glyphs) {
      std::size_t count = 0;
      if (!Reader::number(reader.next(), count)) {
        return invalid;
      }
      if (count > 65536 || count > limits.max_container_elements) {
        return limit;
      }
      in_glyphs = true;
    } else if ((in_subrs || in_glyphs) && (token == "RD" || token == "-|")) {
      // RD consumes one delimiter, followed by exactly length binary bytes.
      auto& remaining = reader.data;
      std::size_t size = 0;
      if (!Reader::number(length, size) || remaining.empty() || !space(remaining.front()) ||
          size >= remaining.size() || (len_iv >= 0 && static_cast<std::size_t>(len_iv) > size)) {
        return invalid;
      }
      if (size > limits.max_string_bytes) {
        return limit;
      }
      const auto bytes = remaining.substr(1, size);
      remaining.remove_prefix(size + 1);
      auto code =
          len_iv < 0 ? std::string(bytes) : decrypt(bytes, 4330, static_cast<std::size_t>(len_iv));
      if (in_glyphs) {
        if (key.size() < 2 || key.size() > 128 || key.front() != '/') {
          return invalid;
        }
        if (names.size() >= limits.max_container_elements) {
          return limit;
        }
        const auto name = key.substr(1);
        const auto gid = name == ".notdef" ? 0 : glyphs.size();
        if (gid > 65535) {
          return limit;
        }
        if (!names.emplace(name, static_cast<std::uint16_t>(gid)).second) {
          return invalid;
        }
        if (gid) {
          glyphs.push_back(std::move(code));
        } else {
          glyphs.front() = std::move(code);
        }
      } else {
        std::size_t index = 0;
        if (!Reader::number(key, index) || index >= subrs.size()) {
          return invalid;
        }
        subrs[index] = std::move(code);
      }
    }
    key = length;
    length = token;
  }
  if (names.empty()) {
    return invalid;
  }
  return {};
}

// A subroutine shares all of the caller's state. A seac component starts
// with a fresh state but draws into the same path and spends the same fuel.
struct Run {
  const Type1& font;
  VectorOutline path;
  std::size_t fuel;
  ErrorCode error = ErrorCode::SyntaxError;
};

class CharString {
public:
  explicit CharString(Run& run, Point origin = {}) : run_(run), origin_(origin), current_(origin) {}

  bool run(View code, std::size_t depth = 0, bool subr = false);

private:
  bool fail(ErrorCode code) {
    run_.error = code;
    return false;
  }

  bool push(double value) {
    if (size_ == operands_.size()) {
      return fail(ErrorCode::ContainerLimitExceeded);
    }
    if (!std::isfinite(value) || std::abs(value) > 1e12) {
      return false;
    }
    operands_[size_++] = value;
    return true;
  }

  static bool index(double value, std::size_t count) {
    return value >= 0 && value < static_cast<double>(count) && value == std::trunc(value);
  }

  Point advance(double dx, double dy) {
    current_.x += dx;
    current_.y += dy;
    return current_;
  }

  void begin() {
    if (!open_) {
      run_.path.move_to(current_);
    }
    open_ = true;
  }

  void close() {
    if (open_) {
      run_.path.close();
    }
    open_ = false;
    // Type 1 closepath leaves the relative drawing origin unchanged.
  }

  void move(double dx, double dy) {
    advance(dx, dy);
    if (!flex_) {
      close();
      begin();
    }
  }

  void line(double dx, double dy) {
    begin();
    run_.path.line_to(advance(dx, dy));
  }

  void curve(double x1, double y1, double x2, double y2, double x3, double y3) {
    begin();
    const auto c1 = advance(x1, y1);
    const auto c2 = advance(x2, y2);
    run_.path.cubic_to(c1, c2, advance(x3, y3));
  }

  bool other_subr();
  bool composite(std::size_t depth);
  bool execute(int op, std::size_t depth);

  Run& run_;
  Point origin_, current_, bearing_{};
  bool open_ = false;
  bool ended_ = false;
  std::array<double, 24> operands_{};
  std::size_t size_ = 0;
  std::array<double, 24> results_{};
  std::size_t pending_ = 0;
  bool flex_ = false;
  std::array<Point, 7> points_{};
  std::size_t npoints_ = 0;
};

bool CharString::other_subr() {
  if (size_ < 2) {
    return false;
  }
  const double id = operands_[--size_];
  const double nargs = operands_[--size_];
  if (!index(nargs, size_ + 1)) {
    return false;
  }
  const auto count = static_cast<std::size_t>(nargs);
  size_ -= count;
  pending_ = 0;
  if (id == 1) {
    if (count || flex_) {
      return false;
    }
    begin();
    flex_ = true;
    npoints_ = 0;
  } else if (id == 2) {
    if (count || !flex_ || npoints_ >= points_.size()) {
      return false;
    }
    points_[npoints_++] = current_;
  } else if (id == 0) {
    if (count != 3 || !flex_ || npoints_ != points_.size()) {
      return false;
    }
    // The first move selects a reference point. The next six define
    // the two cubics. Unhinted outlines always retain both curves.
    run_.path.cubic_to(points_[1], points_[2], points_[3]);
    run_.path.cubic_to(points_[4], points_[5], points_[6]);
    flex_ = false;
    results_[0] = current_.y - origin_.y;
    results_[1] = current_.x - origin_.x;
    pending_ = 2;
  } else {
    // Hint replacement (3) passes its subroutine number back via pop.
    // Unknown PostScript procedures can only pass back their arguments.
    if (id == 3 && count != 1) {
      return false;
    }
    for (std::size_t i = 0; i < count; ++i) {
      results_[i] = operands_[size_ + i];
    }
    pending_ = count;
  }
  return true;
}

bool CharString::composite(std::size_t depth) {
  const auto& v = operands_;
  if (size_ != 5 || flex_ || !index(v[3], 256) || !index(v[4], 256)) {
    return false;
  }
  close();
  const auto& font = run_.font;
  const auto base = font.name_to_gid(standard_glyph_name(static_cast<std::uint8_t>(v[3])));
  const auto accent = font.name_to_gid(standard_glyph_name(static_cast<std::uint8_t>(v[4])));
  if (!base || !accent) {
    return false;
  }
  const Point offset{origin_.x + bearing_.x + v[1] - v[0], origin_.y + bearing_.y + v[2]};
  ended_ = true;
  return CharString(run_, origin_).run(font.glyphs[*base], depth + 1) &&
         CharString(run_, offset).run(font.glyphs[*accent], depth + 1);
}

constexpr int escape = 0x0c00;

bool CharString::execute(int op, std::size_t depth) {
  auto& v = operands_;
  switch (op) {
    case 1:  // hstem
    case 3:  // vstem
      if (size_ != 2) {
        return false;
      }
      break;
    case 4:
      if (size_ != 1) {
        return false;
      }
      move(0, v[0]);
      break;
    case 5:
      if (size_ != 2) {
        return false;
      }
      line(v[0], v[1]);
      break;
    case 6:
    case 7:
      if (size_ != 1) {
        return false;
      }
      line(op == 6 ? v[0] : 0, op == 7 ? v[0] : 0);
      break;
    case 8:
      if (size_ != 6) {
        return false;
      }
      curve(v[0], v[1], v[2], v[3], v[4], v[5]);
      break;
    case 9:
      close();
      break;
    case 10: {  // callsubr
      if (!size_ || !index(v[size_ - 1], run_.font.subrs.size())) {
        return false;
      }
      const auto id = static_cast<std::size_t>(v[--size_]);
      return run(run_.font.subrs[id], depth + 1, true);
    }
    case 13:          // hsbw
    case escape + 7:  // sbw
      if (size_ != (op == 13 ? 2U : 4U)) {
        return false;
      }
      bearing_ = {v[0], op == 13 ? 0 : v[1]};
      current_ = {origin_.x + bearing_.x, origin_.y + bearing_.y};
      break;
    case 14:
      if (flex_) {
        return false;
      }
      close();
      ended_ = true;
      break;
    case 21:
      if (size_ != 2) {
        return false;
      }
      move(v[0], v[1]);
      break;
    case 22:
      if (size_ != 1) {
        return false;
      }
      move(v[0], 0);
      break;
    case 30:  // vhcurveto
    case 31:  // hvcurveto
      if (size_ != 4) {
        return false;
      }
      if (op == 30) {
        curve(0, v[0], v[1], v[2], v[3], 0);
      } else {
        curve(v[0], 0, v[1], v[2], 0, v[3]);
      }
      break;
    case escape:  // dotsection
      break;
    case escape + 1:  // vstem3
    case escape + 2:  // hstem3
      if (size_ != 6) {
        return false;
      }
      break;
    case escape + 6:
      return composite(depth);
    case escape + 12: {  // div
      if (size_ < 2 || v[size_ - 1] == 0) {
        return false;
      }
      size_ -= 2;
      return push(v[size_] / v[size_ + 1]);
    }
    case escape + 16:
      return other_subr();
    case escape + 17:
      return pending_ && push(results_[--pending_]);
    case escape + 33:
      if (size_ != 2) {
        return false;
      }
      current_ = {origin_.x + v[0], origin_.y + v[1]};
      break;
    default:
      return false;
  }
  size_ = 0;
  return true;
}

bool CharString::run(View code, std::size_t depth, bool subr) {
  if (depth > 10 || depth > run_.font.limits.max_nesting_depth) {
    return fail(ErrorCode::NestingDepthExceeded);
  }
  auto read = [&code] {
    const auto byte = static_cast<unsigned char>(code.front());
    code.remove_prefix(1);
    return static_cast<int>(byte);
  };
  while (!code.empty()) {
    if (!run_.fuel) {
      return fail(ErrorCode::ContainerLimitExceeded);
    }
    --run_.fuel;
    const int byte = read();
    if (byte >= 32) {
      int value = byte - 139;
      if (byte == 255) {
        if (code.size() < 4) {
          return false;
        }
        std::uint32_t bits = 0;
        for (int i = 0; i < 4; ++i) {
          bits = (bits << 8) | static_cast<std::uint32_t>(read());
        }
        value = std::bit_cast<std::int32_t>(bits);
      } else if (byte >= 247) {
        if (code.empty()) {
          return false;
        }
        const int magnitude = ((byte - 247) % 4) * 256 + read() + 108;
        value = byte < 251 ? magnitude : -magnitude;
      }
      if (!push(value)) {
        return false;
      }
    } else {
      if (byte == 11) {
        return subr;
      }
      if (byte == 12 && code.empty()) {
        return false;
      }
      if (!execute(byte == 12 ? escape + read() : byte, depth)) {
        return false;
      }
      if (run_.path.ops.size() > run_.font.limits.max_container_elements) {
        return fail(ErrorCode::ContainerLimitExceeded);
      }
      if (ended_) {
        return true;
      }
    }
  }
  return false;
}

Result<VectorOutline> Type1::glyph_outline(std::uint32_t gid) const {
  if (gid >= glyphs.size()) {
    return Error{ErrorCode::NotFound, gid, "Unknown Type 1 GID"};
  }
  Run run{*this, {}, std::min<std::size_t>(limits.max_content_ops, 65536)};
  if (!CharString(run).run(glyphs[gid])) {
    return Error{run.error, gid, "Invalid or over-budget Type 1 CharString"};
  }
  return std::move(run.path);
}

}  // namespace

Result<std::shared_ptr<const VectorFont>> VectorFont::parse_type1(std::span<const std::byte> data,
                                                                  SecurityLimits limits,
                                                                  std::size_t length1,
                                                                  std::size_t length2,
                                                                  std::size_t length3) {
  if (data.empty()) {
    return Error{ErrorCode::InvalidHeader, 0, "Empty Type 1 program"};
  }
  if (data.size() > limits.max_decompressed_bytes) {
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "Type 1 program exceeds byte limit"};
  }
  View file(reinterpret_cast<const char*>(data.data()), data.size());
  std::string joined;
  if (file.front() == '\x80') {
    length1 = length2 = length3 = 0;
    auto unpacked = unpack_pfb(file, joined, length1, length2);
    if (!unpacked) {
      return unpacked.error();
    }
    if (!length2) {
      length1 = 0;  // ASCII-only PFB
    }
    file = joined;
  }
  const Error invalid{ErrorCode::InvalidStreamLength, 0, "Invalid Type 1 eexec bounds"};
  if (length1 > file.size()) {
    return invalid;
  }
  auto font = std::make_shared<Type1>();
  font->limits = limits;
  auto header = font->read_header(file.substr(0, length1 ? length1 : file.size()));
  if (!header) {
    return header.error();
  }
  file.remove_prefix(length1 ? length1 : header.value());
  if (length3 > file.size() || length2 > file.size() - length3) {
    return invalid;
  }
  View cipher = file.substr(0, length2 ? length2 : file.size() - length3);
  std::string binary;
  if (joined.empty() || !length2) {
    // PFA uses hex if the first four non-space characters are hex digits.
    // Test without stripping whitespace from the binary case.
    std::size_t digits = 0;
    for (char c : cipher) {
      if (space(c)) {
        continue;
      }
      if (hex(c) < 0 || ++digits == 4) {
        break;
      }
    }
    if (digits == 4) {
      int high = -1;
      for (char c : cipher) {
        if (space(c)) {
          continue;
        }
        const int value = hex(c);
        if (value < 0) {
          break;
        }
        if (high < 0) {
          high = value;
        } else {
          binary.push_back(static_cast<char>(high * 16 + value));
          high = -1;
        }
      }
      cipher = binary;
    }
  }
  if (cipher.size() < 4) {
    return invalid;
  }
  auto parsed = font->read_private(decrypt(cipher, 55665, 4));
  if (!parsed) {
    return parsed.error();
  }
  return std::shared_ptr<const VectorFont>(std::move(font));
}

}  // namespace vellum::content
