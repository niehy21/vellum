#include "vellum/render/color.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "calculator.hpp"
#include "cie.hpp"
#include "icc_profile.hpp"
#include "resource_cache.hpp"
#include "vellum/doc/document.hpp"

namespace vellum::render {

std::array<std::uint8_t, 4> RgbaColor::to_u8() const noexcept {
  auto byte = [](float value) { return static_cast<std::uint8_t>(unit(value) * 255 + 0.5F); };
  return {byte(r), byte(g), byte(b), byte(a)};
}

namespace {

using cos::CosDict;
using cos::CosObject;
using doc::Document;
using Numbers = std::vector<double>;
using Values = std::span<const double>;
constexpr std::size_t max_components = 32;
constexpr std::size_t max_dimensions = 12;  // 2^m corners in a multilinear interpolation

Error invalid(std::string message) {
  return {ErrorCode::SyntaxError, 0, std::move(message)};
}

Error depth_error() {
  return {ErrorCode::NestingDepthExceeded, 0, "Color space or function nesting too deep"};
}

Result<CosObject> field(const Document& doc, const CosDict& dict, std::string_view key) {
  if (const auto* item = dict.get(key)) {
    return doc.dereference(*item);
  }
  return CosObject{};
}

Result<Numbers> numbers(const Document& doc, const CosDict& dict, std::string_view key,
                        Numbers fallback = {}, std::size_t max_size = 2 * max_components) {
  auto value = field(doc, dict, key);
  if (!value) {
    return value.error();
  }
  if (value.value().is_null()) {
    return fallback;
  }
  const auto* array = value.value().as_array();
  if (!array) {
    return invalid("Expected numeric array /" + std::string(key));
  }
  if (array->elements.size() > std::min(max_size, doc.limits().max_container_elements)) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Oversized /" + std::string(key)};
  }
  Numbers out;
  out.reserve(array->elements.size());
  for (const auto& item : array->elements) {
    auto resolved = doc.dereference(item);
    if (!resolved) {
      return resolved.error();
    }
    const auto value_number = resolved.value().as_number();
    if (!value_number || !std::isfinite(*value_number)) {
      return invalid("Expected finite number in /" + std::string(key));
    }
    out.push_back(*value_number);
  }
  return out;
}

bool valid_pairs(Values values, bool strict = false) {
  if (values.empty() || values.size() % 2) {
    return false;
  }
  for (std::size_t i = 0; i < values.size(); i += 2) {
    const double delta = values[i + 1] - values[i];
    if (!std::isfinite(delta) || (strict ? delta <= 0 : delta < 0)) {
      return false;
    }
  }
  return true;
}

bool valid_inputs(Values values, std::size_t expected) {
  return values.size() == expected &&
         std::ranges::all_of(values, [](double x) { return std::isfinite(x); });
}

struct Sampled {
  unsigned bits;
  bool cubic;
  std::vector<std::size_t> sizes;
  Numbers encode, decode;
  std::vector<std::byte> bytes;

  double sample(std::size_t index) const {
    std::size_t bit = index * bits;
    std::uint32_t n = 0;
    for (unsigned remaining = bits; remaining;) {
      const auto shift = static_cast<unsigned>(8 - bit % 8);
      const auto count = std::min(shift, remaining);
      const auto byte = std::to_integer<unsigned>(bytes[bit / 8]);
      n = (n << count) | ((byte >> (shift - count)) & ((1U << count) - 1));
      remaining -= count;
      bit += count;
    }
    return n / static_cast<double>((std::uint64_t{1} << bits) - 1);
  }

