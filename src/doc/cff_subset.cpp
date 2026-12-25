#include "cff_subset.hpp"

#include <algorithm>
#include <cmath>

#include "../content/cff_internal.hpp"
#include "../core/sfnt_cmap.hpp"

namespace vellum::doc::detail {
namespace {

using core::sfnt::Bytes;
using core::sfnt::s16;
using core::sfnt::u16;

// Write directly to the final stream. Reserve the INDEX offsets and long
// DICT pointers before their targets so no offset depends on its own size.
class Writer {
public:
  Writer(FontBytes& data, std::size_t limit) : data_(data), limit_(limit) {}

  std::size_t size() const { return data_.size(); }

  void byte(unsigned value) {
    check(1);
    data_.push_back(static_cast<std::byte>(value));
  }

  void append(Bytes data) {
    check(data.size());
    data_.insert(data_.end(), data.begin(), data.end());
  }

  void text(std::string_view value) { append(std::as_bytes(std::span(value))); }

  void big_endian(std::size_t value, unsigned width) {
    check(width);
    const auto pos = size();
    data_.resize(pos + width);
    patch(pos, width, value);
  }

  // DICT and Type 2 have identical encodings for signed 16-bit integers.
  void integer(int n) {
    if (n >= -107 && n <= 107) {
      byte(static_cast<unsigned>(139 + n));
    } else if (n >= -1131 && n <= 1131) {
      const auto delta = static_cast<unsigned>(std::abs(n) - 108);
      byte((n < 0 ? 251U : 247U) + delta / 256);
      byte(delta % 256);
    } else if (std::in_range<std::int16_t>(n)) {
      byte(28);
      big_endian(static_cast<std::uint16_t>(n), 2);
    } else {
      byte(29);  // DICT only.
      big_endian(static_cast<std::uint32_t>(n), 4);
    }
  }

  void op(unsigned code) {
    if (code > 255)
      byte(12);
    byte(code & 255);
  }

  std::size_t pointer(unsigned code) {
    byte(29);
    const auto pos = size();
    big_endian(0, 4);
    op(code);
    return pos;
  }

  void target(std::size_t pos) { patch(pos, 4, size()); }

  void index(std::size_t count, unsigned off_size, auto&& entry) {
    big_endian(count, 2);
    if (!count)
      return;
    byte(off_size);
    const auto offsets = size();
    const auto length = (count + 1) * off_size;
    check(length);
    data_.resize(offsets + length);
    const auto base = size();
    patch(offsets, off_size, 1);
    for (std::size_t i = 0; i < count; ++i) {
      entry(i);
      patch(offsets + (i + 1) * off_size, off_size, size() - base + 1);
    }
  }

  void rewind(std::size_t pos) { data_.resize(pos); }

private:
  FontBytes& data_;
  std::size_t limit_;

  void check(std::size_t count) const {
    if (count > limit_ - size())
      throw Error{ErrorCode::DecompressionLimitExceeded, size(), "CFF subset exceeds byte limit"};
  }

  void patch(std::size_t pos, unsigned width, std::size_t value) {
    while (width) {
      data_[pos + --width] = static_cast<std::byte>(value & 255);
      value >>= 8;
    }
    if (value)
      throw Error{ErrorCode::ContainerLimitExceeded, pos, "CFF offset overflow"};
  }
};

// Re-emit the operations actually executed. This removes global and local
// calls even when their indices are computed or arguments cross calls. Hint
// masks remain byte strings, independent of their resemblance to opcodes.
class CharString final : public content::cff::Type2Sink {
public:
  CharString(Writer& out, int advance, int default_width, int nominal_width)
      : out_(out), start_(out.size()), explicit_width_(advance != default_width) {
    if (explicit_width_)
      out_.integer(advance - nominal_width);
    body_ = out_.size();
  }

