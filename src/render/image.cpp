#include "image.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "resource_cache.hpp"

namespace vellum::render {
namespace {

using cos::CosDict;
using cos::CosObject;
using detail::ResourceStore;
using doc::Document;
using Bytes = std::span<const std::byte>;

Result<CosObject> lookup(const Document& doc, const CosDict& dict, std::string_view key) {
  const auto* entry = dict.get(key);
  return entry ? doc.dereference(*entry) : CosObject{};
}

Error invalid(std::string_view key) {
  return {ErrorCode::SyntaxError, 0, "Invalid image /" + std::string(key)};
}

Result<std::vector<double>> numbers(const Document& doc, const CosObject& value,
                                    std::string_view key, std::size_t length) {
  const auto* array = value.as_array();
  if (!array || array->elements.size() != length) {
    return invalid(key);
  }
  std::vector<double> result;
  result.reserve(length);
  for (const auto& item : array->elements) {
    auto number = doc.dereference(item);
    if (!number) {
      return number.error();
    }
    auto n = number.value().as_number();
    if (!n || !std::isfinite(*n)) {
      return invalid(key);
    }
    result.push_back(*n);
  }
  return result;
}

struct Raster {
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  unsigned bits = 0;
  unsigned maximum = 0;
  bool stencil = false;
  std::size_t samples = 0;
  unsigned alpha = 0;
  PdfColorSpace space;
  std::vector<double> decode;
  std::size_t stride = 0;

  // Rows start on byte boundaries, with the most significant sample bits first.
  unsigned sample(Bytes data, std::size_t x, std::size_t y, std::size_t component) const {
    const auto bit = (x * samples + component) * bits;
    const auto i = y * stride + bit / 8;
    const auto high = std::to_integer<unsigned>(data[i]);
    if (bits == 16) {
      return (high << 8) | std::to_integer<unsigned>(data[i + 1]);
    }
    unsigned available = 8U - static_cast<unsigned>(bit % 8);
    unsigned word = high;
    for (auto next = i + 1; available < bits; available += 8) {
      word = (word << 8) | std::to_integer<unsigned>(data[next++]);
    }
    return (word >> (available - bits)) & maximum;
  }

  double map(unsigned raw, std::size_t component) const {
    return std::lerp(decode[2 * component], decode[2 * component + 1],
                     static_cast<double>(raw) / maximum);
  }
};

Result<Raster> read_raster(ResourceStore& cache, const CosDict& dict, const CosDict* resources,
                           std::size_t length, codec::ImageInfo* info) {
  const auto& doc = cache.doc;
  Raster raster;
  auto dimension = [&](std::string_view key, std::uint32_t& out) -> Result<void> {
    auto value = lookup(doc, dict, key);
    if (!value) {
      return value.error();
    }
    const auto size = value.value().as_int().value_or(0);
    if (size <= 0 || !std::in_range<std::uint32_t>(size)) {
      return invalid(key);
    }
    out = static_cast<std::uint32_t>(size);
    return {};
  };
  if (auto ok = dimension("Width", raster.width); !ok) {
    return ok.error();
  }
  if (auto ok = dimension("Height", raster.height); !ok) {
    return ok.error();
  }
  const bool jpx = info && info->channels;
  if (jpx && (info->width != raster.width || info->height != raster.height)) {
    return invalid("JPXDecode dimensions");
  }
  const auto limit =
      std::min(doc.limits().max_decompressed_bytes, std::vector<std::uint8_t>{}.max_size());
  if (length > limit || raster.width > limit / 4 / raster.height) {
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "Image exceeds byte limit"};
  }

