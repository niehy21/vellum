#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "ccitt_mmr.hpp"
#include "framed_codec.hpp"

namespace vellum::codec {
namespace {

using Bytes = std::span<const std::byte>;
using Row = std::span<std::byte>;

struct FaxParams {
  std::int64_t k = 0;
  std::size_t columns = 1728;
  std::size_t rows = 0;
  std::size_t damaged_rows = 0;
  bool end_of_line = false;
  bool align = false;
  bool end_of_block = true;
  bool black_is_one = false;

  std::size_t stride() const { return columns / 8 + (columns % 8 != 0); }
};

Result<FaxParams> parse_params(const cos::CosDict* dict) {
  FaxParams p;
  if (!dict) {
    return p;
  }
  auto size = [&](std::string_view key, std::size_t& value) {
    const auto* obj = dict->get(key);
    if (!obj) {
      return true;
    }
    const auto n = obj->as_int();
    if (!n || !std::in_range<std::size_t>(*n)) {
      return false;
    }
    value = static_cast<std::size_t>(*n);
    return true;
  };
  auto flag = [&](std::string_view key, bool& value) {
    const auto* obj = dict->get(key);
    if (!obj) {
      return true;
    }
    const auto b = obj->as_bool();
    if (!b) {
      return false;
    }
    value = *b;
    return true;
  };
  if (const auto* k = dict->get("K")) {
    if (!k->is_int()) {
      return Error{ErrorCode::CodecError, 0, "CCITT /K must be an integer"};
    }
    p.k = *k->as_int();
  }
  if (!size("Columns", p.columns) || !p.columns || !size("Rows", p.rows) ||
      !size("DamagedRowsBeforeError", p.damaged_rows) || !flag("EndOfLine", p.end_of_line) ||
      !flag("EncodedByteAlign", p.align) || !flag("EndOfBlock", p.end_of_block) ||
      !flag("BlackIs1", p.black_is_one)) {
    return Error{ErrorCode::CodecError, 0, "Invalid CCITT fax parameters"};
  }
  return p;
}

// T.4 tables 2 and 3a. Entries 0..63 terminate a run. Entries 64..90
// contribute a multiple of 64 and must be followed by another code.
// clang-format off
constexpr std::string_view kWhite[] = {
    "00110101", "000111",   "0111",     "1000",     "1011",     "1100",     "1110",     "1111",
    "10011",    "10100",    "00111",    "01000",    "001000",   "000011",   "110100",   "110101",
    "101010",   "101011",   "0100111",  "0001100",  "0001000",  "0010111",  "0000011",  "0000100",
    "0101000",  "0101011",  "0010011",  "0100100",  "0011000",  "00000010", "00000011", "00011010",
    "00011011", "00010010", "00010011", "00010100", "00010101", "00010110", "00010111", "00101000",
    "00101001", "00101010", "00101011", "00101100", "00101101", "00000100", "00000101", "00001010",
    "00001011", "01010010", "01010011", "01010100", "01010101", "00100100", "00100101", "01011000",
    "01011001", "01011010", "01011011", "01001010", "01001011", "00110010", "00110011", "00110100",

    "11011",     "10010",     "010111",    "0110111",   "00110110",  "00110111",
    "01100100",  "01100101",  "01101000",  "01100111",  "011001100", "011001101",
    "011010010", "011010011", "011010100", "011010101", "011010110", "011010111",
    "011011000", "011011001", "011011010", "011011011", "010011000", "010011001",
    "010011010", "011000",    "010011011",
};
constexpr std::string_view kBlack[] = {
    "0000110111",   "010",          "11",           "10",
    "011",          "0011",         "0010",         "00011",
    "000101",       "000100",       "0000100",      "0000101",
    "0000111",      "00000100",     "00000111",     "000011000",
    "0000010111",   "0000011000",   "0000001000",   "00001100111",
    "00001101000",  "00001101100",  "00000110111",  "00000101000",
    "00000010111",  "00000011000",  "000011001010", "000011001011",
    "000011001100", "000011001101", "000001101000", "000001101001",
    "000001101010", "000001101011", "000011010010", "000011010011",
    "000011010100", "000011010101", "000011010110", "000011010111",
    "000001101100", "000001101101", "000011011010", "000011011011",
    "000001010100", "000001010101", "000001010110", "000001010111",
    "000001100100", "000001100101", "000001010010", "000001010011",
    "000000100100", "000000110111", "000000111000", "000000100111",
    "000000101000", "000001011000", "000001011001", "000000101011",
    "000000101100", "000001011010", "000001100110", "000001100111",

    "0000001111",    "000011001000",  "000011001001",  "000001011011",
    "000000110011",  "000000110100",  "000000110101",  "0000001101100",
    "0000001101101", "0000001001010", "0000001001011", "0000001001100",
    "0000001001101", "0000001110010", "0000001110011", "0000001110100",
    "0000001110101", "0000001110110", "0000001110111", "0000001010010",
    "0000001010011", "0000001010100", "0000001010101", "0000001011010",
    "0000001011011", "0000001100100", "0000001100101",
};
// Table 3b. Both colors share the additional make-up codes 1792..2560.
constexpr std::string_view kLong[] = {
    "00000001000",  "00000001100",  "00000001101",  "000000010010",
    "000000010011", "000000010100", "000000010101", "000000010110",
    "000000010111", "000000011100", "000000011101", "000000011110", "000000011111",
};
// clang-format on

// Table 4. Vertical mode indices equal the signed displacement plus 3.
constexpr std::string_view kModes[] = {"0000010", "000010",  "010", "1",   "011",
                                       "000011",  "0000011", "001", "0001"};
constexpr unsigned kHorizontal = 7;
constexpr unsigned kPass = 8;
constexpr std::string_view kEol = "000000000001";

class BitReader {
public:
  explicit BitReader(Bytes bytes) : bytes_(bytes) {}