  void interpolate(Values x, Values domain, std::span<double> y) const {
    // Samples are packed MSB first, all outputs adjacent, first input varying fastest.
    struct Axis {
      std::array<std::size_t, 4> offsets;
      std::array<double, 4> weights;
      unsigned bits;
    };
    std::array<Axis, max_dimensions> axes;
    std::size_t base = 0, stride = y.size(), active = 0;
    unsigned corners = 1;
    for (std::size_t i = 0; i < x.size(); ++i) {
      const auto j = 2 * i;
      const double t = (x[i] - domain[j]) / (domain[j + 1] - domain[j]);
      const auto pos = std::clamp(std::lerp(encode[j], encode[j + 1], t), 0.0,
                                  static_cast<double>(sizes[i] - 1));
      const auto lo = static_cast<std::size_t>(pos);
      const double u = pos - std::floor(pos);
      if (u == 0) {
        base += stride * lo;
      } else if (cubic && sizes[i] >= 4) {
        // Uniform Catmull-Rom interpolating spline. Repeat the endpoint
        // sample when the outer neighbour falls outside the table.
        const double v = 1 - u;
        axes[active++] = {{stride * (lo ? lo - 1 : 0), stride * lo, stride * (lo + 1),
                           stride * std::min(lo + 2, sizes[i] - 1)},
                          {-.5 * u * v * v, v * (1 + u - 1.5 * u * u), u * (1 + v - 1.5 * v * v),
                           -.5 * u * u * v},
                          2};
        corners *= 4;
      } else {
        // ISO 32000-1 §7.10.2 also uses linear interpolation on short axes.
        base += stride * lo;
        axes[active++] = {{0, stride}, {1 - u, u}, 1};
        corners *= 2;
      }
      stride *= sizes[i];
    }
    for (unsigned corner = 0; corner < corners; ++corner) {
      auto index = base;
      double weight = 1;
      auto taps = corner;
      for (std::size_t i = 0; i < active; ++i) {
        const auto& axis = axes[i];
        const auto tap = taps & ((1U << axis.bits) - 1);
        index += axis.offsets[tap];
        weight *= axis.weights[tap];
        taps >>= axis.bits;
      }
      for (std::size_t j = 0; j < y.size(); ++j) {
        y[j] += weight * sample(index + j);
      }
    }
    for (std::size_t i = 0; i < y.size(); ++i) {
      // Decode overshoot before the function's final /Range clipping.
      y[i] = std::lerp(decode[2 * i], decode[2 * i + 1], y[i]);
    }
  }
};

Result<Sampled> read_samples(const Document& doc, const CosDict& dict, std::size_t dimensions,
                             const Numbers& range, std::vector<std::byte> bytes) {
  if (dimensions > max_dimensions) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many sample dimensions"};
  }
  auto order = field(doc, dict, "Order");
  auto bps = field(doc, dict, "BitsPerSample");
  auto size = numbers(doc, dict, "Size");
  if (!order) {
    return order.error();
  }
  if (!bps) {
    return bps.error();
  }
  if (!size) {
    return size.error();
  }
  if (!order.value().is_null() && order.value().as_int() != 1 && order.value().as_int() != 3) {
    return invalid("Invalid sampled function /Order");
  }
  constexpr int supported[] = {1, 2, 4, 8, 12, 16, 24, 32};
  const auto bits = bps.value().as_int().value_or(0);
  if (std::ranges::find(supported, bits) == std::end(supported) ||
      size.value().size() != dimensions) {
    return invalid("Invalid sampled function /Size or /BitsPerSample");
  }
  Sampled data{};
  data.bits = static_cast<unsigned>(bits);
  data.cubic = order.value().as_int() == 3;
  std::size_t taps = 1;
  std::size_t total = range.size() / 2 * data.bits;
  Numbers default_encode;
  for (const double extent : size.value()) {
    if (extent < 1 || extent > std::numeric_limits<std::int32_t>::max() ||
        std::floor(extent) != extent) {
      return invalid("Invalid sampled function dimension");
    }
    const auto n = static_cast<std::size_t>(extent);
    taps *= data.cubic && n >= 4 ? 4U : std::min<std::size_t>(n, 2);
    if (taps > 65536) {
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Sample interpolation work limit"};
    }
    if (total > std::numeric_limits<std::size_t>::max() / n) {
      return invalid("Sample table overflow");
    }
    total *= n;
    data.sizes.push_back(n);
    default_encode.insert(default_encode.end(), {0, extent - 1});
  }
  if ((total - 1) / 8 >= bytes.size()) {
    return invalid("Truncated sample table");
  }
  auto encode = numbers(doc, dict, "Encode", std::move(default_encode));
  auto decode = numbers(doc, dict, "Decode", range);
  if (!encode) {
    return encode.error();
  }
  if (!decode) {
    return decode.error();
  }
  if (encode.value().size() != 2 * dimensions || decode.value().size() != range.size()) {
    return invalid("Incorrect sampled function /Encode or /Decode length");
  }
  data.encode = std::move(encode.value());
  data.decode = std::move(decode.value());
  data.bytes = std::move(bytes);
  return data;
}

struct Exponential {
  Numbers c0, c1;
  double exponent;
};

struct Stitching {
  std::vector<PdfFunction> functions;
  Numbers bounds, encode;
};

struct FunctionBudget {
  std::size_t bytes, nodes, operations;
};

}  // namespace

struct PdfFunction::Data {
  Numbers domain, range;
  std::size_t outputs = 0;
  std::variant<Sampled, Exponential, Stitching, detail::Calculator> model;

  static Result<PdfFunction> read(const Document& doc, const CosObject& object,
                                  FunctionBudget& budget, std::size_t depth);
  Result<void> read_stitching(const Document& doc, const CosDict& dict, FunctionBudget& budget,
                              std::size_t depth);
};

Result<void> PdfFunction::Data::read_stitching(const Document& doc, const CosDict& dict,
                                               FunctionBudget& budget, std::size_t depth) {
  auto functions = field(doc, dict, "Functions");
  if (!functions) {
    return functions.error();
  }
  const auto* array = functions.value().as_array();
  if (!array || array->elements.empty() || domain.size() != 2) {
    return invalid("Invalid stitching function");
  }
  const auto n = array->elements.size();
  if (n > budget.nodes) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many stitching functions"};
  }
  budget.nodes -= n;
  auto bounds = numbers(doc, dict, "Bounds", {}, n - 1);
  auto encode = numbers(doc, dict, "Encode", {}, n * 2);
  if (!bounds) {
    return bounds.error();
  }
  if (!encode) {
    return encode.error();
  }
  if (bounds.value().size() != n - 1 || encode.value().size() != n * 2) {
    return invalid("Incorrect stitching function /Bounds or /Encode length");
  }
  Stitching data;
  data.encode = std::move(encode.value());
  data.bounds = std::move(bounds.value());
  data.bounds.insert(data.bounds.begin(), domain[0]);
  data.bounds.push_back(domain[1]);
  for (std::size_t i = 0; i < n; ++i) {
    if (data.bounds[i] > data.bounds[i + 1]) {
      return invalid("Stitching bounds must be non-decreasing within /Domain");
    }
    auto sub = read(doc, array->elements[i], budget, depth + 1);
    if (!sub) {
      return sub.error();
    }
    if (sub.value().inputs() != 1 || (outputs && outputs != sub.value().outputs())) {
      return invalid("Incompatible stitching subfunction");
    }
    outputs = sub.value().outputs();
    data.functions.push_back(std::move(sub.value()));
  }
  model = std::move(data);
  return {};
}

