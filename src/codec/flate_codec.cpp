#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>

#include "codec_limits.hpp"
#include "framed_codec.hpp"
#include "vellum/codec/codec.hpp"
#include "vellum/codec/predictor.hpp"
#include "vellum/core/byte_reader.hpp"

namespace vellum::codec {
namespace {

using Bytes = std::vector<std::byte>;
using View = std::span<const std::byte>;

std::uint32_t adler32(View input) {
  std::uint32_t a = 1;
  std::uint32_t b = 0;
  while (!input.empty()) {
    // 5552 maximal bytes, starting at 65520, still fit both sums in 32 bits.
    const auto chunk = input.first(std::min<std::size_t>(input.size(), 5552));
    // Accumulate independent columns so the compiler can vectorize both
    // sums. In a group of 16 bytes, column i contributes to b 16-i times,
    // then 16 more times for every subsequent group.
    constexpr std::size_t lanes = 16;
    const auto complete = chunk.size() / lanes * lanes;
    std::array<std::uint32_t, lanes> sums{}, prefixes{};
    for (std::size_t start = 0; start < complete; start += lanes) {
      for (std::size_t i = 0; i < lanes; ++i) {
        sums[i] += std::to_integer<unsigned>(chunk[start + i]);
        prefixes[i] += sums[i];
      }
    }
    b += a * static_cast<unsigned>(complete);
    for (unsigned i = 0; i < lanes; ++i) {
      a += sums[i];
      b += static_cast<unsigned>(lanes) * prefixes[i] - i * sums[i];
    }
    for (const auto byte : chunk.subspan(complete)) {
      a += std::to_integer<unsigned>(byte);
      b += a;
    }
    a %= 65521U;
    b %= 65521U;
    input = input.subspan(chunk.size());
  }
  return (b << 16U) | a;
}

// RFC 1951 section 3.2.5. A length of 258 has its own code, 285.
struct Range {
  unsigned base;
  unsigned extra;
};

constexpr std::array<Range, 29> kLengths{{
    {3, 0},  {4, 0},  {5, 0},  {6, 0},   {7, 0},   {8, 0},   {9, 0},   {10, 0},  {11, 1},  {13, 1},
    {15, 1}, {17, 1}, {19, 2}, {23, 2},  {27, 2},  {31, 2},  {35, 3},  {43, 3},  {51, 3},  {59, 3},
    {67, 4}, {83, 4}, {99, 4}, {115, 4}, {131, 5}, {163, 5}, {195, 5}, {227, 5}, {258, 0},
}};
constexpr std::array<Range, 30> kDistances{{
    {1, 0},     {2, 0},     {3, 0},     {4, 0},      {5, 1},      {7, 1},
    {9, 2},     {13, 2},    {17, 3},    {25, 3},     {33, 4},     {49, 4},
    {65, 5},    {97, 5},    {129, 6},   {193, 6},    {257, 7},    {385, 7},
    {513, 8},   {769, 8},   {1025, 9},  {1537, 9},   {2049, 10},  {3073, 10},
    {4097, 11}, {6145, 11}, {8193, 12}, {12289, 12}, {16385, 13}, {24577, 13},
}};

// One 64-bit lookahead holds an entire length/distance pair, even at bit 7
// (15 + 5 + 15 + 13 bits). Only consume() advances the byte cursor, so
// lookahead into the zlib trailer or following PDF tokens never eats either.
struct BitReader {
  ByteReader bytes;
  unsigned offset = 0;

  std::size_t position() const { return bytes.position() + (offset != 0); }

  std::uint64_t peek() const {
    std::uint64_t buffer = 0;
    if constexpr (std::endian::native == std::endian::little) {
      if (bytes.remaining() >= sizeof(buffer)) {
        std::memcpy(&buffer, bytes.data().data() + bytes.position(), sizeof(buffer));
        return buffer >> offset;
      }
    }
    const auto n = std::min(bytes.remaining(), sizeof(buffer));
    for (std::size_t i = 0; i < n; ++i) {
      buffer |= std::to_integer<std::uint64_t>(bytes.data()[bytes.position() + i]) << (8 * i);
    }
    return buffer >> offset;
  }

