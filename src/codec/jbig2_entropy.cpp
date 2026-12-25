#include "jbig2_entropy.hpp"

#include <algorithm>

namespace vellum::codec::jbig2 {

std::uint32_t Reader::bits(unsigned n) {
  if (n > 32) {
    throw Error{ErrorCode::CodecError, pos_, "Invalid JBIG2 bit width"};
  }
  while (left_ < n) {
    if (pos_ == input_.size()) {
      throw Error{ErrorCode::CodecError, pos_, "Truncated JBIG2 bitstream"};
    }
    buffer_ = (buffer_ << 8) | std::to_integer<unsigned>(input_[pos_++]);
    left_ += 8;
  }
  left_ -= n;
  return static_cast<std::uint32_t>((buffer_ >> left_) & ((std::uint64_t{1} << n) - 1));
}

Bytes Reader::take(std::size_t size) {
  if (size > remaining()) {
    throw Error{ErrorCode::CodecError, pos_, "Truncated JBIG2 data"};
  }
  align();
  const auto chunk = rest().first(size);
  pos_ += size;
  return chunk;
}

std::optional<std::int64_t> MQ::integer(IntContext& contexts) {
  // A.2. PREV retains a leading one and the most recent eight decisions.
  unsigned prev = 1;
  auto next = [&]() {
    const unsigned decision = bit(contexts[prev]);
    prev = (prev & 256U) | ((prev << 1) & 511U) | decision;
    return decision;
  };
  constexpr unsigned widths[] = {2, 4, 6, 8, 12, 32};
  constexpr unsigned bases[] = {0, 4, 20, 84, 340, 4436};
  const bool negative = next() != 0;
  unsigned group = 0;
  while (group < 5 && next()) {
    ++group;
  }
  std::int64_t value = 0;
  for (unsigned i = 0; i < widths[group]; ++i) {
    value = (value << 1) | next();
  }
  value += bases[group];
  if (negative && !value) {
    return std::nullopt;
  }
  return negative ? -value : value;
}

std::uint32_t MQ::id(std::span<Context> contexts, unsigned width) {
  // A.3. IAID uses the entire prefix, including its leading one.
  if (!width) {
    return 0;
  }
  if (width > 32 || contexts.size() < (std::uint64_t{1} << width)) {
    throw Error{ErrorCode::CodecError, position(), "Invalid JBIG2 IAID context size"};
  }
  std::uint64_t prev = 1;
  for (unsigned i = 0; i < width; ++i) {
    prev = (prev << 1) | bit(contexts[static_cast<std::size_t>(prev)]);
  }
  return static_cast<std::uint32_t>(prev - (std::uint64_t{1} << width));
}

// B.3. Store canonical prefixes by length and in transmission order within
// each length. A prefix length of zero removes the corresponding line.
Huffman::Huffman(std::span<const Line> lines) {
  std::array<std::size_t, 256> offsets{};
  for (const auto& line : lines) {
    if (line.prefix) {
      ++offsets[line.prefix];
    }
  }
  std::size_t total = 0;
  std::size_t open = 1;
  for (std::size_t len = 1; len < offsets.size(); ++len) {
    const auto count = offsets[len];
    // Saturating at the line count handles even 255-bit custom prefixes.
    open = std::min(open * 2, lines.size());
    if (count > open) {
      throw Error{ErrorCode::CodecError, 0, "Oversubscribed JBIG2 Huffman table"};
    }
    open -= count;
    if (count) {
      counts_.resize(len);
      counts_.back() = count;
      offsets[len] = total;
      total += count;
    }
  }
  if (!total) {
    throw Error{ErrorCode::CodecError, 0, "Empty JBIG2 Huffman table"};
  }
  lines_.resize(total);
  for (const auto& line : lines) {
    if (line.prefix) {
      lines_[offsets[line.prefix]++] = line;
    }
  }
}

std::optional<std::int64_t> Huffman::read(Reader& in) const {
  std::size_t first = 0;
  std::size_t rank = 0;
  for (const auto count : counts_) {
    rank = (rank << 1) | in.bits(1);
    if (rank < count) {
      const auto& line = lines_[first + rank];
      if (line.kind == Oob) {
        return std::nullopt;
      }
      const std::int64_t extra = in.bits(line.suffix);
      return line.kind == Lower ? line.base - extra : line.base + extra;
    }
    // Remaining canonical codes descend from the still-unassigned prefixes.
    // If even a suffix of all zeros would miss the table, stop immediately.
    rank -= count;
    first += count;
    if (rank >= lines_.size() - first) {
      break;
    }
  }
  throw Error{ErrorCode::CodecError, in.position(), "Invalid JBIG2 Huffman prefix"};
}

Huffman Huffman::custom(Reader& in, std::size_t max_lines) {
  const auto flags = in.u8();
  const unsigned ps = 1 + ((flags >> 1) & 7U);
  const unsigned rs = 1 + ((flags >> 4) & 7U);
  const std::int64_t low = in.i32();
  const std::int64_t high = in.i32();
  if ((flags & 0x80) || low >= high) {
    throw Error{ErrorCode::CodecError, in.position(), "Invalid JBIG2 code table header"};
  }
  const unsigned tail = 2 + (flags & 1U);
  std::vector<Line> lines;
  for (auto base = low; base < high;) {
    if (lines.size() + tail >= max_lines) {
      throw Error{ErrorCode::ContainerLimitExceeded, in.position(), "JBIG2 code table too large"};
    }
    const auto prefix = in.bits(ps);
    const auto suffix = in.bits(rs);
    if (suffix > 32) {
      throw Error{ErrorCode::CodecError, in.position(), "Invalid JBIG2 code table range"};
    }
    lines.push_back({base, prefix, suffix});
    base += std::int64_t{1} << suffix;
  }
  lines.push_back({low - 1, in.bits(ps), 32, Lower});
  lines.push_back({high, in.bits(ps), 32});
  if (flags & 1) {
    lines.push_back({0, in.bits(ps), 0, Oob});
  }
  in.align();
  return Huffman(lines);
}

Huffman Huffman::symbols(Reader& in, std::size_t count) {
  // 7.4.3.1.7. The 35-entry run table encodes the symbol ID code lengths.
  std::array<Line, 35> codes{};
  for (unsigned i = 0; i < codes.size(); ++i) {
    codes[i] = {i, in.bits(4), 0};
  }
  const Huffman runs(codes);
  std::vector<Line> lines;
  while (lines.size() < count) {
    unsigned length = static_cast<unsigned>(*runs.read(in));
    std::size_t repeat = 1;
    if (length == 32) {
      if (lines.empty()) {
        throw Error{ErrorCode::CodecError, in.position(), "No previous JBIG2 symbol code length"};
      }
      length = lines.back().prefix;
      repeat = 3 + in.bits(2);
    } else if (length >= 33) {
      repeat = length == 33 ? 3 + in.bits(3) : 11 + in.bits(7);
      length = 0;
    }
    if (repeat > count - lines.size()) {
      throw Error{ErrorCode::CodecError, in.position(), "JBIG2 symbol code run exceeds table"};
    }
    for (std::size_t i = 0; i < repeat; ++i) {
      lines.push_back({static_cast<std::int64_t>(lines.size()), length, 0});
    }
  }
  in.align();
  return Huffman(lines);
}

const Huffman& Huffman::standard(unsigned number) {
  // T.88, Tables B.1 through B.15. Each entry describes the range base,
  // prefix length, suffix length and (for special lines) the range kind.
  // clang-format off
  static constexpr Line b1[] = {
      {0, 1, 4}, {16, 2, 8}, {272, 3, 16}, {65808, 3, 32}};
  static constexpr Line b2[] = {
      {0, 1, 0}, {1, 2, 0}, {2, 3, 0}, {3, 4, 3}, {11, 5, 6}, {75, 6, 32}, {0, 6, 0, Oob}};
  static constexpr Line b3[] = {
      {-256, 8, 8}, {0, 1, 0}, {1, 2, 0}, {2, 3, 0}, {3, 4, 3}, {11, 5, 6},
      {-257, 8, 32, Lower}, {75, 7, 32}, {0, 6, 0, Oob}};
  static constexpr Line b4[] = {
      {1, 1, 0}, {2, 2, 0}, {3, 3, 0}, {4, 4, 3}, {12, 5, 6}, {76, 5, 32}};
  static constexpr Line b5[] = {
      {-255, 7, 8}, {1, 1, 0}, {2, 2, 0}, {3, 3, 0}, {4, 4, 3}, {12, 5, 6},
      {-256, 7, 32, Lower}, {76, 6, 32}};
  static constexpr Line b6[] = {
      {-2048, 5, 10}, {-1024, 4, 9}, {-512, 4, 8}, {-256, 4, 7}, {-128, 5, 6}, {-64, 5, 5},
      {-32, 4, 5}, {0, 2, 7}, {128, 3, 7}, {256, 3, 8}, {512, 4, 9}, {1024, 4, 10},
      {-2049, 6, 32, Lower}, {2048, 6, 32}};
  static constexpr Line b7[] = {
      {-1024, 4, 9}, {-512, 3, 8}, {-256, 4, 7}, {-128, 5, 6}, {-64, 5, 5}, {-32, 4, 5},
      {0, 4, 5}, {32, 5, 5}, {64, 5, 6}, {128, 4, 7}, {256, 3, 8}, {512, 3, 9}, {1024, 3, 10},
      {-1025, 5, 32, Lower}, {2048, 5, 32}};
  static constexpr Line b8[] = {
      {-15, 8, 3}, {-7, 9, 1}, {-5, 8, 1}, {-3, 9, 0}, {-2, 7, 0}, {-1, 4, 0}, {0, 2, 1},
      {2, 5, 0}, {3, 6, 0}, {4, 3, 4}, {20, 6, 1}, {22, 4, 4}, {38, 4, 5}, {70, 5, 6},
      {134, 5, 7}, {262, 6, 7}, {390, 7, 8}, {646, 6, 10},
      {-16, 9, 32, Lower}, {1670, 9, 32}, {0, 2, 0, Oob}};
  static constexpr Line b9[] = {
      {-31, 8, 4}, {-15, 9, 2}, {-11, 8, 2}, {-7, 9, 1}, {-5, 7, 1}, {-3, 4, 1}, {-1, 3, 1},
      {1, 3, 1}, {3, 5, 1}, {5, 6, 1}, {7, 3, 5}, {39, 6, 2}, {43, 4, 5}, {75, 4, 6},
      {139, 5, 7}, {267, 5, 8}, {523, 6, 8}, {779, 7, 9}, {1291, 6, 11},
      {-32, 9, 32, Lower}, {3339, 9, 32}, {0, 2, 0, Oob}};
  static constexpr Line b10[] = {
      {-21, 7, 4}, {-5, 8, 0}, {-4, 7, 0}, {-3, 5, 0}, {-2, 2, 2}, {2, 5, 0}, {3, 6, 0},
      {4, 7, 0}, {5, 8, 0}, {6, 2, 6}, {70, 5, 5}, {102, 6, 5}, {134, 6, 6}, {198, 6, 7},
      {326, 6, 8}, {582, 6, 9}, {1094, 6, 10}, {2118, 7, 11},
      {-22, 8, 32, Lower}, {4166, 8, 32}, {0, 2, 0, Oob}};
  static constexpr Line b11[] = {
      {1, 1, 0}, {2, 2, 1}, {4, 4, 0}, {5, 4, 1}, {7, 5, 1}, {9, 5, 2}, {13, 6, 2},
      {17, 7, 2}, {21, 7, 3}, {29, 7, 4}, {45, 7, 5}, {77, 7, 6}, {141, 7, 32}};
  static constexpr Line b12[] = {
      {1, 1, 0}, {2, 2, 0}, {3, 3, 1}, {5, 5, 0}, {6, 5, 1}, {8, 6, 1}, {10, 7, 0},
      {11, 7, 1}, {13, 7, 2}, {17, 7, 3}, {25, 7, 4}, {41, 8, 5}, {73, 8, 32}};
  static constexpr Line b13[] = {
      {1, 1, 0}, {2, 3, 0}, {3, 4, 0}, {4, 5, 0}, {5, 4, 1}, {7, 3, 3}, {15, 6, 1},
      {17, 6, 2}, {21, 6, 3}, {29, 6, 4}, {45, 6, 5}, {77, 7, 6}, {141, 7, 32}};
  static constexpr Line b14[] = {
      {-2, 3, 0}, {-1, 3, 0}, {0, 1, 0}, {1, 3, 0}, {2, 3, 0}};
  static constexpr Line b15[] = {
      {-24, 7, 4}, {-8, 6, 2}, {-4, 5, 1}, {-2, 4, 0}, {-1, 3, 0}, {0, 1, 0},
      {1, 3, 0}, {2, 4, 0}, {3, 5, 1}, {5, 6, 2}, {9, 7, 4},
      {-25, 7, 32, Lower}, {25, 7, 32}};
  // clang-format on
  static const Huffman tables[] = {Huffman(b1),  Huffman(b2),  Huffman(b3),  Huffman(b4),
                                   Huffman(b5),  Huffman(b6),  Huffman(b7),  Huffman(b8),
                                   Huffman(b9),  Huffman(b10), Huffman(b11), Huffman(b12),
                                   Huffman(b13), Huffman(b14), Huffman(b15)};
  if (!number || number > std::size(tables)) {
    throw Error{ErrorCode::CodecError, 0, "Invalid JBIG2 standard table number"};
  }
  return tables[number - 1];
}

}  // namespace vellum::codec::jbig2