Result<PdfFunction> PdfFunction::Data::read(const Document& doc, const CosObject& object,
                                            FunctionBudget& budget, std::size_t depth) {
  if (depth > std::min<std::size_t>(32, doc.limits().max_nesting_depth)) {
    return depth_error();
  }
  auto resolved = doc.dereference(object);
  if (!resolved) {
    return resolved.error();
  }
  const auto* stream = resolved.value().as_stream();
  const auto* dict = stream ? &stream->dict : resolved.value().as_dict();
  if (!dict) {
    return invalid("Expected function dictionary or stream");
  }
  auto type_object = field(doc, *dict, "FunctionType");
  auto domain = numbers(doc, *dict, "Domain");
  auto range = numbers(doc, *dict, "Range");
  if (!type_object) {
    return type_object.error();
  }
  if (!domain) {
    return domain.error();
  }
  if (!range) {
    return range.error();
  }
  const auto type = type_object.value().as_int().value_or(-1);
  if (!valid_pairs(domain.value(), true) ||
      ((type == 0 || type == 4 || dict->contains("Range")) && !valid_pairs(range.value()))) {
    return invalid("Invalid function /Domain or /Range");
  }
  auto data = std::make_shared<Data>();
  data->domain = std::move(domain.value());
  data->range = std::move(range.value());
  data->outputs = data->range.size() / 2;
  if (type == 0 || type == 4) {
    if (!stream) {
      return invalid("Expected a sampled or calculator function stream");
    }
    auto bytes = doc.decode_stream(*stream);
    if (!bytes) {
      return bytes.error();
    }
    if (bytes.value().size() > budget.bytes) {
      return Error{ErrorCode::DecompressionLimitExceeded, 0, "Function stream budget exceeded"};
    }
    budget.bytes -= bytes.value().size();
    if (type == 0) {
      auto sampled =
          read_samples(doc, *dict, data->domain.size() / 2, data->range, std::move(bytes.value()));
      if (!sampled) {
        return sampled.error();
      }
      data->model = std::move(sampled.value());
    } else {
      // Repeated indirect subfunctions must share the compiled program budget.
      auto limits = doc.limits();
      limits.max_content_ops = budget.operations;
      auto program = detail::Calculator::compile(bytes.value(), limits);
      if (!program) {
        return program.error();
      }
      budget.operations -= program.value().size();
      data->model = std::move(program.value());
    }
  } else if (type == 2) {
    auto c0 = numbers(doc, *dict, "C0", {0}, max_components);
    auto c1 = numbers(doc, *dict, "C1", {1}, max_components);
    auto n = field(doc, *dict, "N");
    if (!c0) {
      return c0.error();
    }
    if (!c1) {
      return c1.error();
    }
    if (!n) {
      return n.error();
    }
    const auto exponent = n.value().as_number();
    if (data->domain.size() != 2 || c0.value().empty() || c0.value().size() != c1.value().size() ||
        (data->outputs && data->outputs != c0.value().size()) || !exponent ||
        !std::isfinite(*exponent)) {
      return invalid("Invalid exponential interpolation function");
    }
    data->outputs = c0.value().size();
    data->model = Exponential{std::move(c0.value()), std::move(c1.value()), *exponent};
  } else if (type == 3) {
    auto status = data->read_stitching(doc, *dict, budget, depth);
    if (!status) {
      return status.error();
    }
  } else {
    return invalid("Invalid /FunctionType");
  }
  return PdfFunction(std::move(data));
}

Result<PdfFunction> PdfFunction::parse(const Document& doc, const CosObject& object) {
  auto bytes = doc.limits().max_decompressed_bytes;
  return parse(doc, object, bytes);
}

Result<PdfFunction> PdfFunction::parse(const Document& doc, const CosObject& object,
                                       std::size_t& bytes_left) {
  const auto bytes = std::min(bytes_left, doc.limits().max_decompressed_bytes);
  FunctionBudget budget{
      bytes, std::min<std::size_t>(65536, doc.limits().max_container_elements),
      std::min(doc.limits().max_content_ops, doc.limits().max_container_elements)};
  auto result = Data::read(doc, object, budget, 0);
  if (result) {
    bytes_left -= bytes - budget.bytes;
  }
  return result;
}

std::size_t PdfFunction::inputs() const noexcept {
  return data_->domain.size() / 2;
}
std::size_t PdfFunction::outputs() const noexcept {
  return data_->outputs;
}

