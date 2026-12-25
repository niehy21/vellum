#include "vellum/render/png_encoder.hpp"

#include <span>
#include <string_view>

#include "../codec/png_internal.hpp"
#include "vellum/codec/codec.hpp"

namespace vellum::render {
namespace {

using Bytes = std::vector<std::byte>;
using codec::detail::png_signature;

void append_u32(Bytes& out, std::uint32_t value) {
  for (unsigned shift : {24U, 16U, 8U, 0U}) {
    out.push_back(static_cast<std::byte>((value >> shift) & 255U));
  }
}

void append_chunk(Bytes& out, std::string_view type, std::span<const std::byte> payload) {
  append_u32(out, static_cast<std::uint32_t>(payload.size()));
  const auto start = out.size();
  const auto name = std::as_bytes(std::span(type));
  out.insert(out.end(), name.begin(), name.end());
  out.insert(out.end(), payload.begin(), payload.end());

  append_u32(out, codec::detail::png_crc(std::span(out).subspan(start)));
}

}  // namespace

Result<std::vector<std::byte>> encode_png(const Pixmap& pixmap) {
  if (pixmap.width == 0 || pixmap.height == 0) {
    return Error{ErrorCode::SyntaxError, 0, "PNG dimensions must be positive"};
  }
  // Count the adaptive filter byte at the start of each scanline too.
  constexpr auto limit = SecurityLimits{}.max_decompressed_bytes;
  if (4ULL * pixmap.width + 1 > limit / pixmap.height) {
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "PNG exceeds pixel buffer limit"};
  }
  if (pixmap.rgba.size() != static_cast<std::size_t>(pixmap.width) * pixmap.height * 4) {
    return Error{ErrorCode::InvalidStreamLength, 0, "Expected four bytes per PNG pixel"};
  }

  cos::CosDict params;
  params.set("Predictor", cos::CosObject::make_int(15));
  params.set("Columns", cos::CosObject::make_int(pixmap.width));
  params.set("Colors", cos::CosObject::make_int(4));
  params.set("BitsPerComponent", cos::CosObject::make_int(8));
  auto compressed =
      codec::make_flate_codec()->encode(std::as_bytes(std::span(pixmap.rgba)), &params);
  if (!compressed) {
    return compressed.error();
  }
  if (compressed.value().size() > 0x7fffffffU) {
    return Error{ErrorCode::InvalidStreamLength, 0, "PNG IDAT chunk too large"};
  }

  Bytes header;
  append_u32(header, pixmap.width);
  append_u32(header, pixmap.height);
  header.push_back(std::byte{8});  // Sample depth
  header.push_back(std::byte{6});  // Truecolor with alpha
  header.resize(13);               // Deflate, adaptive filtering, no interlacing

  Bytes png;
  png.reserve(png_signature.size() + header.size() + compressed.value().size() + 3 * 12);
  const auto magic = std::as_bytes(std::span(png_signature));
  png.insert(png.end(), magic.begin(), magic.end());
  append_chunk(png, "IHDR", header);
  append_chunk(png, "IDAT", compressed.value());
  append_chunk(png, "IEND", {});
  return png;
}

}  // namespace vellum::render