  auto stencil = lookup(doc, dict, "ImageMask");
  if (!stencil) {
    return stencil.error();
  }
  if (!stencil.value().is_null() && !stencil.value().is_bool()) {
    return invalid("ImageMask");
  }
  raster.stencil = stencil.value().as_bool().value_or(false);
  auto depth = lookup(doc, dict, "BitsPerComponent");
  if (!depth) {
    return depth.error();
  }
  const auto bits =
      jpx ? info->bits
          : depth.value().as_int().value_or(raster.stencil && depth.value().is_null() ? 1 : 0);
  if ((jpx ? bits < 1 || bits > 16
           : bits != 1 && bits != 2 && bits != 4 && bits != 8 && bits != 16) ||
      (raster.stencil && bits != 1)) {
    return invalid("BitsPerComponent");
  }
  raster.bits = static_cast<unsigned>(bits);
  raster.maximum = (1U << raster.bits) - 1U;

  if (!raster.stencil) {
    const auto* color = dict.get("ColorSpace");
    CosObject inferred;
    if (jpx) {
      auto mode = lookup(doc, dict, "SMaskInData");
      if (!mode)
        return mode.error();
      const auto alpha = mode.value().is_null() ? info->alpha : mode.value().as_int().value_or(-1);
      if (alpha < 0 || alpha > 2)
        return invalid("SMaskInData");
      raster.alpha = static_cast<unsigned>(alpha);
      if (!color) {
        const auto n = info->channels;
        const auto count = info->color_channels ? info->color_channels
                                                : n - unsigned(alpha || info->alpha || n == 2);
        if (count != 1 && count != 3 && count != 4)
          return invalid("JPXDecode color channels");
        if (info->icc.empty()) {
          inferred = CosObject::make_name(count == 1   ? "DeviceGray"
                                          : count == 3 ? "DeviceRGB"
                                                       : "DeviceCMYK");
        } else {
          cos::CosStream profile;
          profile.dict.set("N", CosObject::make_int(count));
          profile.owned_data = std::move(info->icc);
          inferred = CosObject::make_array(
              {{CosObject::make_name("ICCBased"), CosObject::make_stream(std::move(profile))}});
        }
        color = &inferred;
      }
    }
    if (!color) {
      return invalid("ColorSpace");
    }
    auto space = cache.color(*color, resources);
    if (!space) {
      return space.error();
    }
    if (space.value().is_pattern()) {
      return invalid("ColorSpace");
    }
    raster.space = std::move(space.value());
  }
  const auto channels = raster.space.components();
  raster.samples = jpx ? info->channels : channels;
  if (jpx && (raster.samples < channels + unsigned(raster.alpha != 0) ||
              raster.samples > channels + 1 || (raster.stencil && raster.samples != 1))) {
    return invalid("JPXDecode channel count");
  }
  if (!channels ||
      raster.samples > (std::numeric_limits<std::size_t>::max() - 7) / raster.bits / raster.width) {
    return Error{ErrorCode::InvalidStreamLength, 0, "Image row size overflow"};
  }
  raster.stride = (raster.samples * raster.width * raster.bits + 7) / 8;
  if (raster.height > length / raster.stride) {
    return Error{ErrorCode::InvalidStreamLength, 0, "Truncated image samples"};
  }
  auto decode = lookup(doc, dict, "Decode");
  if (!decode) {
    return decode.error();
  }
  if (decode.value().is_null() || (jpx && !raster.stencil)) {
    raster.decode = raster.space.default_decode(raster.bits);
  } else {
    auto values = numbers(doc, decode.value(), "Decode", channels * 2);
    if (!values) {
      return values.error();
    }
    raster.decode = std::move(values.value());
  }
  return raster;
}

struct Mask {
  std::vector<double> color_key;
  std::vector<double> matte;
  Raster raster;
  std::vector<std::byte> samples;