Result<Numbers> PdfFunction::evaluate(Values values) const {
  if (!valid_inputs(values, inputs())) {
    return invalid("Invalid function input");
  }
  std::array<double, max_components> storage;
  std::span<double> x(storage.data(), inputs());
  for (std::size_t i = 0; i < inputs(); ++i) {
    x[i] = std::clamp(values[i], data_->domain[2 * i], data_->domain[2 * i + 1]);
  }
  Numbers y(outputs());
  const auto& model = data_->model;
  if (const auto* sampled = std::get_if<Sampled>(&model)) {
    sampled->interpolate(x, data_->domain, y);
  } else if (const auto* exponential = std::get_if<Exponential>(&model)) {
    const double t = std::pow(x[0], exponential->exponent);
    if (!std::isfinite(t)) {
      return invalid("Undefined exponential interpolation");
    }
    for (std::size_t i = 0; i < y.size(); ++i) {
      y[i] = std::lerp(exponential->c0[i], exponential->c1[i], t);
    }
  } else if (const auto* stitching = std::get_if<Stitching>(&model)) {
    const auto& b = stitching->bounds;
    const auto it = std::upper_bound(b.begin() + 1, b.end() - 1, x[0]);
    const auto i = static_cast<std::size_t>(it - b.begin() - 1);
    // upper_bound skips empty intervals, except for a repeated upper domain
    // endpoint. In that case choose the final function's first encoded value.
    const auto t = b[i] == b[i + 1] ? 0. : (x[0] - b[i]) / (b[i + 1] - b[i]);
    auto sub = stitching->functions[i].evaluate(
        {std::lerp(stitching->encode[2 * i], stitching->encode[2 * i + 1], t)});
    if (!sub) {
      return sub.error();
    }
    y = std::move(sub.value());
  } else {
    auto status = std::get<detail::Calculator>(model).evaluate(x, y);
    if (!status) {
      return status.error();
    }
  }
  for (std::size_t i = 0; i < y.size(); ++i) {
    if (!std::isfinite(y[i])) {
      return invalid("Non-finite function result");
    }
    if (!data_->range.empty()) {
      y[i] = std::clamp(y[i], data_->range[2 * i], data_->range[2 * i + 1]);
    }
  }
  return y;
}

namespace detail {
namespace {

Triple bradford(Triple xyz) {
  const auto [x, y, z] = xyz;
  return {0.8951 * x + 0.2664 * y - 0.1614 * z, -0.7502 * x + 1.7135 * y + 0.0367 * z,
          0.0389 * x - 0.0685 * y + 1.0296 * z};
}

float srgb(double linear) {
  const double x = std::clamp(linear, 0.0, 1.0);
  return static_cast<float>(x <= 0.0031308 ? 12.92 * x : 1.055 * std::pow(x, 1 / 2.4) - 0.055);
}

}  // namespace

Triple lab_to_xyz(Triple lab, Triple white) {
  const auto f = [](double t) {
    constexpr double d = 6.0 / 29;
    return t > d ? t * t * t : 3 * d * d * (t - 4.0 / 29);
  };
  const double m = (lab[0] + 16) / 116;
  return {white[0] * f(m + lab[1] / 500), white[1] * f(m), white[2] * f(m - lab[2] / 200)};
}

Result<Triple> bradford_to_d65(Triple white) {
  const auto source = bradford(white);
  auto scale = bradford({0.95047, 1, 1.08883});
  for (std::size_t i = 0; i < 3; ++i) {
    if (source[i] <= 0 || !std::isfinite(source[i])) {
      return invalid("Invalid /WhitePoint");
    }
    scale[i] /= source[i];
  }
  return scale;
}

Result<RgbaColor> xyz_to_srgb(Triple xyz, Triple adaptation) {
  auto lms = bradford(xyz);
  for (std::size_t i = 0; i < 3; ++i) {
    lms[i] *= adaptation[i];
  }
  const auto [l, m, s] = lms;
  const double x = 0.9869929 * l - 0.1470543 * m + 0.1599627 * s;
  const double y = 0.4323053 * l + 0.5183603 * m + 0.0492912 * s;
  const double z = -0.0085287 * l + 0.0400428 * m + 0.9684867 * s;
  if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) {
    return invalid("Invalid CIE color transform");
  }
  return RgbaColor{srgb(3.2404542 * x - 1.5371385 * y - 0.4985314 * z),
                   srgb(-0.9692660 * x + 1.8760108 * y + 0.0415560 * z),
                   srgb(0.0556434 * x - 0.2040259 * y + 1.0572252 * z)};
}

}  // namespace detail

namespace {
using detail::Triple;

// Unprofiled DeviceCMYK has no unique colorimetry. Interpolate a generic
// coated-process palette in sRGB (paper, C, M, CM, Y, CY, MY, CMY), then
// overprint neutral black. This preserves detail where additive ink clipping
// would crush shadows, while solid K text still maps to display black.
RgbaColor device_cmyk(Values v) {
  constexpr Triple inks[] = {{255, 255, 255}, {0, 174, 239}, {236, 0, 140}, {46, 49, 146},
                             {255, 242, 0},   {0, 166, 81},  {237, 28, 36}, {35, 31, 32}};
  const auto mix = [](double a, double b, double t) { return a + t * (b - a); };
  const auto channel = [&](std::size_t i) {
    const auto plane = [&](std::size_t j) {
      return mix(mix(inks[j][i], inks[j + 1][i], v[0]), mix(inks[j + 2][i], inks[j + 3][i], v[0]),
                 v[1]);
    };
    return static_cast<float>(mix(plane(0), plane(4), v[2]) * (1 - v[3]) / 255);
  };
  return {channel(0), channel(1), channel(2)};
}

struct Cie {
  enum class Model { Gray, RGB, Lab } model = Model::Gray;
  Triple white{}, black{}, adaptation{};
  Numbers gamma, matrix;