  void emit(unsigned op, std::span<const double> args, Bytes mask) override {
    // The deprecated seac form of endchar is illegal in a CID font. Also
    // avoid overflowing a full first operand stack when adding a width.
    if ((op == 14 && !args.empty()) ||
        (out_.size() == body_ && explicit_width_ && args.size() == 48))
      contours_ = true;
    if (contours_)
      return;
    for (const auto arg : args) operand(arg);
    out_.op(op);
    out_.append(mask);
    check();
  }

  void finish(const content::VectorOutline& outline) {
    if (!contours_)
      return;
    // The interpreter has already positioned and bounded both seac parts.
    // Close is implicit and does not reset the Type 2 current point.
    out_.rewind(body_);
    content::Point current;
    auto relative = [&](content::Point p) {
      operand(p.x - current.x);
      operand(p.y - current.y);
      current = p;
    };
    using Kind = content::OutlineOp::Kind;
    for (const auto& op : outline.ops) {
      if (op.kind == Kind::Close)
        continue;
      if (op.kind == Kind::CubicTo) {
        relative(op.c1);
        relative(op.c2);
      }
      relative(op.p);
      out_.op(op.kind == Kind::MoveTo ? 21 : op.kind == Kind::CubicTo ? 8 : 5);
      check();
    }
    out_.op(14);
    check();
  }

private:
  Writer& out_;
  std::size_t start_, body_;
  bool explicit_width_;
  bool contours_ = false;

  void check() const {
    if (out_.size() - start_ > 65535)
      throw Error{ErrorCode::StringLimitExceeded, start_, "Expanded Type 2 CharString too long"};
  }