  // An explicit mask occupies the same unit square as the image, even if its
  // sample dimensions differ. Sample the mask at each image pixel's center.
  double opacity(const Raster& image, std::size_t x, std::size_t y) const {
    const auto column =
        (static_cast<std::uint64_t>(x) * raster.width + raster.width / 2) / image.width;
    const auto row =
        (static_cast<std::uint64_t>(y) * raster.height + raster.height / 2) / image.height;
    const auto raw =
        raster.sample(samples, static_cast<std::size_t>(column), static_cast<std::size_t>(row), 0);
    const auto value = std::clamp(raster.map(raw, 0), 0.0, 1.0);
    return raster.stencil ? 1 - value : value;
  }
};

Result<Mask> read_mask(ResourceStore& cache, const CosDict& dict, const CosDict* resources,
                       const Raster& image) {
  const auto& doc = cache.doc;
  Mask mask;
  auto entry = lookup(doc, dict, "SMask");
  if (!entry) {
    return entry.error();
  }
  const auto* name = entry.value().as_name();
  const bool soft = !entry.value().is_null() && !(name && name->value == "None");
  if (!soft) {
    entry = lookup(doc, dict, "Mask");
    if (!entry) {
      return entry.error();
    }
    if (entry.value().is_null()) {
      return mask;
    }
    if (entry.value().is_array()) {
      auto key = numbers(doc, entry.value(), "Mask", image.space.components() * 2);
      if (!key) {
        return key.error();
      }
      mask.color_key = std::move(key.value());
      for (std::size_t i = 0; i < mask.color_key.size(); i += 2) {
        const double lo = mask.color_key[i], hi = mask.color_key[i + 1];
        if (lo < 0 || hi > image.maximum || lo > hi || std::trunc(lo) != lo ||
            std::trunc(hi) != hi) {
          return invalid("Mask");
        }
      }
      return mask;
    }
  }

  // A mask image may not have its own masks. Decode only its sample plane,
  // never recurse through untrusted image references.
  const auto* stream = entry.value().as_stream();
  if (!stream || stream->dict.contains("SMask") || stream->dict.contains("Mask")) {
    return invalid(soft ? "SMask" : "Mask");
  }
  codec::ImageInfo info;
  auto samples = doc.decode_stream(*stream, &info);
  if (!samples) {
    return samples.error();
  }
  mask.samples = std::move(samples.value());
  auto raster = read_raster(cache, stream->dict, resources, mask.samples.size(), &info);
  if (!raster) {
    return raster.error();
  }
  mask.raster = std::move(raster.value());
  if (mask.raster.stencil == soft || mask.raster.samples != 1) {
    return invalid(soft ? "SMask" : "Mask");
  }
  if (soft && stream->dict.contains("Matte")) {
    auto matte = lookup(doc, stream->dict, "Matte");
    if (!matte) {
      return matte.error();
    }
    auto values = numbers(doc, matte.value(), "Matte", image.space.components());
    if (!values) {
      return values.error();
    }
    mask.matte = std::move(values.value());
  }
  return mask;
}

// The layout and byte counts of both planes have already been checked. Device
// samples with the identity decode are exactly the straight RGBA8 channel bytes.
Result<bool> unpack_samples(const Raster& image, Bytes data, const Mask& mask, Pixmap& result) {
  const bool indexed = image.bits <= 8 && image.space.is_indexed();
  if (image.stencil || image.samples != image.space.components() ||
      (indexed && 8 % image.bits != 0) || (!indexed && !mask.color_key.empty()) ||
      !mask.matte.empty()) {
    return false;
  }
  const auto identity = [](const Raster& raster) {
    for (std::size_t i = 0; i < raster.decode.size(); i += 2) {
      if (raster.decode[i] != 0 || raster.decode[i + 1] != 1) {
        return false;
      }
    }
    return true;
  };
  const auto& soft = mask.raster;
  if (!mask.samples.empty() &&
      (soft.stencil || soft.bits != 8 || !soft.space.is_device_gray() || !identity(soft) ||
       soft.width != image.width || soft.height != image.height)) {
    return false;
  }
  const auto* alpha = mask.samples.empty() ? nullptr : mask.samples.data();
  auto* dst = result.rgba.data();
  const auto opacity = [&](std::size_t i) -> std::uint8_t {
    return alpha ? std::to_integer<std::uint8_t>(alpha[i]) : 255;
  };
  if (indexed) {
    // Map the raw sample once, including custom /Decode, hival clamping and
    // color keys. Packed rows restart on byte boundaries even for odd widths.
    std::array<std::array<std::uint8_t, 4>, 256> lut;
    for (unsigned raw = 0; raw <= image.maximum; ++raw) {
      auto pixel = image.space.convert({image.map(raw, 0)});
      if (!pixel) {
        return pixel.error();
      }
      lut[raw] = pixel.value().to_u8();
      if (!mask.color_key.empty() && raw >= mask.color_key[0] && raw <= mask.color_key[1]) {
        lut[raw][3] = 0;
      }
    }
    const auto put = [&](unsigned index, std::size_t i) {
      const auto& pixel = lut[index];
      std::copy(pixel.begin(), pixel.end(), dst);
      if (alpha && pixel[3]) {
        dst[3] = opacity(i);
      }
      dst += 4;
    };
    if (image.bits == 8) {
      const auto pixels = static_cast<std::size_t>(image.width) * image.height;
      for (std::size_t i = 0; i < pixels; ++i) {
        put(std::to_integer<unsigned>(data[i]), i);
      }
      return true;
    }
    std::size_t i = 0;
    for (std::size_t y = 0; y < image.height; ++y) {
      const auto* row = data.data() + y * image.stride;
      for (std::size_t x = 0; x < image.width; ++x, ++i) {
        const auto bit = x * image.bits;
        const auto byte = std::to_integer<unsigned>(row[bit / 8]);
        const auto raw = (byte >> (8 - image.bits - bit % 8)) & image.maximum;
        put(raw, i);
      }
    }
    return true;
  }
  if (image.bits == 8 && identity(image) && image.space.has_direct_samples()) {
    const auto pixels = static_cast<std::size_t>(image.width) * image.height;
    const auto* src = data.data();
    if (image.space.components() == 3) {
      for (std::size_t i = 0; i < pixels; ++i, src += 3, dst += 4) {
        dst[0] = std::to_integer<std::uint8_t>(src[0]);
        dst[1] = std::to_integer<std::uint8_t>(src[1]);
        dst[2] = std::to_integer<std::uint8_t>(src[2]);
        dst[3] = opacity(i);
      }
      return true;
    }
    if (image.space.components() == 1) {
      for (std::size_t i = 0; i < pixels; ++i, dst += 4) {
        dst[0] = dst[1] = dst[2] = std::to_integer<std::uint8_t>(src[i]);
        dst[3] = opacity(i);
      }
      return true;
    }
  }
  if (image.bits == 1 && image.space.is_device_gray()) {
    const bool inverted = image.decode[0] == 1 && image.decode[1] == 0;
    if (!inverted && !identity(image)) {
      return false;
    }
    std::size_t i = 0;
    const auto* src = data.data();
    for (std::size_t y = 0; y < image.height; ++y) {
      for (std::size_t x = 0; x < image.width; x += 8) {
        const auto byte = std::to_integer<unsigned>(*src++) ^ (inverted ? 255U : 0U);
        const auto count = std::min<std::size_t>(8, image.width - x);
        for (unsigned bit = 0; bit < count; ++bit, dst += 4) {
          dst[0] = dst[1] = dst[2] = (byte & (128U >> bit)) ? 255 : 0;
          dst[3] = opacity(i++);
        }
      }
    }
    return true;
  }
  return false;
}

Result<DrawImage> rasterize(ResourceStore& cache, const CosDict& dict, Bytes data,
                            const CosDict* resources, RgbaColor fill,
                            codec::ImageInfo* info = nullptr) {
  auto layout = read_raster(cache, dict, resources, data.size(), info);
  if (!layout) {
    return layout.error();
  }
  const auto& image = layout.value();
  auto mask_result = read_mask(cache, dict, resources, image);
  if (!mask_result) {
    return mask_result.error();
  }
  const auto& mask = mask_result.value();
  auto interpolate = lookup(cache.doc, dict, "Interpolate");
  if (!interpolate) {
    return interpolate.error();
  }
  if (!interpolate.value().is_null() && !interpolate.value().is_bool()) {
    return invalid("Interpolate");
  }
  // Preserve hard edges on scanned pages and stencils. Keep the continuous-tone
  // default for photographs unless the PDF explicitly requests nearest sampling.
  const bool smooth =
      interpolate.value().as_bool().value_or(image.bits != 1 && mask.raster.bits != 1);
  Pixmap result{image.width, image.height, {}};
  result.rgba.resize(static_cast<std::size_t>(image.width) * image.height * 4);
  auto unpacked = unpack_samples(image, data, mask, result);
  if (!unpacked) {
    return unpacked.error();
  }
  if (unpacked.value()) {
    return DrawImage{.image = std::move(result), .interpolate = smooth};
  }
  const auto& key = mask.color_key;
  std::vector<double> components(image.space.components());
  auto out = result.rgba.begin();
  for (std::size_t y = 0; y < image.height; ++y) {
    for (std::size_t x = 0; x < image.width; ++x) {
      double alpha = mask.samples.empty() ? 1 : mask.opacity(image, x, y);
      const double embedded =
          image.alpha
              ? static_cast<double>(image.sample(data, x, y, image.samples - 1)) / image.maximum
              : 1;
      alpha *= embedded;
      bool transparent = !key.empty();
      for (std::size_t c = 0; c < components.size(); ++c) {
        const auto raw = image.sample(data, x, y, c);
        // Color keys compare the original integers, before applying /Decode.
        transparent = transparent && raw >= key[2 * c] && raw <= key[2 * c + 1];
        components[c] = image.map(raw, c);
        if (image.alpha == 2) {
          components[c] = embedded > 0 ? components[c] / embedded : 0;
        }
        if (!mask.matte.empty() && alpha > 0) {
          components[c] = mask.matte[c] + (components[c] - mask.matte[c]) / alpha;
        }
      }
      RgbaColor pixel = fill;
      if (image.stencil) {
        // Decoded 0 paints in the nonstroking color, decoded 1 leaves a hole.
        alpha *= 1 - std::clamp(components[0], 0.0, 1.0);
      } else {
        auto converted = image.space.convert(components);
        if (!converted) {
          return converted.error();
        }
        pixel = converted.value();
      }
      pixel.a *= transparent ? 0.0F : static_cast<float>(alpha);
      const auto rgba = pixel.to_u8();
      out = std::copy(rgba.begin(), rgba.end(), out);
    }
  }
  return DrawImage{.image = std::move(result), .interpolate = smooth};
}

}  // namespace