  Result<RgbaColor> convert(Values v) const {
    Triple xyz{};
    if (model == Model::Gray) {
      const double intensity = std::pow(v[0], gamma[0]);
      for (std::size_t i = 0; i < 3; ++i) {
        xyz[i] = white[i] * intensity;
      }
    } else if (model == Model::RGB) {
      // PDF stores the three XYZ primary vectors consecutively.
      for (std::size_t channel = 0; channel < 3; ++channel) {
        const double intensity = std::pow(v[channel], gamma[channel]);
        for (std::size_t i = 0; i < 3; ++i) {
          xyz[i] += matrix[3 * channel + i] * intensity;
        }
      }
    } else {
      xyz = detail::lab_to_xyz({v[0], v[1], v[2]}, white);
    }
    for (std::size_t i = 0; i < 3; ++i) {
      xyz[i] = black[i] + xyz[i] * (1 - black[i] / white[i]);
    }
    return detail::xyz_to_srgb(xyz, adaptation);
  }
};

Numbers unit_ranges(std::size_t count) {
  Numbers ranges(2 * count);
  for (std::size_t i = 0; i < count; ++i) {
    ranges[2 * i + 1] = 1;
  }
  return ranges;
}

}  // namespace

struct PdfColorSpace::Data {
  enum class Kind { RGB, CMYK, Cie, Indexed, Tint, ICC, Pattern } kind = Kind::RGB;
  Numbers ranges;
  Cie cie;
  std::vector<RgbaColor> palette;
  PdfColorSpace alternate;
  std::optional<PdfFunction> tint;
  std::size_t tint_bytes = 0;
  std::optional<detail::IccProfile> icc;
  bool none = false;

  static Result<PdfColorSpace> read(const Document& doc, const CosObject& object,
                                    const CosDict* resources, std::size_t depth,
                                    detail::ResourceStore* cache);
  static Result<PdfColorSpace> parse(const Document& doc, const CosObject& object,
                                     const CosDict* resources, std::size_t depth,
                                     detail::ResourceStore* cache);
  Result<void> read_cie(const Document& doc, std::string_view name, const CosDict& dict);
  Result<void> read_icc(const Document& doc, const CosObject& object, cos::CosRef ref,
                        const CosDict* resources, std::size_t depth, detail::ResourceStore* cache);
  Result<void> read_palette(const Document& doc, const CosObject& high, const CosObject& lookup);
};

Result<void> PdfColorSpace::Data::read_icc(const Document& doc, const CosObject& object,
                                           cos::CosRef ref, const CosDict* resources,
                                           std::size_t depth, detail::ResourceStore* cache) {
  kind = Kind::ICC;
  const auto* stream = object.as_stream();
  const auto* profile = stream ? &stream->dict : object.as_dict();
  if (!profile) {
    return invalid("Invalid ICC profile");
  }
  std::size_t count = 0;
  auto transform = [&]() -> Result<detail::IccProfile> {
    auto n = field(doc, *profile, "N");
    if (!n) {
      return n.error();
    }
    const auto channels = n.value().as_int().value_or(0);
    if (channels != 1 && channels != 3 && channels != 4) {
      return invalid("Invalid ICC profile /N");
    }
    count = static_cast<std::size_t>(channels);
    auto range = numbers(doc, *profile, "Range", unit_ranges(count));
    if (!range) {
      return range.error();
    }
    if (range.value().size() != count * 2 || !valid_pairs(range.value())) {
      return invalid("Invalid ICC profile /Range");
    }
    ranges = std::move(range.value());
    if (!stream) {
      return invalid("Expected an ICC profile stream");
    }
    return cache ? cache->icc(ref, *stream, count) : detail::IccProfile::parse(doc, *stream, count);
  }();
  if (transform) {
    icc = std::move(transform.value());
    return {};
  }

  // Without a valid /N there is no safe implicit choice. An explicit
  // /Alternate can still establish the channel count in lenient mode.
  const auto* alt = profile->get("Alternate");
  if (doc.parse_mode() == ParseMode::Strict || (!count && !alt)) {
    return transform.error();
  }
  auto fallback = read(doc,
                       alt ? *alt
                           : CosObject::make_name(count == 1   ? "DeviceGray"
                                                  : count == 3 ? "DeviceRGB"
                                                               : "DeviceCMYK"),
                       resources, depth + 1, cache);
  if (!fallback) {
    return fallback.error();
  }
  const auto channels = fallback.value().components();
  if (fallback.value().is_pattern() || (count && count != channels) ||
      (channels != 1 && channels != 3 && channels != 4)) {
    return invalid("Invalid ICC profile /Alternate");
  }
  if (ranges.empty()) {
    ranges = unit_ranges(channels);
  }
  alternate = std::move(fallback.value());
  doc.add_diagnostic(
      {stream ? stream->raw_offset : 0, "Using ICC /Alternate: " + transform.error().message});
  return {};
}

