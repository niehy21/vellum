#include "image_import.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <string_view>
#include <utility>

#include "../codec/jpeg_header.hpp"
#include "../codec/png_internal.hpp"
#include "../doc/doc_util.hpp"
#include "vellum/codec/predictor.hpp"

namespace vellum::content::detail {
namespace {

using cos::CosDict;
using cos::CosObject;
using cos::CosRef;
using Bytes = std::span<const std::byte>;
using Buffer = std::vector<std::byte>;

CosDict image_dict(unsigned width, unsigned height, unsigned bits, unsigned components) {
  CosDict dict;
  dict.set("Type", CosObject::make_name("XObject"));
  dict.set("Subtype", CosObject::make_name("Image"));
  dict.set("Width", CosObject::make_int(width));
  dict.set("Height", CosObject::make_int(height));
  dict.set("BitsPerComponent", CosObject::make_int(bits));
  dict.set("ColorSpace", CosObject::make_name(components == 1   ? "DeviceGray"
                                              : components == 3 ? "DeviceRGB"
                                                                : "DeviceCMYK"));
  return dict;
}

Result<codec::detail::JpegHeader> jpeg_header(Bytes bytes, const SecurityLimits& limits) {
  auto header = codec::detail::read_jpeg_header(bytes, limits);
  if (header && header.value().precision != 8) {
    return Error{ErrorCode::UnsupportedCodec, 0, "Expected an 8-bit JPEG image"};
  }
  return header;
}

Result<CosRef> jpeg(doc::Document& doc, Bytes bytes) {
  auto header = jpeg_header(bytes, doc.limits());
  if (!header) {
    return header.error();
  }
  const auto [width, height, components, precision, adobe] = header.value();
  auto dict = image_dict(width, height, precision, components);
  dict.set("Filter", CosObject::make_name("DCTDecode"));
  if (components == 4 && adobe) {
    // Adobe APP14 CMYK and YCCK files store complemented samples.
    cos::CosArray decode;
    for (unsigned i = 0; i < components; ++i) {
      decode.elements.push_back(CosObject::make_int(1));
      decode.elements.push_back(CosObject::make_int(0));
    }
    dict.set("Decode", CosObject::make_array(std::move(decode)));
  }
  return doc::detail::store_stream(doc, std::move(dict), {bytes.begin(), bytes.end()});
}

unsigned octet(Bytes data, std::size_t i) {
  return std::to_integer<unsigned>(data[i]);
}

unsigned word(Bytes data, std::size_t i) {
  return (octet(data, i) << 8) | octet(data, i + 1);
}

std::uint32_t dword(Bytes data, std::size_t i) {
  return (word(data, i) << 16) | word(data, i + 2);
}

Error invalid_png() {
  return {ErrorCode::CodecError, 0, "Invalid PNG image"};
}

Error too_large() {
  return {ErrorCode::DecompressionLimitExceeded, 0, "Image exceeds byte limit"};
}

struct Pass {
  unsigned x, y, dx, dy;
};

constexpr Pass passes[] = {{0, 0, 1, 1},  // Non-interlaced
                           {0, 0, 8, 8}, {4, 0, 8, 8}, {0, 4, 4, 8}, {2, 0, 4, 4},
                           {0, 2, 2, 4}, {1, 0, 2, 2}, {0, 1, 1, 2}};

struct Png {
  unsigned width = 0, height = 0, depth = 0, type = 0, channels = 0;
  bool adam7 = false;
  Bytes palette, transparency;
  Buffer compressed;
  Buffer colors, alpha;

  unsigned color_channels() const { return type == 0 || type == 4 ? 1U : 3U; }
  unsigned bits() const { return std::max(depth, 8U); }

