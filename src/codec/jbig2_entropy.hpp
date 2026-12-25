#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "mq_decoder.hpp"
#include "vellum/core/result.hpp"

namespace vellum::codec::jbig2 {

using Bytes = std::span<const std::byte>;

// All integers are big-endian and all prefix codes are MSB first. The reader is
// bounded to a single segment (or substream) by the span passed to it.
class Reader {
public:
  explicit Reader(Bytes input) : input_(input) {}

  std::uint32_t bits(unsigned n);
  std::uint8_t u8() { return static_cast<std::uint8_t>(bits(8)); }
  std::int8_t i8() { return static_cast<std::int8_t>(u8()); }
  std::uint16_t u16() { return static_cast<std::uint16_t>(bits(16)); }
  std::uint32_t u32() { return bits(32); }
  std::int32_t i32() { return static_cast<std::int32_t>(u32()); }
  void align() { left_ = 0; }

  // Byte counts and spans start at the next whole byte.
  std::size_t position() const { return pos_; }
  std::size_t remaining() const { return input_.size() - pos_; }
  Bytes rest() const { return input_.subspan(pos_); }
  Bytes take(std::size_t size);

private:
  Bytes input_;
  std::size_t pos_ = 0;
  std::uint64_t buffer_ = 0;
  unsigned left_ = 0;
};

// Each procedure keeps its own context array across calls within a segment.
// A zero-initialized context means I=0, MPS=0.
using Context = std::uint8_t;
using IntContext = std::array<Context, 512>;

class MQ : public detail::MQDecoder {
public:
  explicit MQ(Bytes input) : MQDecoder(input, End::Marker) {}

  // Negative zero encodes the out-of-band value (OOB).
  std::optional<std::int64_t> integer(IntContext& contexts);
  std::uint32_t id(std::span<Context> contexts, unsigned width);
};

class Huffman {
public:
  Huffman() = default;
  static const Huffman& standard(unsigned number);
  static Huffman custom(Reader& in, std::size_t max_lines);
  static Huffman symbols(Reader& in, std::size_t count);
  std::optional<std::int64_t> read(Reader& in) const;
  std::size_t storage() const {
    return lines_.capacity() * sizeof(Line) + counts_.capacity() * sizeof(std::size_t);
  }

private:
  enum Kind { Normal, Lower, Oob };
  struct Line {
    std::int64_t base;
    unsigned prefix;
    unsigned suffix;
    Kind kind = Normal;
  };

  explicit Huffman(std::span<const Line> lines);
  std::vector<Line> lines_;
  std::vector<std::size_t> counts_;
};

}  // namespace vellum::codec::jbig2