Result<void> PdfColorSpace::Data::read_cie(const Document& doc, std::string_view name,
                                           const CosDict& dict) {
  kind = Kind::Cie;
  auto white = numbers(doc, dict, "WhitePoint");
  auto black = numbers(doc, dict, "BlackPoint", {0, 0, 0});
  if (!white) {
    return white.error();
  }
  if (!black) {
    return black.error();
  }
  if (white.value().size() != 3 || white.value()[1] != 1 || black.value().size() != 3) {
    return invalid("Invalid CIE reference points");
  }
  for (std::size_t i = 0; i < 3; ++i) {
    cie.white[i] = white.value()[i];
    cie.black[i] = black.value()[i];
    if (cie.black[i] < 0 || cie.white[i] <= cie.black[i]) {
      return invalid("Invalid CIE reference points");
    }
  }
  auto scale = detail::bradford_to_d65(cie.white);
  if (!scale) {
    return scale.error();
  }
  cie.adaptation = scale.value();
  if (name == "Lab") {
    cie.model = Cie::Model::Lab;
    auto range = numbers(doc, dict, "Range", {-100, 100, -100, 100});
    if (!range) {
      return range.error();
    }
    if (range.value().size() != 4 || !valid_pairs(range.value())) {
      return invalid("Invalid Lab /Range");
    }
    ranges = {0, 100};
    ranges.insert(ranges.end(), range.value().begin(), range.value().end());
  } else if (name == "CalGray") {
    auto gamma = field(doc, dict, "Gamma");
    if (!gamma) {
      return gamma.error();
    }
    cie.gamma = {gamma.value().is_null() ? 1 : gamma.value().as_number().value_or(0)};
    ranges = unit_ranges(1);
  } else {
    cie.model = Cie::Model::RGB;
    auto gamma = numbers(doc, dict, "Gamma", {1, 1, 1});
    auto matrix = numbers(doc, dict, "Matrix", {1, 0, 0, 0, 1, 0, 0, 0, 1});
    if (!gamma) {
      return gamma.error();
    }
    if (!matrix) {
      return matrix.error();
    }
    if (gamma.value().size() != 3 || matrix.value().size() != 9) {
      return invalid("Invalid CalRGB /Gamma or /Matrix");
    }
    cie.gamma = std::move(gamma.value());
    cie.matrix = std::move(matrix.value());
    ranges = unit_ranges(3);
  }
  if (std::ranges::any_of(cie.gamma, [](double g) { return g <= 0 || !std::isfinite(g); })) {
    return invalid("Invalid CIE /Gamma");
  }
  return {};
}

Result<void> PdfColorSpace::Data::read_palette(const Document& doc, const CosObject& high,
                                               const CosObject& lookup) {
  kind = Kind::Indexed;
  const auto hival = high.as_int().value_or(-1);
  if (hival < 0 || hival > 255 || alternate.is_indexed() || alternate.is_pattern()) {
    return invalid("Invalid Indexed base or high value");
  }
  ranges = {0, static_cast<double>(hival)};
  std::vector<std::byte> decoded;
  std::span<const std::byte> bytes;
  if (const auto* string = lookup.as_string()) {
    bytes = std::as_bytes(std::span(string->bytes));
  } else if (const auto* stream = lookup.as_stream()) {
    auto result = doc.decode_stream(*stream);
    if (!result) {
      return result.error();
    }
    decoded = std::move(result.value());
    bytes = decoded;
  } else {
    return invalid("Invalid Indexed lookup");
  }
  const auto count = static_cast<std::size_t>(hival) + 1;
  const auto channels = alternate.components();
  if (bytes.size() < count * channels) {
    return invalid("Truncated Indexed lookup");
  }
  // Expand once; per-pixel conversion is then a single table lookup.
  const auto decode = alternate.default_decode(8);
  Numbers components(channels);
  palette.reserve(count);
  for (std::size_t i = 0; i < count; ++i) {
    for (std::size_t j = 0; j < channels; ++j) {
      const auto t = std::to_integer<unsigned>(bytes[i * channels + j]) / 255.0;
      components[j] = std::lerp(decode[2 * j], decode[2 * j + 1], t);
    }
    auto color = alternate.convert(components);
    if (!color) {
      return color.error();
    }
    palette.push_back(color.value());
  }
  alternate = {};
  return {};
}

Result<PdfColorSpace> PdfColorSpace::Data::read(const Document& doc, const CosObject& object,
                                                const CosDict* resources, std::size_t depth,
                                                detail::ResourceStore* cache) {
  if (depth > std::min<std::size_t>(32, doc.limits().max_nesting_depth)) {
    return depth_error();
  }
  auto ref = object.as_ref();
  if (!cache || !ref) {
    return parse(doc, object, resources, depth, cache);
  }
  // Include depth so a cached subtree cannot bypass the nesting limit.
  const auto key = std::pair{*ref, depth};
  if (auto found = cache->colors.find(key); found != cache->colors.end()) {
    ++cache->stats.color_hits;
    return found->second;
  }
  const auto before = cache->name_lookups;
  auto result = parse(doc, object, resources, depth, cache);
  if (result && before == cache->name_lookups && cache->colors.size() < 256) {
    // Palettes have at most 256 entries. Don't retain potentially large
    // sampled tint functions or pin an ICC profile outside its LRU budget.
    for (auto* p = result.value().data_.get(); p; p = p->alternate.data_.get()) {
      if (p->tint || p->icc) {
        return result;
      }
    }
    cache->colors.emplace(key, result.value());
  }
  return result;
}

