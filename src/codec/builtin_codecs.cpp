#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

#include "codec_limits.hpp"
#include "framed_codec.hpp"
#include "vellum/codec/codec.hpp"
#include "vellum/codec/predictor.hpp"
#include "vellum/cos/lexer.hpp"

#ifdef VELLUM_HAS_ZLIB
#include <zlib.h>
#endif

namespace vellum::codec {

namespace {

constexpr std::optional<std::uint8_t> hex_nibble(std::uint8_t b) noexcept {
  if (b >= '0' && b <= '9') {
    return static_cast<std::uint8_t>(b - '0');
  }
  if (b >= 'a' && b <= 'f') {
    return static_cast<std::uint8_t>(10 + (b - 'a'));
  }
  if (b >= 'A' && b <= 'F') {
    return static_cast<std::uint8_t>(10 + (b - 'A'));
  }
  return std::nullopt;
}

using Bytes = std::vector<std::byte>;
using View = std::span<const std::byte>;

Error limit_exceeded(std::size_t offset) {
  return Error{ErrorCode::DecompressionLimitExceeded, offset,
               "Decoded stream exceeds output budget"};
}

class AsciiHexCodec final : public detail::FramedCodec {
public:
  std::string_view name() const noexcept override { return "ASCIIHexDecode"; }

  Result<Bytes> decode_impl(View input, const cos::CosDict*, const SecurityLimits& limits,
                            std::size_t* consumed) const override {
    const auto limit = detail::output_limit(input.size(), limits);
    Bytes out;
    if (!consumed) {
      out.reserve(std::min(input.size() / 2, limit));
    }
    std::optional<unsigned> high;
    for (std::size_t i = 0; i < input.size(); ++i) {
      const auto b = std::to_integer<std::uint8_t>(input[i]);
      if (b == '>') {
        if (consumed) {
          *consumed = i + 1;
        }
        if (high) {
          out.push_back(static_cast<std::byte>(*high << 4U));
        }
        return out;
      }
      if (cos::is_pdf_whitespace(b)) {
        continue;
      }
      const auto digit = hex_nibble(b);
      if (!digit) {
        return Error{ErrorCode::CodecError, i, "Invalid hex digit in ASCIIHexDecode stream"};
      }
      if (!high) {
        // Each high nibble produces a byte, even if EOD supplies the low zero.
        if (out.size() == limit) {
          return limit_exceeded(i);
        }
        high = *digit;
      } else {
        out.push_back(static_cast<std::byte>((*high << 4U) | *digit));
        high.reset();
      }
    }
    return Error{ErrorCode::CodecError, input.size(), "Missing ASCIIHexDecode '>' marker"};
  }

  Result<Bytes> encode(View input, const cos::CosDict*) const override {
    constexpr std::string_view digits = "0123456789ABCDEF";
    Bytes out;
    if (input.size() > (out.max_size() - 1) / 2) {
      return Error{ErrorCode::CodecError, 0, "ASCIIHex input is too large to encode"};
    }
    out.reserve(2 * input.size() + 1);
    for (const auto byte : input) {
      const auto b = std::to_integer<unsigned>(byte);
      out.push_back(static_cast<std::byte>(digits[b >> 4U]));
      out.push_back(static_cast<std::byte>(digits[b & 15U]));
    }
    out.push_back(std::byte{'>'});
    return out;
  }
};

class Ascii85Codec final : public detail::FramedCodec {
public:
  std::string_view name() const noexcept override { return "ASCII85Decode"; }