  bool consume(unsigned count) {
    const auto end = offset + count;
    if ((end + 7) / 8 > bytes.remaining()) {
      return false;
    }
    bytes.skip(end / 8);
    offset = end % 8;
    return true;
  }

  std::optional<unsigned> read(unsigned count) {
    const auto value = static_cast<unsigned>(peek()) & ((1U << count) - 1U);
    if (!consume(count)) {
      return std::nullopt;
    }
    return value;
  }

  void align() {
    bytes.seek(position());
    offset = 0;
  }
};

constexpr unsigned reverse_bits(unsigned code, unsigned length) {
  unsigned reversed = 0;
  for (unsigned i = 0; i < length; ++i) {
    reversed = (reversed << 1U) | (code & 1U);
    code >>= 1U;
  }
  return reversed;
}

struct Huffman {
  static constexpr unsigned primary_bits = 10;
  enum class Alphabet { CodeLengths, Literals, Distances };

  // Fold the RFC length/distance ranges into each lookup. Literal values
  // and EOB retain their codes, while match lengths are biased by 256.
  struct Entry {
    std::uint16_t base;
    std::uint8_t length;
    std::uint8_t extra;

    unsigned bits() const { return static_cast<unsigned>(length) + extra; }
    unsigned value(std::uint64_t buffer) const {
      return base + (static_cast<unsigned>(buffer >> length) & ((1U << extra) - 1U));
    }
  };

  static constexpr Entry entry_for(Alphabet kind, unsigned symbol, unsigned length) {
    Range range{symbol, 0};
    if (kind == Alphabet::Distances) {
      if (symbol >= kDistances.size()) {
        return {};  // Reserved fixed codes 30 and 31.
      }
      range = kDistances[symbol];
    } else if (kind == Alphabet::Literals && symbol > 256) {
      if (symbol > 285) {
        return {};  // Reserved fixed codes 286 and 287.
      }
      range = kLengths[symbol - 257];
      range.base += 256;
    }
    return {static_cast<std::uint16_t>(range.base), static_cast<std::uint8_t>(length),
            static_cast<std::uint8_t>(range.extra)};
  }

  std::array<Entry, 1U << primary_bits> primary{};
  std::array<unsigned, 16> counts{};
  std::array<unsigned, 16> first{};
  std::array<unsigned, 16> offsets{};
  std::array<Entry, 288> symbols{};
  unsigned longest = 0;

  constexpr bool build(std::span<const unsigned> lengths, Alphabet kind) {
    if (lengths.size() > symbols.size()) {
      return false;
    }
    counts.fill(0);
    primary.fill({});
    longest = 0;
    for (const auto length : lengths) {
      if (length >= counts.size()) {
        return false;
      }
      if (length != 0) {
        ++counts[length];
        longest = std::max(longest, length);
      }
    }
    unsigned slots = 1;
    for (unsigned n = 1; n <= longest; ++n) {
      slots *= 2;
      if (counts[n] > slots) {
        return false;
      }
      slots -= counts[n];
      first[n] = (first[n - 1] + counts[n - 1]) * 2;
      offsets[n] = offsets[n - 1] + counts[n - 1];
    }
    // A lone one-bit code is legal, as is an empty distance alphabet when
    // there are no matches. A literal alphabet must also contain EOB.
    if (slots != 0 && (kind == Alphabet::CodeLengths || longest > 1)) {
      return false;
    }
    auto next = offsets;
    for (unsigned symbol = 0; symbol < lengths.size(); ++symbol) {
      const auto length = lengths[symbol];
      if (length != 0) {
        const auto index = next[length]++;
        const auto entry = entry_for(kind, symbol, length);
        symbols[index] = entry;
        if (length <= primary_bits) {
          // Codes are sent MSB first. Replicate over all possible lookahead bits.
          const auto code = first[length] + index - offsets[length];
          for (auto i = reverse_bits(code, length); i < primary.size(); i += 1U << length) {
            primary[i] = entry;
          }
        }
      }
    }
    return true;
  }