Result<PdfColorSpace> PdfColorSpace::Data::parse(const Document& doc, const CosObject& object,
                                                 const CosDict* resources, std::size_t depth,
                                                 detail::ResourceStore* cache) {
  auto direct = doc.dereference(object);
  if (!direct) {
    return direct.error();
  }
  const auto* array = direct.value().as_array();
  std::vector<CosObject> args;
  if (array) {
    if (array->elements.empty() || array->elements.size() > 5) {
      return invalid("Invalid color space array");
    }
    for (const auto& item : array->elements) {
      auto resolved = doc.dereference(item);
      if (!resolved) {
        return resolved.error();
      }
      args.push_back(std::move(resolved.value()));
    }
  } else {
    args.push_back(std::move(direct.value()));
  }
  if (!args[0].is_name()) {
    return invalid("Expected color space name");
  }
  const auto& name = args[0].as_name()->value;
  // Inline abbreviations have already been expanded by the content parser.
  // A resource called /G in a page or Form may identify a different color space.
  if (args.size() == 1 && resources && name != "DeviceGray" && name != "DeviceRGB" &&
      name != "DeviceCMYK" && name != "Pattern") {
    if (cache) {
      ++cache->name_lookups;
    }
    auto spaces = field(doc, *resources, "ColorSpace");
    if (!spaces) {
      return spaces.error();
    }
    if (const auto* definitions = spaces.value().as_dict()) {
      if (const auto* definition = definitions->get(name)) {
        return read(doc, *definition, resources, depth + 1, cache);
      }
    }
  }
  if (args.size() == 1 && (name == "DeviceGray" || name == "G")) {
    return PdfColorSpace{};
  }
  auto data = std::make_shared<Data>();
  if (name == "Pattern" && args.size() <= 2) {
    data->kind = Kind::Pattern;
    if (args.size() == 2) {
      auto base = read(doc, array->elements[1], resources, depth + 1, cache);
      if (!base) {
        return base.error();
      }
      if (base.value().is_pattern()) {
        return invalid("Pattern cannot be a pattern base color space");
      }
      data->alternate = std::move(base).value();
      data->ranges = data->alternate.data_ ? data->alternate.data_->ranges : Numbers{0, 1};
    }
  } else if (args.size() == 1) {
    if (name == "DeviceRGB" || name == "RGB") {
      data->ranges = unit_ranges(3);
    } else if (name == "DeviceCMYK" || name == "CMYK") {
      data->kind = Kind::CMYK;
      data->ranges = unit_ranges(4);
    } else {
      return Error{ErrorCode::NotFound, 0, "Unknown color space /" + name};
    }
  } else if ((name == "CalGray" || name == "CalRGB" || name == "Lab") && args.size() == 2 &&
             args[1].is_dict()) {
    auto status = data->read_cie(doc, name, *args[1].as_dict());
    if (!status) {
      return status.error();
    }
  } else if ((name == "Indexed" || name == "I") && args.size() == 4) {
    auto base = read(doc, array->elements[1], resources, depth + 1, cache);
    if (!base) {
      return base.error();
    }
    data->alternate = std::move(base.value());
    auto status = data->read_palette(doc, args[2], args[3]);
    if (!status) {
      return status.error();
    }
  } else if ((name == "Separation" && args.size() == 4) ||
             (name == "DeviceN" && (args.size() == 4 || args.size() == 5))) {
    data->kind = Kind::Tint;
    std::size_t count = 1;
    if (name == "Separation") {
      if (!args[1].is_name()) {
        return invalid("Invalid Separation colorant");
      }
      data->none = args[1].as_name()->value == "None";
    } else {
      const auto* names = args[1].as_array();
      if (!names || names->elements.empty() || names->elements.size() > max_components) {
        return invalid("Invalid DeviceN colorants");
      }
      count = names->elements.size();
      data->none = true;
      for (const auto& item : names->elements) {
        auto colorant = doc.dereference(item);
        if (!colorant) {
          return colorant.error();
        }
        if (!colorant.value().is_name()) {
          return invalid("Invalid DeviceN colorant");
        }
        data->none &= colorant.value().as_name()->value == "None";
      }
    }
    auto alternate = read(doc, array->elements[2], resources, depth + 1, cache);
    if (!alternate) {
      return alternate.error();
    }
    if (alternate.value().is_indexed() || alternate.value().is_pattern() ||
        (alternate.value().data_ && alternate.value().data_->kind == Kind::Tint)) {
      return invalid("Invalid tint transform alternate color space");
    }
    auto available = doc.limits().max_decompressed_bytes;
    auto tint = PdfFunction::parse(doc, args[3], available);
    data->tint_bytes = doc.limits().max_decompressed_bytes - available;
    if (!tint) {
      return tint.error();
    }
    if (tint.value().inputs() != count ||
        tint.value().outputs() != alternate.value().components()) {
      return invalid("Incorrect tint transform dimensions");
    }
    data->ranges = unit_ranges(count);
    data->alternate = std::move(alternate.value());
    data->tint = std::move(tint.value());
  } else if (name == "ICCBased" && args.size() == 2) {
    const auto ref = array->elements[1].as_ref().value_or(cos::CosRef{});
    if (auto ok = data->read_icc(doc, args[1], ref, resources, depth, cache); !ok) {
      return ok.error();
    }
  } else {
    return invalid("Invalid or unsupported color space /" + name);
  }
  return PdfColorSpace(std::move(data));
}