  int bit() {
    if (!left_) {
      if (pos_ == bytes_.size()) {
        return -1;
      }
      bits_ = std::to_integer<unsigned>(bytes_[pos_++]);
      left_ = 8;
    }
    return static_cast<int>((bits_ >> --left_) & 1U);
  }

  std::size_t consumed() const { return pos_; }
  void align() { left_ = 0; }
  bool at_end() const { return pos_ == bytes_.size() && !(bits_ & ((1U << left_) - 1U)); }

  bool take(std::string_view code) {
    auto probe = *this;
    for (char c : code) {
      if (probe.bit() != c - '0') {
        return false;
      }
    }
    *this = probe;
    return true;
  }

  // Accept fill zeros before EOL. On failure leave the next code untouched.
  bool eol() {
    auto probe = *this;
    std::size_t zeros = 0;
    int b;
    while ((b = probe.bit()) == 0) {
      ++zeros;
    }
    if (b != 1 || zeros < 11) {
      return false;
    }
    *this = probe;
    return true;
  }

  bool block_end(std::int64_t k) {
    auto probe = *this;
    if (!probe.eol()) {
      return false;
    }
    // T.6 EOFB is two EOLs. T.4 RTC is six, with a 1D tag on
    // every EOL in mixed mode. Accept untagged RTC there as well.
    auto tagged_probe = probe;
    const bool tagged = k > 0 && tagged_probe.bit() == 1;
    if (tagged) {
      probe = tagged_probe;
    }
    for (int i = 1; i < (k < 0 ? 2 : 6); ++i) {
      if (!probe.eol() || (tagged && probe.bit() != 1)) {
        return false;
      }
    }
    *this = probe;
    return true;
  }