  void operand(double value) {
    const auto fixed = std::round(value * 65536.0);
    if (!(fixed >= -2147483648.0 && fixed <= 2147483647.0))
      throw Error{ErrorCode::SyntaxError, start_, "Type 2 operand outside signed 16.16 range"};
    if (value == std::trunc(value)) {
      out_.integer(static_cast<int>(value));
    } else {
      out_.byte(255);
      out_.big_endian(static_cast<std::uint32_t>(static_cast<std::int32_t>(fixed)), 4);
    }
  }
};

struct Glyph {
  std::uint16_t gid, advance;
  unsigned fd;
};

struct Dictionary {
  const content::cff::FontDict& source;
  int default_width;
  int nominal_width;
  std::size_t offset = 0;
  std::size_t size = 0;
};

void write_program(Writer& out, const content::cff::Font& font, const FontTables& tables,
                   FontSubset& subset) {
  const Bytes head = tables.at("head"), hmtx = tables.at("hmtx");
  const auto units = u16(head, 18);
  const std::size_t last_metric = u16(tables.at("hhea"), 34) - 1U;
  std::vector<Glyph> glyphs;
  std::vector<Dictionary> dictionaries;
  std::array<unsigned, 256> mapping{};
  auto add = [&](std::uint16_t gid) {
    if (gid >= font.glyphs.size())
      throw Error{ErrorCode::SyntaxError, gid, "Missing CFF CharString"};
    const auto advance = u16(hmtx, 4 * std::min<std::size_t>(gid, last_metric));
    const auto source = font.selectors[gid];
    auto& id = mapping[source];
    if (!id) {
      dictionaries.push_back({font.dictionaries[source], advance, advance});
      id = static_cast<unsigned>(dictionaries.size());
    }
    auto& fd = dictionaries[id - 1];
    // All advances are unsigned 16-bit; a nominal width of 32768 always
    // permits the full range of deltas in signed Type 2 short integers.
    if (!std::in_range<std::int16_t>(advance - fd.nominal_width))
      fd.nominal_width = 32768;
    glyphs.push_back({gid, advance, id - 1});
    subset.widths_em.push_back(static_cast<double>(advance) / units);
    return static_cast<std::uint16_t>(glyphs.size() - 1);
  };
  add(0);  // .notdef
  for (auto& [cp, gid] : subset.unicode_to_code)
    gid = add(gid);  // Unicode aliases still get distinct CIDs.

  // Name + Top DICT + Adobe + Identity, followed by one FontName and
  // Font DICT per retained FD. Match the parser's aggregate INDEX budget.
  if (4 + 2 * dictionaries.size() + glyphs.size() > font.limits.max_container_elements)
    throw Error{ErrorCode::ContainerLimitExceeded, 0, "Too many CFF subset INDEX entries"};

  out.big_endian(0x01000404, 4);  // CFF1 header
  out.index(1, 1, [&](std::size_t) { out.text(subset.base_font); });
  std::size_t charset = 0, charstrings = 0, fd_array = 0, fd_select = 0;
  out.index(1, 2, [&](std::size_t) {
    out.integer(391);
    out.integer(392);
    out.integer(0);
    out.op(0x0c1e);  // ROS must come first
    out.integer(static_cast<int>(glyphs.size()));
    out.op(0x0c22);  // CIDCount
    out.append(font.matrix_entry);
    for (std::size_t i = 0; i < 4; ++i) {
      const auto coord = s16(head, 36 + 2 * i);
      subset.bbox_em[i] = static_cast<double>(coord) / units;
      out.integer(coord);
    }
    out.op(5);
    charset = out.pointer(15);
    charstrings = out.pointer(17);
    fd_array = out.pointer(0x0c24);
    fd_select = out.pointer(0x0c25);
  });
  out.index(2 + dictionaries.size(), 2, [&](std::size_t i) {
    if (i < 2)
      out.text(i ? "Identity" : "Adobe");
    else
      out.text(subset.base_font.substr(0, 57) + "-FD" + std::to_string(i - 2));
  });
  out.big_endian(0, 2);  // Global Subrs INDEX
  out.target(charset);
  if (glyphs.size() > 1) {
    out.byte(2);  // Single consecutive range starting at CID 1
    out.big_endian(1, 2);
    out.big_endian(glyphs.size() - 2, 2);
  } else {
    out.byte(0);
  }
  out.target(fd_select);
  out.byte(0);
  for (auto glyph : glyphs) out.byte(glyph.fd);
  out.target(charstrings);
  auto budget = font.limits.max_content_ops;
  out.index(glyphs.size(), 4, [&](std::size_t i) {
    const auto glyph = glyphs[i];
    const auto& fd = dictionaries[glyph.fd];
    CharString program(out, glyph.advance, fd.default_width, fd.nominal_width);
    auto outline = font.interpret(glyph.gid, budget, &program);
    if (!outline)
      throw outline.error();
    program.finish(outline.value());
  });

  for (auto& fd : dictionaries) {
    fd.offset = out.size();
    for (auto entry : fd.source.hints) out.append(entry);
    out.integer(fd.default_width);
    out.op(20);
    out.integer(fd.nominal_width);
    out.op(21);
    fd.size = out.size() - fd.offset;
  }
  out.target(fd_array);
  out.index(dictionaries.size(), 3, [&](std::size_t i) {
    const auto& fd = dictionaries[i];
    out.integer(393 + static_cast<int>(i));
    out.op(0x0c26);  // FontName
    out.append(fd.source.matrix_entry);
    out.integer(static_cast<int>(fd.size));
    out.integer(static_cast<int>(fd.offset));
    out.op(18);
  });
}

}  // namespace

Result<void> subset_cff_font(const FontTables& tables, FontSubset& subset,
                             const SecurityLimits& limits) {
  // Index views borrow the table for just this call. No second copy of a
  // large CJK font, or any references to it in the completed PDF.
  content::cff::Font font({}, tables.at("CFF "), limits);
  if (auto parsed = font.parse(); !parsed)
    return parsed.error();
  Writer out(subset.bytes, std::min<std::size_t>(limits.max_decompressed_bytes, 0x7fffffff));
  try {
    write_program(out, font, tables, subset);
  } catch (const Error& error) {
    return error;
  }
  subset.cff = true;
  return {};
}

}  // namespace vellum::doc::detail