  Result<Bytes> decode_impl(View input, const cos::CosDict*, const SecurityLimits& limits,
                            std::size_t* consumed) const override {
    const auto limit = detail::output_limit(input.size(), limits);
    Bytes out;
    if (!consumed) {
      out.reserve(std::min((input.size() / 5) * 4, limit));
    }
    std::uint64_t tuple = 0;
    unsigned count = 0;

    for (std::size_t i = 0; i < input.size(); ++i) {
      const auto b = std::to_integer<std::uint8_t>(input[i]);
      if (cos::is_pdf_whitespace(b)) {
        continue;
      }
      if (b == '~') {
        if (i + 1 == input.size() || input[i + 1] != std::byte{'>'}) {
          return Error{ErrorCode::CodecError, i, "Incomplete '~>' EOD marker in ASCII85Decode"};
        }
        if (consumed) {
          *consumed = i + 2;
        }
        if (count == 0) {
          return out;
        }
        if (count == 1) {
          return Error{ErrorCode::CodecError, i, "Trailing single byte in ASCII85Decode"};
        }
        for (auto k = count; k < 5; ++k) {
          tuple = tuple * 85 + 84;
        }
      } else if (b == 'z') {
        if (count != 0) {
          return Error{ErrorCode::CodecError, i, "'z' shortcut inside ASCII85 tuple"};
        }
        count = 5;
      } else {
        if (b < '!' || b > 'u') {
          return Error{ErrorCode::CodecError, i, "Invalid byte in ASCII85Decode stream"};
        }
        tuple = tuple * 85 + static_cast<unsigned>(b - '!');
        if (++count < 5) {
          continue;
        }
      }

      if (tuple > 0xffffffffU) {
        return Error{ErrorCode::CodecError, i, "ASCII85 tuple exceeds 32 bits"};
      }
      if (count - 1 > limit - out.size()) {
        return limit_exceeded(i);
      }
      for (unsigned k = 0; k < count - 1; ++k) {
        out.push_back(static_cast<std::byte>((tuple >> (24 - k * 8)) & 255U));
      }
      if (b == '~') {
        return out;
      }
      tuple = 0;
      count = 0;
    }
    return Error{ErrorCode::CodecError, input.size(), "Missing ASCII85Decode '~>' marker"};
  }

  Result<Bytes> encode(View input, const cos::CosDict*) const override {
    Bytes out;
    const auto overhead = input.size() / 4 + (input.size() % 4 != 0 ? 1U : 0U) + 2;
    if (input.size() > out.max_size() - overhead) {
      return Error{ErrorCode::CodecError, 0, "ASCII85 input is too large to encode"};
    }
    out.reserve(input.size() + overhead);
    while (!input.empty()) {
      const auto n = std::min<std::size_t>(input.size(), 4);
      std::uint32_t tuple = 0;
      for (std::size_t i = 0; i < n; ++i) {
        tuple |= std::to_integer<std::uint32_t>(input[i]) << (24 - 8 * i);
      }
      input = input.subspan(n);
      if (tuple == 0 && n == 4) {
        out.push_back(std::byte{'z'});
        continue;
      }
      std::array<std::byte, 5> digits{};
      for (auto it = digits.rbegin(); it != digits.rend(); ++it) {
        *it = static_cast<std::byte>('!' + tuple % 85);
        tuple /= 85;
      }
      const auto group = std::span(digits).first(n + 1);
      out.insert(out.end(), group.begin(), group.end());
    }
    out.push_back(std::byte{'~'});
    out.push_back(std::byte{'>'});
    return out;
  }
};

class RunLengthCodec final : public detail::FramedCodec {
public:
  std::string_view name() const noexcept override { return "RunLengthDecode"; }

  Result<Bytes> decode_impl(View input, const cos::CosDict*, const SecurityLimits& limits,
                            std::size_t* consumed) const override {
    const auto limit = detail::output_limit(input.size(), limits);
    std::size_t i = 0;
    Bytes out;
    while (i < input.size()) {
      const auto control = std::to_integer<unsigned>(input[i++]);
      if (control == 128) {
        if (consumed) {
          *consumed = i;
        }
        return out;
      }
      const bool literal = control < 128;
      const auto count = literal ? control + 1 : 257 - control;
      if ((literal ? count : 1U) > input.size() - i) {
        return Error{ErrorCode::CodecError, i, "Truncated run in RunLengthDecode"};
      }
      if (count > limit - out.size()) {
        return limit_exceeded(i - 1);
      }
      if (literal) {
        const auto bytes = input.subspan(i, count);
        out.insert(out.end(), bytes.begin(), bytes.end());
        i += count;
      } else {
        out.insert(out.end(), count, input[i++]);
      }
    }
    return Error{ErrorCode::CodecError, i, "Missing RunLengthDecode EOD marker"};
  }