  Entry lookup_long(unsigned buffer) const {
    // Canonical codes of a given length are consecutive in symbol order.
    const auto code = reverse_bits(buffer, longest);
    for (unsigned n = primary_bits + 1; n <= longest; ++n) {
      const auto index = (code >> (longest - n)) - first[n];
      if (index < counts[n]) {
        return symbols[offsets[n] + index];
      }
    }
    return {};
  }

  Entry lookup(std::uint64_t buffer) const {
    const auto entry = primary[buffer & (primary.size() - 1)];
    if (!entry.length) [[unlikely]] {
      return lookup_long(static_cast<unsigned>(buffer));
    }
    return entry;
  }
};

struct Tables {
  Huffman literals;
  Huffman distances;
};

struct Code {
  unsigned value;
  unsigned width;
};

constexpr Code fixed_code(unsigned symbol) {
  if (symbol <= 143) {
    return {0x30U + symbol, 8};
  }
  if (symbol <= 255) {
    return {0x190U + symbol - 144, 9};
  }
  if (symbol <= 279) {
    return {symbol - 256, 7};
  }
  return {0xc0U + symbol - 280, 8};
}

constexpr Tables kFixed = [] {
  Tables tables;
  std::array<unsigned, 288> literals{};
  for (unsigned i = 0; i < literals.size(); ++i) {
    literals[i] = fixed_code(i).width;
  }
  std::array<unsigned, 32> distances{};
  distances.fill(5);
  tables.literals.build(literals, Huffman::Alphabet::Literals);
  tables.distances.build(distances, Huffman::Alphabet::Distances);
  return tables;
}();

bool read_dynamic_tables(BitReader& bits, Tables& tables) {
  const auto header = bits.read(14);
  if (!header) {
    return false;
  }
  const unsigned hlit = 257 + (*header & 31U);
  const unsigned hdist = 1 + ((*header >> 5U) & 31U);
  const unsigned hclen = 4 + (*header >> 10U);
  if (hlit > 286 || hdist > 30) {
    return false;
  }

  constexpr std::array<unsigned, 19> order{16, 17, 18, 0, 8,  7, 9,  6, 10, 5,
                                           11, 4,  12, 3, 13, 2, 14, 1, 15};
  std::array<unsigned, 19> widths{};
  for (unsigned i = 0; i < hclen; ++i) {
    const auto width = bits.read(3);
    if (!width) {
      return false;
    }
    widths[order[i]] = *width;
  }
  Huffman alphabet;
  if (!alphabet.build(widths, Huffman::Alphabet::CodeLengths)) {
    return false;
  }

  // Repeats can straddle the boundary between literal and distance lengths.
  std::array<unsigned, 286 + 30> lengths{};
  unsigned i = 0;
  while (i < hlit + hdist) {
    const auto entry = alphabet.lookup(bits.peek());
    const auto symbol = entry.base;
    if (!entry.length || !bits.consume(entry.length) || (symbol == 16 && i == 0)) {
      return false;
    }
    if (symbol < 16) {
      lengths[i++] = symbol;
      continue;
    }
    const auto extra = bits.read(symbol == 16 ? 2U : symbol == 17 ? 3U : 7U);
    if (!extra) {
      return false;
    }
    const unsigned count = *extra + (symbol == 18 ? 11U : 3U);
    if (count > hlit + hdist - i) {
      return false;
    }
    const unsigned value = symbol == 16 ? lengths[i - 1] : 0;
    std::fill_n(lengths.begin() + i, count, value);
    i += count;
  }
  const std::span all(lengths);
  return lengths[256] != 0 && tables.literals.build(all.first(hlit), Huffman::Alphabet::Literals) &&
         tables.distances.build(all.subspan(hlit, hdist), Huffman::Alphabet::Distances);
}

Error output_exceeded(const BitReader& bits) {
  return Error{ErrorCode::DecompressionLimitExceeded, bits.position(),
               "FlateDecode exceeded output budget"};
}

// Grow in chunks to avoid a vector resize (and zero fill) for every match.
// Only the prefix [0, size) can be referenced by a distance code.
struct Output {
  std::size_t limit;
  std::size_t encoded_size;  // Zero when probing a prefix inside PDF content.
  std::size_t size = 0;
  Bytes data{};

