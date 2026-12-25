#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <unordered_map>

#include "codec_limits.hpp"
#include "framed_codec.hpp"
#include "vellum/codec/codec.hpp"
#include "vellum/codec/predictor.hpp"

namespace vellum::codec {
namespace {

constexpr unsigned kClear = 256;
constexpr unsigned kEod = 257;
constexpr unsigned kFirst = 258;
constexpr unsigned kTableSize = 4096;

Result<unsigned> parse_early_change(const cos::CosDict* parms) {
  const auto* value = parms ? parms->get("EarlyChange") : nullptr;
  if (!value) {
    return 1U;
  }
  const auto n = value->as_int();
  if (n != 0 && n != 1) {
    return Error{ErrorCode::CodecError, 0, "/EarlyChange must be the integer 0 or 1"};
  }
  return static_cast<unsigned>(*n);
}

// Width changes at 512, 1024 and 2048, one entry earlier for the PDF default.
unsigned code_width(unsigned next_code, unsigned early_change) noexcept {
  return std::min(12U, static_cast<unsigned>(std::bit_width(next_code + early_change)));
}

Result<std::vector<std::byte>> decode_codes(std::span<const std::byte> input, unsigned early_change,
                                            std::size_t limit, std::size_t* consumed) {
  // Each dictionary entry already occurs contiguously in the decoded stream.
  // Store offsets so that growing the output never invalidates a reference.
  struct Phrase {
    std::size_t offset;
    std::size_t length;
  };
  std::array<Phrase, kTableSize> table{};
  unsigned next = kFirst;
  std::size_t previous = 0;
  std::vector<std::byte> out;
  std::size_t pos = 0;
  std::uint32_t buffer = 0;
  unsigned bits = 0;
  for (;;) {
    const auto offset = bits ? pos - 1 : pos;
    const unsigned width = code_width(next, early_change);
    while (bits < width) {
      if (pos == input.size()) {
        return Error{ErrorCode::CodecError, pos, "Missing LZW end-of-data code"};
      }
      buffer = (buffer << 8U) | std::to_integer<std::uint32_t>(input[pos++]);
      bits += 8;
    }
    bits -= width;
    const auto code = (buffer >> bits) & ((1U << width) - 1U);
    if (code == kEod) {
      if (consumed) {
        *consumed = pos;
      }
      return out;
    }
    if (code == kClear) {
      next = kFirst;
      previous = out.size();
      continue;
    }

    const auto start = out.size();
    if (previous < start && next < kTableSize) {
      // Previous phrase followed by the first byte of the current phrase.
      table[next++] = {previous, start - previous + 1};
    }
    if (code >= next) {
      return Error{ErrorCode::CodecError, offset, "Invalid LZW dictionary code"};
    }
    const auto length = code < kClear ? 1U : table[code].length;
    if (length > limit - start) {
      return Error{ErrorCode::DecompressionLimitExceeded, offset, "LZW output exceeds budget"};
    }
    if (code < kClear) {
      out.push_back(static_cast<std::byte>(code));
    } else {
      // In the KwKwK case the newly registered phrase is requested immediately.
      // Forward copying makes its last byte read the first byte we just wrote.
      const auto source = table[code].offset;
      out.resize(start + length);
      for (std::size_t i = 0; i < length; ++i) {
        out[start + i] = out[source + i];
      }
    }
    previous = start;
  }
}

Result<std::vector<std::byte>> encode_codes(std::span<const std::byte> input,
                                            unsigned early_change) {
  std::vector<std::byte> out;
  // A data code uses at most 12 bits. Another 4 bits per byte more than
  // covers periodic dictionary clears, plus 3 bytes for the initial Clear and EOD.
  if (input.size() > (out.max_size() - 3) / 2) {
    return Error{ErrorCode::CodecError, 0, "LZW input is too large to encode"};
  }
  std::uint32_t buffer = 0;
  unsigned bits = 0;
  const auto write = [&](unsigned code, unsigned width) {
    buffer = (buffer << width) | code;
    bits += width;
    while (bits >= 8) {
      bits -= 8;
      out.push_back(static_cast<std::byte>((buffer >> bits) & 0xFFU));
    }
  };

  write(kClear, 9);
  unsigned next = kFirst;
  if (!input.empty()) {
    // A phrase is uniquely keyed by its 12-bit prefix code and last byte.
    std::unordered_map<std::uint32_t, unsigned> dictionary;
    dictionary.reserve(std::min<std::size_t>(input.size(), kTableSize - kFirst));
    unsigned prefix = std::to_integer<unsigned>(input.front());
    for (const auto byte : input.subspan(1)) {
      const auto suffix = std::to_integer<unsigned>(byte);
      const auto key = (prefix << 8U) | suffix;
      if (const auto it = dictionary.find(key); it != dictionary.end()) {
        prefix = it->second;
        continue;
      }
      // The decoder learns each new entry one code later than the encoder.
      write(prefix, code_width(next - 1, early_change));
      if (next < kTableSize) {
        dictionary.emplace(key, next++);
      } else {
        write(kClear, 12);
        dictionary.clear();
        next = kFirst;
      }
      prefix = suffix;
    }
    write(prefix, code_width(next - 1, early_change));
  }
  // The decoder catches up when reading the final phrase, even at a width boundary.
  write(kEod, code_width(next, early_change));
  if (bits) {
    out.push_back(static_cast<std::byte>((buffer << (8U - bits)) & 0xFFU));
  }
  return out;
}

class LzwCodec final : public detail::FramedCodec {
public:
  std::string_view name() const noexcept override { return "LZWDecode"; }

  Result<std::vector<std::byte>> decode_impl(std::span<const std::byte> input,
                                             const cos::CosDict* parms,
                                             const SecurityLimits& limits,
                                             std::size_t* consumed) const override {
    const auto early_change = parse_early_change(parms);
    if (!early_change) {
      return early_change.error();
    }
    const auto params = parse_predictor_params(parms);
    if (!params) {
      return params.error();
    }
    auto bytes = decode_codes(input, early_change.value(),
                              detail::output_limit(input.size(), limits), consumed);
    if (!bytes || consumed || params.value().predictor == 1) {
      return bytes;
    }
    return decode_predictor(bytes.value(), params.value(), limits);
  }

  Result<std::vector<std::byte>> encode(std::span<const std::byte> input,
                                        const cos::CosDict* parms) const override {
    const auto early_change = parse_early_change(parms);
    if (!early_change) {
      return early_change.error();
    }
    const auto params = parse_predictor_params(parms);
    if (!params) {
      return params.error();
    }
    if (params.value().predictor == 1) {
      return encode_codes(input, early_change.value());
    }
    auto bytes = encode_predictor(input, params.value());
    if (!bytes) {
      return bytes.error();
    }
    return encode_codes(bytes.value(), early_change.value());
  }
};

}  // namespace

std::shared_ptr<const ICodec> make_lzw_codec() {
  return std::make_shared<LzwCodec>();
}

}  // namespace vellum::codec