  // Resume *at* the next EOL, so a trailing RTC is still recognizable.
  bool resync() {
    auto start = *this;
    std::size_t zeros = 0;
    for (int b = bit(); b >= 0; b = bit()) {
      if (!b) {
        ++zeros;
      } else if (zeros >= 11) {
        *this = start;
        return true;
      } else {
        zeros = 0;
        start = *this;
      }
    }
    return false;
  }

private:
  Bytes bytes_;
  std::size_t pos_ = 0;
  unsigned bits_ = 0;
  unsigned left_ = 0;
};

// Build compact prefix trees once at compile time from the encoder tables.
struct CodeTree {
  struct Node {
    std::array<unsigned, 2> child{};
    std::optional<unsigned> symbol;
  };
  std::array<Node, 256> nodes{};

  consteval explicit CodeTree(std::span<const std::string_view> codes,
                              std::span<const std::string_view> extra = {}) {
    unsigned next = 1;
    unsigned symbol = 0;
    for (auto table : {codes, extra}) {
      for (auto code : table) {
        unsigned index = 0;
        for (char bit : code) {
          auto& child = nodes[index].child[bit == '1'];
          if (!child) {
            child = next++;
          }
          index = child;
        }
        nodes[index].symbol = symbol++;
      }
    }
  }

  std::optional<unsigned> read(BitReader& in) const {
    unsigned index = 0;
    do {
      const int bit = in.bit();
      if (bit < 0) {
        return std::nullopt;
      }
      index = nodes[index].child[bit == 1];
      if (nodes[index].symbol) {
        return nodes[index].symbol;
      }
    } while (index);
    return std::nullopt;
  }
};

constexpr CodeTree kWhiteTree(kWhite, kLong);
constexpr CodeTree kBlackTree(kBlack, kLong);
constexpr CodeTree kModeTree(kModes);

bool read_run(BitReader& in, bool black, std::size_t& x, std::size_t columns) {
  const auto& tree = black ? kBlackTree : kWhiteTree;
  while (auto code = tree.read(in)) {
    const auto length = *code < 64 ? *code : (*code - 63) * 64;
    if (length > columns - x) {
      return false;
    }
    x += length;
    if (*code < 64) {
      return true;
    }
  }
  return false;
}

// Rows are packed MSB first. Never set unused bits on the right edge.
void paint(Row row, std::size_t x, std::size_t end, bool one) {
  if (!one) {
    return;
  }
  while (x < end && x % 8) {
    row[x / 8] |= std::byte{0x80} >> (x % 8);
    ++x;
  }
  if (end - x >= 8) {
    std::ranges::fill(row.subspan(x / 8, (end - x) / 8), std::byte{0xFF});
    x = end - end % 8;
  }
  while (x < end) {
    row[x / 8] |= std::byte{0x80} >> (x % 8);
    ++x;
  }
}

std::size_t skip_run(Bytes row, std::size_t x, bool black, const FaxParams& p) {
  if (row.empty()) {
    return p.columns;  // The initial reference line has no changes.
  }
  const bool one = black == p.black_is_one;
  const auto full = one ? std::byte{0xFF} : std::byte{0};
  while (x < p.columns) {
    if (!(x % 8) && p.columns - x >= 8 && row[x / 8] == full) {
      x += 8;
    } else if (((row[x / 8] & (std::byte{0x80} >> (x % 8))) != std::byte{}) == one) {
      ++x;
    } else {
      break;
    }
  }
  return x;
}

struct ReferenceLine {
  Bytes row;
  const FaxParams& params;
  std::array<std::size_t, 2> next{};

  // b1 must be strictly to the right of a0 and of the opposite color.
  // Initially a0 is just left of the line. Cache both colors so repeated
  // short runs opposite a long reference run still take linear time.
  std::size_t b1(std::size_t a0, bool black, bool initial) {
    auto& change = next[black];
    if (change <= a0) {
      auto x = initial ? 0 : skip_run(row, a0, !black, params);
      change = skip_run(row, x, black, params);
    }
    return change;
  }