  std::byte* append(unsigned count, const BitReader& bits) {
    if (count > limit - size) {
      return nullptr;
    }
    if (size + count > data.size()) [[unlikely]] {
      const auto chunk = std::clamp<std::size_t>(size, 1024, 65536);
      const auto next = size + std::min(limit - size, std::max<std::size_t>(count, chunk));
      // For highly compressed images avoid repeatedly moving tens of MiB.
      // Estimate only after a full MiB of output, cap speculative growth,
      // and never let a size hint affect the accessible history.
      constexpr std::size_t mib = 1024 * 1024;
      if (encoded_size && next > data.capacity() && size >= mib && size < 64 * mib) {
        const auto consumed = bits.position();
        const auto ratio = size / consumed;
        if (ratio >= 32) {
          const auto cap = std::min({limit, 8 * size, 64 * mib});
          const auto projected = ratio * std::min(encoded_size, cap / ratio);
          const auto estimate = std::min(cap, std::bit_ceil(projected));
          if (estimate > 2 * size) {
            data.reserve(estimate);
          }
        }
      }
      data.resize(next);
    }
    auto* dst = data.data() + size;
    size += count;
    return dst;
  }
};

Result<void> inflate_stored(BitReader& bits, Output& out) {
  bits.align();
  const auto len = bits.read(16);
  const auto nlen = bits.read(16);
  if (!len || !nlen || (*len ^ *nlen) != 0xffffU) {
    return Error{ErrorCode::CodecError, bits.bytes.position(), "Invalid DEFLATE LEN/NLEN"};
  }
  const auto bytes = bits.bytes.read_slice(*len);
  if (!bytes) {
    return Error{ErrorCode::CodecError, bits.bytes.position(), "Truncated DEFLATE stored block"};
  }
  if (*len) {
    auto* dst = out.append(*len, bits);
    if (!dst) {
      return output_exceeded(bits);
    }
    std::memcpy(dst, bytes->data(), *len);
  }
  return {};
}

Result<void> inflate_codes(BitReader& bits, const Tables& tables, Output& out, unsigned window) {
  for (;;) {
    const auto buffer = bits.peek();
    const auto literal = tables.literals.lookup(buffer);
    if (!literal.length) {
      return Error{ErrorCode::CodecError, bits.position(), "Invalid DEFLATE literal/length"};
    }
    if (literal.base <= 256) {
      if (!bits.consume(literal.length)) {
        return Error{ErrorCode::CodecError, bits.position(), "Truncated DEFLATE literal/EOB"};
      }
      if (literal.base == 256) {
        return {};
      }
      auto* dst = out.append(1, bits);
      if (!dst) {
        return output_exceeded(bits);
      }
      *dst = static_cast<std::byte>(literal.base);
      continue;
    }
    const auto count = literal.value(buffer) - 256;
    const auto rest = buffer >> literal.bits();
    const auto distance = tables.distances.lookup(rest);
    if (!distance.length || !bits.consume(literal.bits() + distance.bits())) {
      return Error{ErrorCode::CodecError, bits.position(), "Invalid DEFLATE match"};
    }
    const auto dist = distance.value(rest);
    if (dist > out.size || dist > window) {
      return Error{ErrorCode::CodecError, bits.position(), "Invalid DEFLATE distance"};
    }
    auto* dst = out.append(count, bits);
    if (!dst) {
      return output_exceeded(bits);
    }
    if (count <= 8 && dist >= 8 && out.data.size() - out.size >= 8 - count) {
      // A single word copy for short matches. The check covers all eight
      // bytes within the bounded allocation, and only count become readable.
      std::memcpy(dst, dst - dist, 8);
    } else if (dist >= count) {
      std::memcpy(dst, dst - dist, count);
    } else if (dist == 1) {
      std::memset(dst, std::to_integer<int>(dst[-1]), count);
    } else {
      // Seed one period, then double the initialized prefix. Each individual
      // copy is disjoint even though the complete LZ77 match overlaps.
      std::memcpy(dst, dst - dist, dist);
      for (auto written = dist; written < count; written *= 2) {
        std::memcpy(dst + written, dst, std::min(written, count - written));
      }
    }
  }
}

Result<Bytes> inflate(View input, const SecurityLimits& limits, std::size_t* consumed) {
  BitReader bits{ByteReader(input)};
  const auto cmf = bits.read(8);
  const auto flg = bits.read(8);
  if (!cmf || !flg || (*cmf & 15U) != 8 || (*cmf >> 4U) > 7 || (*cmf * 256 + *flg) % 31 != 0 ||
      (*flg & 32U) != 0) {
    return Error{ErrorCode::CodecError, 0, "Invalid or unsupported zlib header"};
  }
  const unsigned window = 1U << (8 + (*cmf >> 4U));
  Output out{detail::output_limit(input.size(), limits), consumed ? 0 : input.size()};
  if (!consumed && input.size() >= 32768) {
    out.data.reserve(std::min(out.limit, 2 * std::min<std::size_t>(input.size(), 1024 * 1024)));
  }
  bool final = false;
  while (!final) {
    const auto header = bits.read(3);
    if (!header || (*header >> 1U) == 3) {
      return Error{ErrorCode::CodecError, bits.position(), "Invalid DEFLATE block header"};
    }
    final = (*header & 1U) != 0;
    const auto type = *header >> 1U;
    Result<void> status;
    if (type == 0) {
      status = inflate_stored(bits, out);
    } else if (type == 1) {
      status = inflate_codes(bits, kFixed, out, window);
    } else {
      Tables dynamic;
      if (!read_dynamic_tables(bits, dynamic)) {
        return Error{ErrorCode::CodecError, bits.position(), "Invalid DEFLATE Huffman tables"};
      }
      status = inflate_codes(bits, dynamic, out, window);
    }
    if (!status) {
      return status.error();
    }
  }

  // Some PDF producers omit the trailer entirely. When present, verify it
  // before reversing predictors and ignore any PDF padding after it.
  bits.align();
  out.data.resize(out.size);
  if (consumed || !bits.bytes.at_eof()) {
    const auto trailer = bits.bytes.read_slice(4);
    if (!trailer) {
      return Error{ErrorCode::CodecError, bits.bytes.position(), "Truncated zlib checksum"};
    }
    std::uint32_t checksum = 0;
    for (const auto byte : *trailer) {
      checksum = (checksum << 8U) | std::to_integer<unsigned>(byte);
    }
    if (checksum != adler32(out.data)) {
      return Error{ErrorCode::CodecError, bits.bytes.position() - 4, "Adler-32 mismatch"};
    }
  }
  if (consumed) {
    *consumed = bits.bytes.position();
  }
  return std::move(out.data);
}

struct BitWriter {
  Bytes& out;
  unsigned buffer = 0;
  unsigned pending = 0;