  Result<Bytes> encode(View input, const cos::CosDict*) const override {
    Bytes out;
    if (input.size() > out.max_size() - input.size() / 128 - 2) {
      return Error{ErrorCode::CodecError, 0, "RunLength input is too large to encode"};
    }
    while (!input.empty()) {
      const auto max_run = std::min<std::size_t>(128, input.size());
      std::size_t n = 1;
      while (n < max_run && input[n] == input.front()) {
        ++n;
      }
      if (n > 1) {
        out.push_back(static_cast<std::byte>(257 - n));
        out.push_back(input.front());
      } else {
        // A pair inside a literal run costs less to keep than to split out.
        while (n < max_run &&
               !(input.size() - n >= 3 && input[n] == input[n + 1] && input[n] == input[n + 2])) {
          ++n;
        }
        out.push_back(static_cast<std::byte>(n - 1));
        const auto bytes = input.first(n);
        out.insert(out.end(), bytes.begin(), bytes.end());
      }
      input = input.subspan(n);
    }
    out.push_back(std::byte{128});
    return out;
  }
};

#ifdef VELLUM_HAS_ZLIB
class ZlibFlateCodec final : public detail::FramedCodec {
public:
  std::string_view name() const noexcept override { return "FlateDecode"; }

  Result<Bytes> decode_impl(View input, const cos::CosDict* decode_parms,
                            const SecurityLimits& limits, std::size_t* consumed) const override {
    const auto input_size = input.size();
    const auto params = parse_predictor_params(decode_parms);
    if (!params) {
      return params.error();
    }
    const auto limit = detail::output_limit(input.size(), limits);
    z_stream zs{};
    if (inflateInit(&zs) != Z_OK) {
      return Error{ErrorCode::CodecError, 0, "zlib inflateInit failed"};
    }

    struct Guard {
      z_stream* s;
      ~Guard() { inflateEnd(s); }
    } guard{&zs};

    std::vector<std::byte> out;
    std::byte chunk[16384];

    for (;;) {
      if (zs.avail_in == 0 && !input.empty()) {
        const auto size = std::min<std::size_t>(input.size(), std::numeric_limits<uInt>::max());
        zs.next_in = reinterpret_cast<Bytef*>(const_cast<std::byte*>(input.data()));
        zs.avail_in = static_cast<uInt>(size);
        input = input.subspan(size);
      }
      zs.next_out = reinterpret_cast<Bytef*>(chunk);
      zs.avail_out = static_cast<uInt>(sizeof(chunk));

      const int ret = inflate(&zs, Z_NO_FLUSH);
      const std::size_t produced = sizeof(chunk) - zs.avail_out;
      if (produced > 0) {
        if (produced > limit - out.size()) {
          return limit_exceeded(zs.total_in);
        }
        out.insert(out.end(), chunk, chunk + produced);
      }

      if (ret == Z_STREAM_END) {
        break;
      }
      if (ret != Z_OK) {
        return Error{ErrorCode::CodecError, 0, "zlib inflate failed"};
      }
    }
    if (consumed) {
      *consumed = input_size - input.size() - zs.avail_in;
    } else if (params.value().predictor > 1) {
      return decode_predictor(out, params.value(), limits);
    }
    return out;
  }

  Result<Bytes> encode(View input, const cos::CosDict* parms) const override {
    return make_flate_codec()->encode(input, parms);
  }
};
#endif

}  // namespace

std::shared_ptr<const ICodec> make_ascii_hex_codec() {
  return std::make_shared<AsciiHexCodec>();
}

std::shared_ptr<const ICodec> make_ascii85_codec() {
  return std::make_shared<Ascii85Codec>();
}

std::shared_ptr<const ICodec> make_run_length_codec() {
  return std::make_shared<RunLengthCodec>();
}

#ifdef VELLUM_HAS_ZLIB
std::shared_ptr<const ICodec> make_zlib_flate_codec() {
  return std::make_shared<ZlibFlateCodec>();
}
#endif

}  // namespace vellum::codec