  std::size_t b2(std::size_t b1_pos, bool black) const {
    return skip_run(row, b1_pos, !black, params);
  }
};

// T.4 Table 5 and T.6 Table 4. One code represents up to five pixels.
// A T.6 code can straddle lines, so retain its unpainted suffix. Read
// the exit tag even when the last literal fills the line exactly.
struct Uncompressed {
  unsigned white = 0;
  bool trailing_black = false;
  std::optional<bool> next_color;

  bool pending() const { return white || trailing_black; }

  bool decode(BitReader& in, Row row, const FaxParams& p, std::size_t& x, bool& black) {
    for (;;) {
      if (!pending()) {
        unsigned zeros = 0;
        int bit;
        while ((bit = in.bit()) == 0) {
          if (++zeros > 10) {
            return false;
          }
        }
        if (bit < 0) {
          return false;
        }
        if (zeros >= 6) {
          const auto tag = in.bit();
          if (tag < 0) {
            return false;
          }
          white = zeros - 6;
          next_color = tag == 1;
        } else {
          white = zeros;
          trailing_black = zeros < 5;
        }
      }
      const auto n = std::min<std::size_t>(white, p.columns - x);
      paint(row, x, x + n, !p.black_is_one);
      x += n;
      white -= static_cast<unsigned>(n);
      if (trailing_black && x < p.columns) {
        paint(row, x, x + 1, p.black_is_one);
        ++x;
        trailing_black = false;
      }
      if (pending()) {
        return p.k < 0;
      }
      if (next_color) {
        black = *next_color;
        next_color.reset();
        return true;
      }
    }
  }
};

bool decode_row(BitReader& in, Row row, Bytes previous, const FaxParams& p, bool one_dimensional,
                Uncompressed& literal, bool allow_literal = true) {
  ReferenceLine ref{previous, p};
  std::size_t a0 = 0;
  bool black = false;
  bool initial = true;
  while (a0 < p.columns) {
    if (allow_literal &&
        (literal.pending() || in.take(one_dimensional ? "000000001111" : "0000001111"))) {
      if (!literal.decode(in, row, p, a0, black)) {
        return false;
      }
      initial = a0 == 0;
      continue;
    }
    std::size_t a1 = a0;
    bool flip = true;
    if (one_dimensional) {
      if (!read_run(in, black, a1, p.columns)) {
        return false;
      }
    } else {
      const auto mode = kModeTree.read(in);
      if (!mode) {
        return false;
      }
      if (*mode == kHorizontal) {
        if (!read_run(in, black, a1, p.columns) || (a1 == a0 && !initial)) {
          return false;
        }
        auto a2 = a1;
        if (!read_run(in, !black, a2, p.columns) || (a2 == a1 && a2 != p.columns)) {
          return false;
        }
        paint(row, a0, a1, black == p.black_is_one);
        paint(row, a1, a2, black != p.black_is_one);
        a0 = a2;
        initial = false;
        continue;
      }
      const auto b1 = ref.b1(a0, black, initial);
      if (*mode == kPass) {
        a1 = ref.b2(b1, black);
        flip = false;
      } else if (*mode < 3) {
        if (b1 < 3 - *mode) {
          return false;
        }
        a1 = b1 - (3 - *mode);
      } else {
        if (*mode - 3 > p.columns - b1) {
          return false;
        }
        a1 = b1 + (*mode - 3);
      }
    }
    if (a1 < a0 || (a1 == a0 && !initial)) {
      return false;
    }
    paint(row, a0, a1, black == p.black_is_one);
    a0 = a1;
    if (flip) {
      black = !black;
    }
    initial = false;
  }
  return true;
}

Result<std::vector<std::byte>> decode_fax(Bytes input, const FaxParams& p,
                                          const SecurityLimits& limits, std::size_t* consumed) {
  const auto stride = p.stride();
  const auto max_rows = detail::output_limit(input.size(), limits) / stride;
  if (max_rows == 0 || p.rows > max_rows) {
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "CCITT dimensions exceed budget"};
  }
  BitReader in(input);
  std::vector<std::byte> out;
  std::vector<std::byte> reference;
  Uncompressed literal;
  std::size_t damaged = 0;
  bool previous_damaged = false;
  std::size_t y = 0;
  for (;; ++y) {
    // With no required EOL, padding followed by a short white run can
    // otherwise look like the first EOL of an RTC.
    if (!literal.pending() && p.align && !p.end_of_line) {
      in.align();
    }
    // Table 11 gives RTC/EOFB precedence over /Rows. Without an end
    // marker, stop at the requested row count or the end of the data.
    const bool end =
        p.end_of_block ? !literal.pending() && in.block_end(p.k) : p.rows && y == p.rows;
    if (end || (!literal.pending() && in.at_end())) {
      if (!y || literal.pending() || (!end && p.end_of_block && y < p.rows)) {
        return Error{ErrorCode::CodecError, in.consumed(), "Truncated CCITT image"};
      }
      break;
    }
    if (y >= max_rows) {
      return Error{ErrorCode::DecompressionLimitExceeded, in.consumed(),
                   "CCITT row limit exceeded"};
    }
    if (!literal.pending() && !in.eol() && p.end_of_line) {
      return Error{ErrorCode::CodecError, in.consumed(), "Expected CCITT end of line"};
    }
    const auto start = in;
    const int tag = p.k > 0 ? in.bit() : (p.k == 0 ? 1 : 0);
    // A prefix probe needs just the two active lines, even when the
    // remaining PDF content is much larger than the compressed fax.
    if (consumed) {
      reference.swap(out);
      out.clear();
    }
    const auto offset = out.size();
    out.resize(offset + stride);
    const auto row = Row(out).subspan(offset);
    const auto previous = offset ? Bytes(out).subspan(offset - stride, stride) : Bytes(reference);
    if (tag < 0 || !decode_row(in, row, previous, p, tag == 1, literal)) {
      if (p.k < 0 || !p.end_of_line || damaged == p.damaged_rows) {
        return Error{ErrorCode::CodecError, start.consumed(), "Invalid CCITT row"};
      }
      // A failed Huffman lookup may have consumed part of the next EOL.
      in = start;
      literal = {};
      if (!in.resync()) {
        return Error{ErrorCode::CodecError, start.consumed(), "Cannot resynchronize CCITT data"};
      }
      ++damaged;
      if (previous.empty() || previous_damaged) {
        std::ranges::fill(row, std::byte{});
        paint(row, 0, p.columns, !p.black_is_one);
      } else {
        std::ranges::copy(previous, row.begin());
      }
      previous_damaged = true;
    } else {
      previous_damaged = false;
    }
  }
  if (auto size = detail::checked_frame_size(in.consumed(), y * stride, limits); !size) {
    return size.error();
  }
  if (consumed) {
    *consumed = in.consumed();
  }
  return out;
}

class BitWriter {
public:
  void write(std::string_view code) {
    for (char bit : code) {
      if (!used_) {
        data.emplace_back();
      }
      if (bit == '1') {
        data.back() |= std::byte{0x80} >> used_;
      }
      used_ = (used_ + 1) % 8;
    }
  }