  void write(unsigned value, unsigned count) {
    buffer |= value << pending;
    pending += count;
    while (pending >= 8) {
      out.push_back(static_cast<std::byte>(buffer & 255U));
      buffer >>= 8U;
      pending -= 8;
    }
  }

  void align() {
    if (pending != 0) {
      write(0, 8 - pending);
    }
  }

  void fixed(unsigned symbol) {
    static constexpr auto codes = [] {
      std::array<Code, 288> result{};
      for (unsigned i = 0; i < result.size(); ++i) {
        const auto code = fixed_code(i);
        result[i] = {reverse_bits(code.value, code.width), code.width};
      }
      return result;
    }();
    write(codes[symbol].value, codes[symbol].width);
  }
};

struct Match {
  unsigned length = 0;
  unsigned distance = 0;
};

// Each hash bucket links recent positions with the same three-byte prefix
// hash. Keep the history across blocks, including blocks ultimately stored.
class MatchFinder {
public:
  explicit MatchFinder(View input)
      : input_(input), heads_(kWindow, kEmpty), previous_(std::min(kWindow, input.size())) {}

  Match find(std::size_t pos, std::size_t end) {
    const auto max_length = static_cast<unsigned>(std::min<std::size_t>(258, end - pos));
    Match best;
    if (max_length >= 3) {
      auto candidate = heads_[hash(pos)];
      const auto* current = input_.data() + pos;
      const auto prefix = max_length >= 4 ? load<std::uint32_t>(current) : 0U;
      // Stop at the nearest full match or after a bounded number of collisions.
      for (unsigned probe = 0; probe < 16 && candidate != kEmpty && pos - candidate <= kWindow;
           ++probe) {
        const auto* past = input_.data() + candidate;
        if (max_length >= 4 && load<std::uint32_t>(past) == prefix) {
          unsigned length = 4;
          while (length + 8 <= max_length) {
            const auto diff =
                load<std::uint64_t>(current + length) ^ load<std::uint64_t>(past + length);
            if (diff) {
              const int equal = std::endian::native == std::endian::little ? std::countr_zero(diff)
                                                                           : std::countl_zero(diff);
              length += static_cast<unsigned>(equal) >> 3;
              break;
            }
            length += 8;
          }
          while (length < max_length && past[length] == current[length]) {
            ++length;
          }
          if (length > best.length) {
            best = {length, static_cast<unsigned>(pos - candidate)};
            if (length == max_length || length >= 64) {
              break;
            }
          }
        } else if (!best.length && std::memcmp(past, current, 3) == 0) {
          best = {3, static_cast<unsigned>(pos - candidate)};
        }
        // For low-entropy residuals, most chains have dozens of entries.
        // Once a match is available prefer a short, nearby distance.
        if (best.length && probe >= 5) {
          break;
        }
        const auto gap = previous_[candidate & kMask];
        if (!gap) {
          break;
        }
        candidate -= gap;
      }
    }
    // Insert after searching so the position exactly 32 KiB back is still valid.
    const auto next = pos + std::max(1U, best.length);
    for (; pos < next && input_.size() - pos >= 3; ++pos) {
      auto& head = heads_[hash(pos)];
      // A gap fits in 16 bits. Zero ends the chain outside the 32 KiB window.
      previous_[pos & kMask] =
          head != kEmpty && pos - head <= kWindow ? static_cast<std::uint16_t>(pos - head) : 0;
      head = pos;
    }
    return best;
  }

private:
  static constexpr std::size_t kWindow = 32768;
  static constexpr std::size_t kMask = kWindow - 1;
  static constexpr std::size_t kEmpty = std::numeric_limits<std::size_t>::max();
  View input_;
  std::vector<std::size_t> heads_;
  std::vector<std::uint16_t> previous_;

