#pragma once

#include <algorithm>
#include <array>
#include <utility>

#include "vellum/content/vector_font.hpp"
#include "vellum/core/byte_reader.hpp"

namespace vellum::content::cff {

using Bytes = std::span<const std::byte>;
using Index = std::vector<Bytes>;

// CFF DICT and Type 2 share compact integers, but use different encodings
// for long integers, decimal fractions and fixed-point values.
std::optional<double> number(ByteReader& reader, std::uint8_t first, bool dict);

struct FontDict {
  Matrix3x2 matrix;
  Index subrs;
  Bytes matrix_entry;
  Index hints;
};

// Optional subset writer. Called only for stack-clearing operators, after
// Type 2 has resolved subroutines, arithmetic, widths and hint-mask lengths.
struct Type2Sink {
  virtual ~Type2Sink() = default;
  virtual void emit(unsigned op, std::span<const double> args, Bytes mask) = 0;
};

class Font final : public VectorFont {
public:
  Font(std::shared_ptr<const std::vector<std::byte>> owner, Bytes table, SecurityLimits bounds)
      : storage(std::move(owner)), data(table), limits(bounds) {}
  Font(const Font&) = delete;
  Font& operator=(const Font&) = delete;
  Result<void> parse();

  Matrix3x2 font_matrix() const noexcept override { return matrix; }
  Matrix3x2 glyph_matrix(std::uint32_t gid) const noexcept override {
    return gid < selectors.size() ? dictionaries[selectors[gid]].matrix : matrix;
  }
  Rect bbox() const noexcept override { return box; }
  std::string_view builtin_encoding(std::uint8_t code) const noexcept override {
    return encoding[code];
  }
  std::optional<std::uint16_t> name_to_gid(std::string_view name) const noexcept override {
    auto it = std::ranges::lower_bound(gids, name, {}, &decltype(gids)::value_type::first);
    if (it != gids.end() && it->first == name) {
      return it->second;
    }
    return {};
  }
  std::uint16_t cid_to_gid(std::uint32_t cid) const noexcept override {
    if (cids.empty()) {
      return VectorFont::cid_to_gid(cid);
    }
    auto it = std::ranges::lower_bound(cids, cid, {}, &decltype(cids)::value_type::first);
    return it != cids.end() && it->first == cid ? it->second : 0;
  }
  Result<VectorOutline> glyph_outline(std::uint32_t gid) const override;
  Result<VectorOutline> interpret(std::uint32_t gid, std::size_t& budget, Type2Sink* sink) const;

  // All INDEX and custom name views refer to this immutable buffer.
  const std::shared_ptr<const std::vector<std::byte>> storage;
  const Bytes data;
  const SecurityLimits limits;
  Matrix3x2 matrix;
  Bytes matrix_entry;
  Rect box;
  Index glyphs;
  Index globals;
  std::vector<FontDict> dictionaries;
  std::vector<std::uint8_t> selectors;
  std::vector<std::pair<std::uint16_t, std::uint16_t>> cids;
  std::vector<std::pair<std::string_view, std::uint16_t>> gids;
  std::array<std::string_view, 256> encoding{};
};

}  // namespace vellum::content::cff