  void align() { used_ = 0; }

  void run(bool black, std::size_t length) {
    const auto* codes = black ? kBlack : kWhite;
    while (length >= 64) {
      const auto units = std::min<std::size_t>(length / 64, 40);
      write(units <= 27 ? codes[63 + units] : kLong[units - 28]);
      length -= units * 64;
    }
    write(codes[length]);
  }

  std::vector<std::byte> data;

private:
  unsigned used_ = 0;
};

void encode_row(BitWriter& out, Bytes row, Bytes previous, const FaxParams& p,
                bool one_dimensional) {
  std::size_t a0 = 0;
  bool black = false;
  bool initial = true;
  ReferenceLine ref{previous, p};
  while (a0 < p.columns) {
    const auto a1 = skip_run(row, a0, black, p);
    if (one_dimensional) {
      out.run(black, a1 - a0);
    } else {
      auto b1 = ref.b1(a0, black, initial);
      while (b1 < a1) {
        const auto b2 = ref.b2(b1, black);
        if (b2 >= a1) {
          break;
        }
        out.write(kModes[kPass]);
        a0 = b2;
        b1 = ref.b1(a0, black, false);
      }
      const auto distance = std::max(a1, b1) - std::min(a1, b1);
      if (distance > 3) {
        const auto a2 = skip_run(row, a1, !black, p);
        out.write(kModes[kHorizontal]);
        out.run(black, a1 - a0);
        out.run(!black, a2 - a1);
        a0 = a2;
        initial = false;
        continue;
      }
      out.write(kModes[a1 >= b1 ? 3 + distance : 3 - distance]);
    }
    a0 = a1;
    black = !black;
    initial = false;
  }
}

class CcittFaxCodec final : public detail::FramedCodec {
public:
  std::string_view name() const noexcept override { return "CCITTFaxDecode"; }