  Result<void> parse(Bytes bytes, const SecurityLimits& limits, bool header_only = false);
  Result<void> decode(SecurityLimits limits);
  Result<void> unpack(Bytes row, unsigned x, unsigned y, unsigned step);
  Result<CosRef> store(doc::Document& doc);
};

Result<void> Png::parse(Bytes bytes, const SecurityLimits& limits, bool header_only) {
  const auto signature = std::as_bytes(std::span(codec::detail::png_signature));
  if (bytes.size() < signature.size() ||
      !std::ranges::equal(signature, bytes.first(signature.size()))) {
    return Error{ErrorCode::UnsupportedCodec, 0, "Expected a PNG or JPEG image"};
  }
  auto chunks = bytes.subspan(signature.size());
  bool data = false, finished_data = false;
  auto remaining = limits.max_container_elements;
  while (chunks.size() >= 12) {
    const auto length = dword(chunks, 0);
    if (!remaining-- || length > 0x7fffffff || length > chunks.size() - 12 ||
        codec::detail::png_crc(chunks.subspan(4, 4 + length)) != dword(chunks, 8 + length)) {
      return invalid_png();
    }
    const std::string_view tag(reinterpret_cast<const char*>(chunks.data() + 4), 4);
    const auto payload = chunks.subspan(8, length);
    chunks = chunks.subspan(12 + length);
    if (data && tag != "IDAT") {
      finished_data = true;
    }
    if (tag == "IHDR") {
      if (width || length != 13) {
        return invalid_png();
      }
      width = dword(payload, 0);
      height = dword(payload, 4);
      depth = octet(payload, 8);
      type = octet(payload, 9);
      constexpr unsigned counts[] = {1, 0, 3, 1, 2, 0, 4};
      if (!width || !height || width > 0x7fffffff || height > 0x7fffffff ||
          type >= std::size(counts) || !counts[type] || word(payload, 10) != 0 ||
          octet(payload, 12) > 1) {
        return invalid_png();
      }
      channels = counts[type];
      adam7 = octet(payload, 12) != 0;
      const bool packed = channels == 1 && (depth == 1 || depth == 2 || depth == 4);
      if (!(packed || depth == 8 || (depth == 16 && type != 3))) {
        return invalid_png();
      }
      if (header_only) {
        return {};
      }
    } else if (!width) {
      return invalid_png();
    } else if (tag == "PLTE") {
      if (data || !palette.empty() || !transparency.empty() || type == 0 || type == 4 || !length ||
          length % 3 || length > 768 || (type == 3 && length > 3U << depth)) {
        return invalid_png();
      }
      palette = payload;
    } else if (tag == "tRNS") {
      if (data || !transparency.empty() || !length || type >= 4 ||
          (type == 3 ? length > palette.size() / 3 : length != 2 * channels)) {
        return invalid_png();
      }
      transparency = payload;
    } else if (tag == "IDAT") {
      if (finished_data || (type == 3 && palette.empty())) {
        return invalid_png();
      }
      data = true;
      compressed.insert(compressed.end(), payload.begin(), payload.end());
    } else if (tag == "IEND") {
      if (length || !chunks.empty() || compressed.empty()) {
        return invalid_png();
      }
      return {};
    } else if ((tag[0] & 0x20) == 0) {
      return invalid_png();  // Unknown critical chunk.
    }
  }
  return invalid_png();
}

// Keep sixteen-bit samples in big-endian order for PDF. Packed grayscale and
// indexed palettes expand to eight bits. Compare tRNS in the original depth.
Result<void> Png::unpack(Bytes row, unsigned x, unsigned y, unsigned step) {
  const auto count = color_channels();
  const auto bytes = bits() / 8;
  std::size_t sample = 0;
  for (; x < width; x += step) {
    const auto p = (static_cast<std::size_t>(y) * width + x) * bytes;
    unsigned value = 0;
    if (depth < 8) {
      const auto mask = (1U << depth) - 1;
      const auto shift = 8 - depth - static_cast<unsigned>(sample % 8);
      value = (octet(row, sample / 8) >> shift) & mask;
      sample += depth;
      if (type == 0) {
        colors[p] = static_cast<std::byte>(value * 255 / mask);
      }
    } else if (type == 3) {
      value = octet(row, sample++);
    }
    if (type == 3) {
      if (value >= palette.size() / 3) {
        return invalid_png();
      }
      std::copy_n(palette.data() + value * 3, 3, colors.data() + p * 3);
      if (value < transparency.size()) {
        alpha[p] = transparency[value];
      }
      continue;
    }

    bool transparent = !transparency.empty();
    if (depth >= 8) {
      std::copy_n(row.data() + sample, bytes * count, colors.data() + p * count);
      for (unsigned i = 0; transparent && i < count; ++i) {
        value = depth == 8 ? octet(row, sample + i) : word(row, sample + 2 * i);
        transparent = value == word(transparency, 2 * i);
      }
      sample += bytes * count;
    } else {
      transparent = transparent && value == word(transparency, 0);
    }
    if (type >= 4) {
      std::copy_n(row.data() + sample, bytes, alpha.data() + p);
      sample += bytes;
    } else if (transparent) {
      std::fill_n(alpha.data() + p, bytes, std::byte{0});
    }
  }
  return {};
}

Result<void> Png::decode(SecurityLimits limits) {
  const bool mask = type >= 4 || !transparency.empty();
  const auto bytes = bits() / 8;
  if (width > limits.max_decompressed_bytes / height / bytes / (color_channels() + mask)) {
    return too_large();
  }
  // Each Adam7 pass is an independent PNG predictor sequence inside a single
  // zlib stream. Bound inflation by the exact scanline sizes before allocating.
  const auto layout = adam7 ? std::span(passes).subspan(1) : std::span(passes).first(1);
  struct Scan {
    Pass pass;
    std::size_t columns, rows, stride;
  };
  std::vector<Scan> scans;
  std::size_t total = 0;
  for (const auto pass : layout) {
    if (width <= pass.x || height <= pass.y) {
      continue;
    }
    const auto cols = (width - pass.x + pass.dx - 1) / pass.dx;
    const auto rows = (height - pass.y + pass.dy - 1) / pass.dy;
    const auto stride = (static_cast<std::uint64_t>(cols) * channels * depth + 7) / 8;
    if (stride + 1 > (limits.max_decompressed_bytes - total) / rows) {
      return too_large();
    }
    scans.push_back({pass, cols, rows, static_cast<std::size_t>(stride)});
    total += static_cast<std::size_t>(stride + 1) * rows;
  }
  limits.max_decompressed_bytes = total;
  auto inflated = codec::make_flate_codec()->decode(compressed, nullptr, limits);
  if (!inflated) {
    return inflated.error();
  }
  if (inflated.value().size() != total) {
    return invalid_png();
  }
  const auto plane = static_cast<std::size_t>(width) * height * bytes;
  colors.resize(plane * color_channels());
  if (mask) {
    alpha.resize(plane, std::byte{255});
  }

  Bytes data(inflated.value());
  for (const auto& [pass, columns, rows, stride] : scans) {
    auto filtered = data.first(rows * (stride + 1));
    data = data.subspan(filtered.size());
    const codec::PredictorParams params{15, static_cast<int>(channels), static_cast<int>(depth),
                                        columns};
    auto decoded = codec::decode_predictor(filtered, params, limits);
    if (!decoded) {
      return decoded.error();
    }
    unsigned y = pass.y;
    for (std::size_t r = 0; r < rows; ++r, y += pass.dy) {
      const auto row = Bytes(decoded.value()).subspan(r * stride, stride);
      if (auto result = unpack(row, pass.x, y, pass.dx); !result) {
        return result;
      }
    }
  }
  return {};
}

Result<CosRef> Png::store(doc::Document& doc) {
  // PDF 1.5 introduced 16-bit image samples. Preserve them when writing a
  // legacy file by raising the effective version in its catalog.
  const auto& header = doc.summary().header;
  if (bits() == 16 && header.major == 1 && header.minor < 5) {
    auto root = doc::detail::catalog(doc);
    if (!root) {
      return root.error();
    }
    auto version = doc::detail::lookup(doc, root.value(), "Version");
    if (!version) {
      return version.error();
    }
    if (!version.value().is_name() || version.value().as_name()->value < "1.5") {
      root.value().set("Version", CosObject::make_name("1.5"));
      if (auto status = doc::detail::replace_catalog(doc, std::move(root.value())); !status) {
        return status.error();
      }
    }
  }
  auto dict = image_dict(width, height, bits(), color_channels());
  if (!alpha.empty()) {
    auto mask =
        doc::detail::store_stream(doc, image_dict(width, height, bits(), 1), std::move(alpha));
    if (!mask) {
      return mask.error();
    }
    dict.set("SMask", CosObject(mask.value()));
  }
  return doc::detail::store_stream(doc, std::move(dict), std::move(colors));
}

}  // namespace

Result<std::pair<unsigned, unsigned>> page_image_size(Bytes bytes, const SecurityLimits& limits) {
  if (bytes.size() > limits.max_decompressed_bytes) {
    return too_large();
  }
  if (bytes.size() >= 2 && word(bytes, 0) == 0xffd8) {
    auto header = jpeg_header(bytes, limits);
    if (!header) {
      return header.error();
    }
    return std::pair{header.value().width, header.value().height};
  }
  Png png;
  if (auto parsed = png.parse(bytes, limits, true); !parsed) {
    return parsed.error();
  }
  return std::pair{png.width, png.height};
}

Result<CosRef> import_page_image(doc::Document& doc, Bytes bytes) {
  if (bytes.size() > doc.limits().max_decompressed_bytes) {
    return too_large();
  }
  if (bytes.size() >= 2 && word(bytes, 0) == 0xffd8) {
    return jpeg(doc, bytes);
  }
  Png png;
  if (auto parsed = png.parse(bytes, doc.limits()); !parsed) {
    return parsed.error();
  }
  if (auto decoded = png.decode(doc.limits()); !decoded) {
    return decoded.error();
  }
  return png.store(doc);
}

}  // namespace vellum::content::detail
