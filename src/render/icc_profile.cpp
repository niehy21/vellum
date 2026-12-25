#include "icc_profile.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <string_view>
#include <vector>

#include "cie.hpp"
#include "vellum/doc/document.hpp"

namespace vellum::render::detail {
namespace {

using Bytes = std::span<const std::byte>;
using Tags = std::map<std::string_view, Bytes>;
using Channels = std::array<double, 4>;
constexpr Triple d50{0.9642, 1, 0.8249};

Error invalid(const char* message) {
  return {ErrorCode::SyntaxError, 0, std::string("Invalid ICC ") + message};
}

Error limit(const char* message) {
  return {ErrorCode::ContainerLimitExceeded, 0, std::string("ICC limit exceeded: ") + message};
}

// All reads are relative to an already bounded tag, processing element or
// sample table. ICC integers and fixed-point numbers are big endian.
unsigned u8(Bytes bytes, std::size_t offset) {
  return std::to_integer<unsigned>(bytes[offset]);
}

unsigned u16(Bytes bytes, std::size_t offset) {
  return (u8(bytes, offset) << 8) | u8(bytes, offset + 1);
}

std::uint32_t u32(Bytes bytes, std::size_t offset) {
  return (u16(bytes, offset) << 16) | u16(bytes, offset + 2);
}

double fixed(Bytes bytes, std::size_t offset) {
  return static_cast<std::int32_t>(u32(bytes, offset)) / 65536.0;
}

std::string_view signature(Bytes bytes, std::size_t offset = 0) {
  return {reinterpret_cast<const char*>(bytes.data() + offset), 4};
}

Result<Tags> read_tags(Bytes bytes, const SecurityLimits& limits) {
  const std::size_t count = u32(bytes, 128);
  if (count > std::min<std::size_t>(4096, limits.max_container_elements)) {
    return limit("tag count");
  }
  const auto end = 132 + 12 * count;
  if (end > bytes.size()) {
    return invalid("tag directory");
  }
  Tags tags;
  std::map<std::size_t, std::size_t> blocks;
  for (std::size_t pos = 132; pos < end; pos += 12) {
    const std::size_t offset = u32(bytes, pos + 4), size = u32(bytes, pos + 8);
    if (offset % 4 || offset < end || offset > bytes.size() || size < 8 ||
        size > bytes.size() - offset) {
      return invalid("tag extent");
    }
    if (!tags.emplace(signature(bytes, pos), bytes.subspan(offset, size)).second) {
      return invalid("duplicate tag");
    }
    // Curves often share an entire data block. Partial aliases are invalid.
    if (blocks.emplace(offset, size).first->second != size) {
      return invalid("shared tag extent");
    }
  }
  std::size_t next = end;
  for (const auto& [offset, size] : blocks) {
    if (offset < next) {
      return invalid("overlapping tags");
    }
    next = offset + size;
  }
  return tags;
}

struct Table {
  Bytes samples;
  std::size_t width = 2;

  double at(std::size_t index) const {
    return width == 1 ? u8(samples, index) / 255.0 : u16(samples, 2 * index) / 65535.0;
  }
};

struct Curve {
  Table table;
  // ICC.1 parametricCurveType arguments in file order. The default exponent
  // and slope implement identity for omitted processing stages.
  std::array<double, 7> p{1, 1, 0, 0, 0, 0, 0};
  unsigned type = 0;

  double apply(double x) const {
    x = std::clamp(x, 0.0, 1.0);
    if (!table.samples.empty()) {
      const auto last = table.samples.size() / table.width - 1;
      const double t = x * static_cast<double>(last);
      const auto i = std::min(static_cast<std::size_t>(t), last - 1);
      return std::lerp(table.at(i), table.at(i + 1), t - static_cast<double>(i));
    }
    const auto [g, a, b, c, d, e, f] = p;
    if (type == 0) {
      return g == 1 ? x : std::pow(x, g);
    }
    // Types 1 and 2 use a cut at -b/a, with a constant lower segment.
    const auto base = std::max(0.0, a * x + b);
    const auto value = type <= 2 ? std::pow(base, g) + c
                       : x < d   ? c * x + f
                                 : std::pow(base, g) + e;
    return std::clamp(value, 0.0, 1.0);
  }