  Result<std::vector<std::byte>> decode_impl(Bytes input, const cos::CosDict* parms,
                                             const SecurityLimits& limits,
                                             std::size_t* consumed) const override {
    const auto p = parse_params(parms);
    if (!p) {
      return p.error();
    }
    return decode_fax(input, p.value(), limits, consumed);
  }

  Result<std::vector<std::byte>> encode(Bytes input, const cos::CosDict* parms) const override {
    const auto params = parse_params(parms);
    if (!params) {
      return params.error();
    }
    const auto& p = params.value();
    const auto stride = p.stride();
    const auto rows = input.size() / stride;
    BitWriter out;
    if (!rows || input.size() % stride || (p.rows && rows != p.rows) ||
        input.size() > (out.data.max_size() - 10) / 40) {
      return Error{ErrorCode::CodecError, 0, "Invalid CCITT bitmap size"};
    }
    Bytes previous;
    for (std::size_t y = 0; y < rows; ++y) {
      const auto row = input.subspan(y * stride, stride);
      const bool one_dimensional =
          p.k == 0 || (p.k > 0 && y % static_cast<std::uint64_t>(p.k) == 0);
      if (p.end_of_line) {
        out.write(kEol);
      }
      if (p.k > 0) {
        out.write(one_dimensional ? "1" : "0");
      }
      encode_row(out, row, previous, p, one_dimensional);
      if (p.align) {
        out.align();
      }
      previous = row;
    }
    if (p.end_of_block) {
      for (int i = 0; i < (p.k < 0 ? 2 : 6); ++i) {
        out.write(kEol);
        if (p.k > 0) {
          out.write("1");
        }
      }
    }
    return std::move(out.data);
  }
};

}  // namespace

Result<std::size_t> detail::decode_mmr(Bytes data, std::size_t width, Row bitmap,
                                       bool require_eofb) {
  const FaxParams params{.k = -1, .columns = width, .black_is_one = true};
  BitReader input(data);
  Bytes previous;
  Uncompressed literal;
  while (!bitmap.empty()) {
    const auto row = bitmap.first(params.stride());
    if (!decode_row(input, row, previous, params, false, literal, false)) {
      return Error{ErrorCode::CodecError, input.consumed(), "Invalid JBIG2 MMR row"};
    }
    previous = row;
    bitmap = bitmap.subspan(row.size());
  }
  if (require_eofb && !input.block_end(-1)) {
    return Error{ErrorCode::CodecError, input.consumed(), "Missing JBIG2 MMR EOFB"};
  }
  return input.consumed();
}

std::shared_ptr<const ICodec> make_ccitt_fax_codec() {
  return std::make_shared<CcittFaxCodec>();
}

}  // namespace vellum::codec