Result<DrawImage> decode_image(ResourceStore& cache, const cos::CosStream& image,
                               const CosDict* resources, RgbaColor fill) {
  const auto& doc = cache.doc;
  if (!image.dict.contains("Filter")) {
    const auto data = doc.raw_stream_data(image);
    if (!data) {
      return data.error();
    }
    return rasterize(cache, image.dict, data.value(), resources, fill);
  }
  codec::ImageInfo info;
  auto data = doc.decode_stream(image, &info);
  if (!data) {
    return data.error();
  }
  return rasterize(cache, image.dict, data.value(), resources, fill, &info);
}

Result<DrawImage> decode_image(ResourceStore& cache, const content::InlineImageData& image,
                               const CosDict* resources, RgbaColor fill) {
  const auto& doc = cache.doc;
  const auto* filter = image.dict.get("Filter");
  if (!filter) {
    return rasterize(cache, image.dict, image.raw_data, resources, fill);
  }
  codec::ImageInfo info;
  auto data = doc.codecs().decode_pipeline(image.raw_data, *filter, image.dict.get("DecodeParms"),
                                           doc.limits(), &info);
  if (!data) {
    return data.error();
  }
  return rasterize(cache, image.dict, data.value(), resources, fill, &info);
}

}  // namespace vellum::render