  Result<std::size_t> read(Bytes bytes, const SecurityLimits& limits) {
    if (bytes.size() < 12) {
      return invalid("curve header");
    }
    std::size_t length = 12;
    if (signature(bytes) == "curv") {
      const std::size_t count = u32(bytes, 8);
      if (count > limits.max_container_elements) {
        return limit("curve entries");
      }
      if (count > (bytes.size() - 12) / 2) {
        return invalid("curve table");
      }
      if (count == 1) {
        p[0] = u16(bytes, 12) / 256.0;
      } else if (count > 1) {
        table.samples = bytes.subspan(12, count * 2);
      }
      length += 2 * count;
    } else if (signature(bytes) == "para") {
      constexpr std::array<std::size_t, 5> sizes{1, 3, 4, 5, 7};
      type = u16(bytes, 8);
      if (type >= sizes.size() || sizes[type] > (bytes.size() - 12) / 4) {
        return invalid("parametric curve");
      }
      for (std::size_t j = 0; j < sizes[type]; ++j, length += 4) {
        p[j] = fixed(bytes, length);
      }
    } else {
      return invalid("curve type");
    }
    // Bound the powered branch over its entire domain before evaluating pixels.
    if (p[0] <= 0 || p[1] <= 0 ||
        (type >= 3 && p[4] <= 1 && p[1] * std::max(0.0, p[4]) + p[2] < 0) ||
        !std::isfinite(std::pow(std::max(0.0, p[1] + p[2]), p[0]))) {
      return invalid("curve coefficients");
    }
    return length;
  }
};

Result<void> read_curves(Bytes bytes, std::span<Curve> curves, const SecurityLimits& limits) {
  for (auto& curve : curves) {
    auto length = curve.read(bytes, limits);
    if (!length) {
      return length.error();
    }
    const auto padding = (4 - length.value() % 4) % 4;
    bytes = bytes.subspan(length.value());
    bytes = bytes.subspan(std::min(padding, bytes.size()));
  }
  return {};
}

struct Grid {
  Table table;
  std::array<std::size_t, 4> sizes{}, strides{};
  std::size_t dimensions = 0;

  Result<std::size_t> read(Bytes bytes, std::size_t channels, std::size_t width,
                           const SecurityLimits& limits) {
    if (width != 1 && width != 2) {
      return invalid("CLUT precision");
    }
    const auto budget = std::min<std::size_t>(4 * 1024 * 1024, limits.max_container_elements);
    std::size_t nodes = 1;
    dimensions = channels;
    // ICC's last input varies fastest, with three adjacent output samples.
    for (std::size_t i = channels; i-- > 0;) {
      if (sizes[i] < 2) {
        return invalid("CLUT extent");
      }
      if (nodes > budget / sizes[i]) {
        return limit("CLUT nodes");
      }
      strides[i] = 3 * nodes;
      nodes *= sizes[i];
    }
    const auto length = nodes * 3 * width;
    if (length > bytes.size()) {
      return invalid("truncated CLUT");
    }
    table = {bytes.first(length), width};
    return length;
  }