  template <typename T>
  static T load(const std::byte* bytes) {
    T word;
    std::memcpy(&word, bytes, sizeof(word));
    return word;
  }

  std::size_t hash(std::size_t pos) const {
    const auto a = std::to_integer<unsigned>(input_[pos]);
    const auto b = std::to_integer<unsigned>(input_[pos + 1]);
    const auto c = std::to_integer<unsigned>(input_[pos + 2]);
    return (((a | (b << 8) | (c << 16)) * 0x9e3779b1U) >> 17) & kMask;
  }
};

template <std::size_t N>
constexpr auto range_indices(std::span<const Range> ranges, unsigned step = 1) {
  std::array<std::uint8_t, N> result{};
  unsigned index = 0;
  for (unsigned i = 0; i < N; ++i) {
    while (index + 1 < ranges.size() && ranges[index + 1].base <= i * step + 1) {
      ++index;
    }
    result[i] = static_cast<std::uint8_t>(index);
  }
  return result;
}

constexpr auto kLengthIndex = range_indices<258>(kLengths);
constexpr auto kNearDistance = range_indices<256>(kDistances);
// At distance 257 and above every range starts on a 128-byte boundary + 1.
constexpr auto kFarDistance = range_indices<256>(kDistances, 128);

void write_fixed(BitWriter& bits, View input, std::size_t pos, std::size_t end,
                 MatchFinder& finder) {
  while (pos < end) {
    const auto match = finder.find(pos, end);
    if (match.length == 0) {
      bits.fixed(std::to_integer<unsigned>(input[pos++]));
      continue;
    }
    const unsigned length = kLengthIndex[match.length - 1];
    bits.fixed(257 + length);
    bits.write(match.length - kLengths[length].base, kLengths[length].extra);
    const auto d = match.distance - 1;
    const unsigned distance = d < 256 ? kNearDistance[d] : kFarDistance[d >> 7];
    bits.write(reverse_bits(distance, 5), 5);
    bits.write(match.distance - kDistances[distance].base, kDistances[distance].extra);
    pos += match.length;
  }
  bits.fixed(256);
}

Result<Bytes> deflate(View input) {
  Bytes out{std::byte{0x78}, std::byte{0x9c}};
  // A fixed block takes at most nine bits per input byte (25 bits for a
  // three-byte match, at most 31 for longer matches) plus framing.
  if (input.size() > out.max_size() || out.max_size() - input.size() < input.size() / 4 + 16) {
    return Error{ErrorCode::CodecError, 0, "Flate input is too large to encode"};
  }
  BitWriter bits{out};
  MatchFinder finder(input);
  std::size_t pos = 0;
  do {
    const auto size = std::min<std::size_t>(65535, input.size() - pos);
    const auto end = pos + size;
    const unsigned final = end == input.size() ? 1U : 0U;
    // Try a fixed block directly in the output. Keep the previous pending
    // bits until we know whether the byte-aligned stored block would be smaller.
    const auto start = out.size();
    BitWriter trial = bits;
    trial.write(2U | final, 3);
    write_fixed(trial, input, pos, end, finder);
    const auto fixed_bytes = out.size() - start + (trial.pending != 0 ? 1U : 0U);
    const auto stored_bytes = size + 4 + (bits.pending + 3 + 7) / 8;
    if (fixed_bytes <= stored_bytes) {
      bits.buffer = trial.buffer;
      bits.pending = trial.pending;
    } else {
      out.resize(start);
      bits.write(final, 3);
      bits.align();
      const auto len = static_cast<unsigned>(size);
      bits.write(len, 16);
      bits.write(len ^ 0xffffU, 16);
      const auto block = input.subspan(pos, size);
      out.insert(out.end(), block.begin(), block.end());
    }
    pos = end;
  } while (pos < input.size());
  bits.align();
  const auto checksum = adler32(input);
  for (unsigned shift : {24U, 16U, 8U, 0U}) {
    bits.write((checksum >> shift) & 255U, 8);
  }
  return out;
}

class FlateCodec final : public detail::FramedCodec {
public:
  std::string_view name() const noexcept override { return "FlateDecode"; }

  Result<Bytes> decode_impl(View input, const cos::CosDict* parms, const SecurityLimits& limits,
                            std::size_t* consumed) const override {
    const auto params = parse_predictor_params(parms);
    if (!params) {
      return params.error();
    }
    auto raw = inflate(input, limits, consumed);
    if (!raw || consumed || params.value().predictor == 1) {
      return raw;
    }
    return decode_predictor(raw.value(), params.value(), limits);
  }

  Result<Bytes> encode(View input, const cos::CosDict* parms) const override {
    const auto params = parse_predictor_params(parms);
    if (!params) {
      return params.error();
    }
    if (params.value().predictor == 1) {
      return deflate(input);
    }
    const auto filtered = encode_predictor(input, params.value());
    if (!filtered) {
      return filtered.error();
    }
    return deflate(filtered.value());
  }
};

}  // namespace

std::shared_ptr<const ICodec> make_flate_codec() {
  return std::make_shared<FlateCodec>();
}

}  // namespace vellum::codec