Result<PdfColorSpace> PdfColorSpace::resolve(const Document& doc, const CosObject& object,
                                             const CosDict* resources) {
  return Data::read(doc, object, resources, 0, nullptr);
}

Result<PdfColorSpace> detail::ResourceStore::color(const CosObject& object,
                                                   const CosDict* resources) {
  return PdfColorSpace::Data::read(doc, object, resources, 0, this);
}

Result<void> detail::ResourceStore::charge_color(const PdfColorSpace& space,
                                                 std::size_t& bytes_left) {
  // A function or mesh shading keeps its complete input space alive after
  // cache eviction. Include large stream payloads in the page's budget.
  for (auto* p = space.data_.get(); p; p = p->alternate.data_.get()) {
    const auto bytes = p->icc ? p->icc->bytes() : p->tint_bytes;
    if (bytes > bytes_left) {
      return Error{ErrorCode::DecompressionLimitExceeded, 0, "Shading color space byte limit"};
    }
    bytes_left -= bytes;
  }
  return {};
}

std::size_t PdfColorSpace::components() const noexcept {
  return data_ ? data_->ranges.size() / 2 : 1;
}

bool PdfColorSpace::is_device_gray() const noexcept {
  return !data_;
}

bool PdfColorSpace::is_device_rgb() const noexcept {
  return data_ && data_->kind == Data::Kind::RGB;
}

bool PdfColorSpace::has_direct_samples() const noexcept {
  if (is_device_rgb() || is_device_gray()) {
    return true;
  }
  if (data_->kind != Data::Kind::ICC) {
    return false;
  }
  for (std::size_t i = 0; i < data_->ranges.size(); i += 2) {
    if (data_->ranges[i] != 0 || data_->ranges[i + 1] != 1) {
      return false;
    }
  }
  return data_->icc ? data_->icc->is_srgb()
                    : data_->alternate.is_device_rgb() || data_->alternate.is_device_gray();
}

bool PdfColorSpace::is_indexed() const noexcept {
  return data_ && data_->kind == Data::Kind::Indexed;
}

bool PdfColorSpace::is_pattern() const noexcept {
  return data_ && data_->kind == Data::Kind::Pattern;
}

Numbers PdfColorSpace::initial_color() const {
  if (!data_) {
    return {0};
  }
  if (is_pattern() && components()) {
    return data_->alternate.initial_color();
  }
  if (data_->kind == Data::Kind::CMYK) {
    return {0, 0, 0, 1};
  }
  if (data_->kind == Data::Kind::Tint) {
    return Numbers(components(), 1);
  }
  Numbers initial(components());
  for (std::size_t i = 0; i < initial.size(); ++i) {
    initial[i] = std::clamp(0.0, data_->ranges[2 * i], data_->ranges[2 * i + 1]);
  }
  return initial;
}

Numbers PdfColorSpace::default_decode(unsigned bits) const {
  if (is_pattern() && components()) {
    return data_->alternate.default_decode(bits);
  }
  if (is_indexed()) {
    return {0, static_cast<double>((std::uint64_t{1} << std::min(32U, bits)) - 1)};
  }
  return data_ ? data_->ranges : Numbers{0, 1};
}

Result<RgbaColor> PdfColorSpace::convert(Values values) const {
  if (!valid_inputs(values, components())) {
    return invalid("Invalid color components");
  }
  if (!data_) {
    const auto g = static_cast<float>(std::clamp(values[0], 0.0, 1.0));
    return RgbaColor{g, g, g};
  }
  std::array<double, max_components> storage;
  std::span<double> v(storage.data(), values.size());
  for (std::size_t i = 0; i < v.size(); ++i) {
    v[i] = std::clamp(values[i], data_->ranges[2 * i], data_->ranges[2 * i + 1]);
  }

  switch (data_->kind) {
    case Data::Kind::Pattern:
      if (v.empty()) {
        return invalid("Colored pattern has no underlying color");
      }
      return data_->alternate.convert(v);
    case Data::Kind::RGB:
      return RgbaColor{static_cast<float>(v[0]), static_cast<float>(v[1]),
                       static_cast<float>(v[2])};
    case Data::Kind::CMYK:
      return device_cmyk(v);
    case Data::Kind::Cie:
      return data_->cie.convert(v);
    case Data::Kind::Indexed:
      return data_->palette[static_cast<std::size_t>(std::round(v[0]))];
    case Data::Kind::ICC:
      if (data_->icc) {
        // Lab images may declare physical L*, a*, b* ranges. ICC tables
        // consume normalized codes for these channels.
        if (data_->icc->is_lab() && data_->ranges[1] > 1) {
          v[0] /= 100;
          v[1] = (v[1] + 128) / 255;
          v[2] = (v[2] + 128) / 255;
        }
        return data_->icc->convert(v);
      }
      return data_->alternate.convert(v);
    case Data::Kind::Tint: {
      if (data_->none) {
        return RgbaColor{0, 0, 0, 0};
      }
      auto transformed = data_->tint->evaluate(v);
      if (!transformed) {
        return transformed.error();
      }
      return data_->alternate.convert(transformed.value());
    }
  }
  return invalid("Invalid color space");
}

}  // namespace vellum::render