  Triple interpolate(const Channels& input) const {
    Channels fraction{};
    std::size_t base = 0;
    for (std::size_t i = 0; i < dimensions; ++i) {
      const double pos = input[i] * static_cast<double>(sizes[i] - 1);
      const auto left = std::min(static_cast<std::size_t>(pos), sizes[i] - 2);
      base += left * strides[i];
      fraction[i] = pos - static_cast<double>(left);
    }
    Triple out{};
    const auto add = [&](std::size_t index, double weight) {
      for (std::size_t i = 0; i < 3; ++i) {
        out[i] += weight * table.at(index + i);
      }
    };
    if (dimensions == 3) {
      // The descending fractional coordinates select one of the six
      // tetrahedra along the cell's (0,0,0) to (1,1,1) diagonal.
      std::array<std::size_t, 3> order{0, 1, 2};
      std::sort(order.begin(), order.end(),
                [&](auto a, auto b) { return fraction[a] > fraction[b]; });
      double remaining = 1;
      for (auto axis : order) {
        add(base, remaining - fraction[axis]);
        remaining = fraction[axis];
        base += strides[axis];
      }
      add(base, remaining);
    } else {
      // Linear interpolation for Gray and quadrilinear for CMYK.
      for (unsigned corner = 0; corner < (1U << dimensions); ++corner) {
        double weight = 1;
        auto index = base;
        for (std::size_t i = 0; i < dimensions; ++i) {
          if (corner & (1U << i)) {
            index += strides[i];
            weight *= fraction[i];
          } else {
            weight *= 1 - fraction[i];
          }
        }
        add(index, weight);
      }
    }
    return out;
  }
};

struct Matrix {
  std::array<double, 12> values{1, 0, 0, 0, 1, 0, 0, 0, 1};

  Triple apply(Triple input) const {
    Triple output{};
    for (std::size_t i = 0; i < 3; ++i) {
      output[i] = values[9 + i];
      for (std::size_t j = 0; j < 3; ++j) {
        output[i] += values[i * 3 + j] * input[j];
      }
    }
    return output;
  }
};

}  // namespace

struct IccProfile::Data {
  std::vector<std::byte> bytes;
  enum class Model { Gray, Rgb, Lut } model = Model::Rgb;
  bool srgb = false, lab_input = false, lab_pcs = false;
  std::size_t channels = 0;
  double pcs_scale = 1;
  std::array<Curve, 4> input;
  std::array<Curve, 3> middle, output;
  Grid grid;
  Matrix matrix;

  Result<void> read(const SecurityLimits& limits);
  Result<void> read_mft(Bytes tag, bool wide, const SecurityLimits& limits);
  Result<void> read_mab(Bytes tag, const SecurityLimits& limits);
  bool canonical_srgb() const;
  Triple xyz(std::span<const double> values) const;
};

Result<void> IccProfile::Data::read_mft(Bytes tag, bool wide, const SecurityLimits& limits) {
  // The leading matrix is only applicable for a PCSXYZ input. None of
  // the supported A2B device encodings use that stage.
  const std::size_t header = wide ? 52 : 48;
  if (tag.size() < header) {
    return invalid("lut header");
  }
  const std::size_t width = wide ? 2 : 1;
  const std::size_t in = wide ? u16(tag, 48) : 256;
  const std::size_t out = wide ? u16(tag, 50) : 256;
  if (in < 2 || out < 2 || in > 4096 || out > 4096) {
    return invalid("lut table size");
  }
  if (std::max(in, out) > limits.max_container_elements) {
    return limit("lut entries");
  }
  grid.sizes.fill(u8(tag, 10));
  tag = tag.subspan(header);
  if (tag.size() < channels * in * width) {
    return invalid("lut input tables");
  }
  for (std::size_t i = 0; i < channels; ++i) {
    input[i].table = {tag.first(in * width), width};
    tag = tag.subspan(in * width);
  }
  auto used = grid.read(tag, channels, width, limits);
  if (!used) {
    return used.error();
  }
  tag = tag.subspan(used.value());
  if (tag.size() < 3 * out * width) {
    return invalid("lut output tables");
  }
  for (auto& curve : output) {
    curve.table = {tag.first(out * width), width};
    tag = tag.subspan(out * width);
  }
  // lut16Type uses legacy Lab (0xff00 = 100 L*) even in ICC v4.
  // For non-standard 8-bit XYZ use the high byte of u1Fixed15.
  pcs_scale = lab_pcs ? (wide ? 65535.0 / 65280 : 1.0) : (wide ? 65535.0 / 32768 : 255.0 / 128);
  return {};
}

Result<void> IccProfile::Data::read_mab(Bytes tag, const SecurityLimits& limits) {
  if (tag.size() < 32) {
    return invalid("mAB header");
  }
  // Offsets are relative to the tag. Elements can be in any order and
  // multiple curve sets can share an offset.
  std::array<std::size_t, 5> offsets{};
  for (std::size_t i = 0; i < offsets.size(); ++i) {
    const auto n = u32(tag, 12 + 4 * i);
    if (n && (n < 32 || n >= tag.size() || n % 4)) {
      return invalid("mAB offset");
    }
    offsets[i] = n;
  }
  const auto element = [&](std::size_t start) {
    auto end = tag.size();
    for (const auto offset : offsets) {
      if (offset > start) {
        end = std::min(end, offset);
      }
    }
    return tag.subspan(start, end - start);
  };
  const auto [b, mat, m, clut, a] = offsets;
  if (!b || bool(a) != bool(clut) || bool(m) != bool(mat) || (!clut && channels != 3)) {
    return invalid("mAB processing stages");
  }
  if (a) {
    if (auto ok = read_curves(element(a), std::span(input).first(channels), limits); !ok) {
      return ok.error();
    }
    const auto block = element(clut);
    if (block.size() < 20) {
      return invalid("mAB CLUT header");
    }
    for (std::size_t i = 0; i < channels; ++i) {
      grid.sizes[i] = u8(block, i);
    }
    if (auto ok = grid.read(block.subspan(20), channels, u8(block, 16), limits); !ok) {
      return ok.error();
    }
  }
  if (m) {
    if (auto ok = read_curves(element(m), middle, limits); !ok) {
      return ok.error();
    }
    const auto block = element(mat);
    if (block.size() < 48) {
      return invalid("mAB matrix");
    }
    for (std::size_t i = 0; i < 12; ++i) {
      matrix.values[i] = fixed(block, 4 * i);
    }
  }
  pcs_scale = lab_pcs ? 1 : 65535.0 / 32768;
  return read_curves(element(b), output, limits);
}

bool IccProfile::Data::canonical_srgb() const {
  // Check primaries and all 256 input codes, never the profile name. Allow
  // the rounding of common D50 matrix variants and sampled 16-bit curves.
  constexpr std::array<double, 9> reference{0.43607, 0.38506, 0.14308, 0.22250, 0.71688,
                                            0.06062, 0.01393, 0.09710, 0.71417};
  for (std::size_t i = 0; i < reference.size(); ++i) {
    if (std::abs(matrix.values[i] - reference[i]) > 0.00035) {
      return false;
    }
  }
  for (unsigned code = 0; code < 256; ++code) {
    const auto value = code / 255.0;
    const auto linear = value <= 0.04045 ? value / 12.92 : std::pow((value + 0.055) / 1.055, 2.4);
    for (std::size_t channel = 0; channel < 3; ++channel) {
      if (std::abs(input[channel].apply(value) - linear) > 0.00004) {
        return false;
      }
    }
  }
  return true;
}

Result<void> IccProfile::Data::read(const SecurityLimits& limits) {
  if (bytes.size() < 132 || u32(bytes, 0) != bytes.size() || signature(bytes, 36) != "acsp" ||
      (u8(bytes, 8) != 2 && u8(bytes, 8) != 4)) {
    return invalid("header");
  }
  const auto space = signature(bytes, 16), pcs = signature(bytes, 20);
  lab_input = space == "Lab ";
  lab_pcs = pcs == "Lab ";
  if ((!lab_pcs && pcs != "XYZ ") ||
      !((channels == 1 && space == "GRAY") || (channels == 3 && (space == "RGB " || lab_input)) ||
        (channels == 4 && space == "CMYK"))) {
    return invalid("color space or /N");
  }
  auto directory = read_tags(bytes, limits);
  if (!directory) {
    return directory.error();
  }
  const auto get = [&](std::string_view key) {
    const auto found = directory.value().find(key);
    return found == directory.value().end() ? Bytes{} : found->second;
  };
  if (const auto lut = get("A2B0"); !lut.empty()) {
    model = Model::Lut;
    if (lut.size() < 12 || u8(lut, 8) != channels || u8(lut, 9) != 3) {
      return invalid("A2B0 dimensions");
    }
    const auto type = signature(lut);
    if (type == "mft1" || type == "mft2") {
      return read_mft(lut, type == "mft2", limits);
    }
    if (type == "mAB " && u8(bytes, 8) == 4) {
      return read_mab(lut, limits);
    }
    return invalid("A2B0 encoding");
  }
  if (space == "GRAY") {
    model = Model::Gray;
    if (auto ok = input[0].read(get("kTRC"), limits); !ok) {
      return ok.error();
    }
    return {};
  }
  if (space != "RGB " || lab_pcs) {
    return invalid("profile missing A2B0");
  }
  constexpr std::string_view columns[] = {"rXYZ", "gXYZ", "bXYZ"};
  constexpr std::string_view curves[] = {"rTRC", "gTRC", "bTRC"};
  for (std::size_t i = 0; i < 3; ++i) {
    const auto column = get(columns[i]);
    if (column.size() < 20 || signature(column) != "XYZ ") {
      return invalid("matrix column");
    }
    for (std::size_t j = 0; j < 3; ++j) {
      matrix.values[3 * j + i] = fixed(column, 8 + 4 * j);
    }
    if (auto ok = input[i].read(get(curves[i]), limits); !ok) {
      return ok.error();
    }
  }
  srgb = canonical_srgb();
  return {};
}

Triple IccProfile::Data::xyz(std::span<const double> values) const {
  Channels mapped{};
  for (std::size_t i = 0; i < channels; ++i) {
    mapped[i] = input[i].apply(values[i]);
  }
  if (model == Model::Gray) {
    const auto gray = mapped[0];
    return lab_pcs ? lab_to_xyz({100 * gray, 0, 0}, d50)
                   : Triple{d50[0] * gray, gray, d50[2] * gray};
  }
  Triple result{mapped[0], mapped[1], mapped[2]};
  if (model == Model::Rgb) {
    return matrix.apply(result);
  }
  if (grid.dimensions) {
    result = grid.interpolate(mapped);
  }
  for (std::size_t i = 0; i < 3; ++i) {
    result[i] = middle[i].apply(result[i]);
  }
  result = matrix.apply(result);
  for (std::size_t i = 0; i < 3; ++i) {
    result[i] = output[i].apply(result[i]) * pcs_scale;
  }
  if (lab_pcs) {
    for (auto& value : result) {
      value = std::min(1.0, value);
    }
    return lab_to_xyz({100 * result[0], 255 * result[1] - 128, 255 * result[2] - 128}, d50);
  }
  return result;
}

Result<IccProfile> IccProfile::parse(const doc::Document& doc, const cos::CosStream& stream,
                                     std::size_t channels) {
  auto decoded = doc.decode_stream(stream);
  if (!decoded) {
    return decoded.error();
  }
  auto data = std::make_shared<Data>();
  data->bytes = std::move(decoded.value());
  data->channels = channels;
  if (auto ok = data->read(doc.limits()); !ok) {
    return ok.error();
  }
  return IccProfile(std::move(data));
}

std::size_t IccProfile::bytes() const noexcept {
  return sizeof(Data) + data_->bytes.capacity();
}

bool IccProfile::is_srgb() const noexcept {
  return data_->srgb;
}

bool IccProfile::is_lab() const noexcept {
  return data_->lab_input;
}

Result<RgbaColor> IccProfile::convert(std::span<const double> components) const {
  if (data_->srgb) {
    return RgbaColor{static_cast<float>(components[0]), static_cast<float>(components[1]),
                     static_cast<float>(components[2])};
  }
  static const auto adaptation = bradford_to_d65(d50).value();
  return xyz_to_srgb(data_->xyz(components), adaptation);
}

}  // namespace vellum::render::detail
