#include "shading.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <utility>

#include "vellum/doc/document.hpp"

namespace vellum::render::detail {
namespace {

using Triangle = MeshGeometry::Triangle;
using Net = std::array<Point, 16>;
using Values = std::span<const double>;
constexpr std::size_t max_channels = 32;

Error invalid(std::string message) {
  return {ErrorCode::SyntaxError, 0, std::move(message)};
}
Error too_large() {
  return {ErrorCode::DecompressionLimitExceeded, 0, "Mesh exceeds byte limit"};
}
Error too_many() {
  return {ErrorCode::ContainerLimitExceeded, 0, "Mesh vertex or triangle limit exceeded"};
}

}  // namespace

struct PatchData {
  std::vector<Net> patches;
  std::vector<double> corners;
  std::size_t channels = 0;

  Values colors(std::size_t i) const {
    return Values(corners).subspan(4 * channels * i, 4 * channels);
  }
  std::size_t bytes() const {
    return patches.capacity() * sizeof(Net) + corners.capacity() * sizeof(double);
  }
};

Result<RgbaColor> shading_color(const ShadingColor& color, Values inputs) {
  std::array<double, max_channels> components;
  if (!color.functions.empty()) {
    std::size_t used = 0;
    for (const auto& function : color.functions) {
      auto result = function.evaluate(inputs);
      if (!result) {
        return result.error();
      }
      const auto& values = result.value();
      if (values.size() > components.size() - used) {
        return invalid("Too many shading function outputs");
      }
      std::ranges::copy(values, components.data() + used);
      used += values.size();
    }
    inputs = Values(components).first(used);
  }
  auto converted = color.space.convert(inputs);
  if (!converted) {
    return converted.error();
  }
  auto sample = color.stencil.value_or(converted.value());
  sample.a *= color.alpha;
  return sample;
}

Result<std::vector<double>> shading_array(const doc::Document& doc, const cos::CosDict& dict,
                                          std::string_view key, std::size_t count) {
  const auto* object = dict.get(key);
  if (!object) {
    return invalid("Missing shading /" + std::string(key));
  }
  auto resolved = doc.dereference(*object);
  if (!resolved) {
    return resolved.error();
  }
  const auto* array = resolved.value().as_array();
  if (!array || array->elements.size() != count || count > doc.limits().max_container_elements) {
    return invalid("Invalid shading /" + std::string(key));
  }
  std::vector<double> values;
  values.reserve(count);
  for (const auto& item : array->elements) {
    auto direct = doc.dereference(item);
    if (!direct) {
      return direct.error();
    }
    auto n = direct.value().as_number();
    if (!n || !std::isfinite(*n)) {
      return invalid("Expected a finite number in shading array");
    }
    values.push_back(*n);
  }
  return values;
}

std::size_t mesh_bytes(const MeshGeometry& mesh) {
  return mesh.vertices.capacity() * sizeof(Point) + mesh.samples.capacity() * sizeof(double) +
         mesh.triangles.capacity() * sizeof(Triangle) + (mesh.patches ? mesh.patches->bytes() : 0);
}

namespace {

struct Budget {
  std::size_t elements, triangles, bytes;

  Result<void> reserve(MeshGeometry& mesh, std::size_t points, std::size_t faces,
                       std::size_t channels) const {
    if (points > elements || points > std::numeric_limits<std::uint32_t>::max() ||
        faces > triangles || faces > elements) {
      return too_many();
    }
    const auto vertex_size = sizeof(Point) + channels * sizeof(double);
    if (points > bytes / vertex_size || faces > (bytes - points * vertex_size) / sizeof(Triangle)) {
      return too_large();
    }
    mesh.vertices.reserve(points);
    mesh.samples.reserve(points * channels);
    mesh.triangles.reserve(faces);
    return {};
  }
};

struct Format {
  unsigned coord, sample, flag;
  std::size_t channels;
  Values decode;
};

// Records are size-checked before reading. Coordinates can span five bytes,
// including 32-bit fields starting partway through a byte.
struct Bits {
  std::span<const std::byte> bytes;
  const Format& format;
  std::size_t bit = 0;

  std::size_t left() const { return bytes.size() * 8 - bit; }
  void align() { bit = (bit + 7) & ~std::size_t{7}; }
  unsigned read(unsigned count) {
    unsigned value = 0;
    while (count) {
      const auto tail = 8U - static_cast<unsigned>(bit % 8);
      const auto take = std::min(count, tail);
      const auto chunk = std::to_integer<unsigned>(bytes[bit / 8]) >> (tail - take);
      value = (value << take) | (chunk & ((1U << take) - 1));
      bit += take;
      count -= take;
    }
    return value;
  }
  unsigned flag() { return read(format.flag) & 3U; }
  double number(std::size_t index, unsigned count) {
    const auto t = read(count) / static_cast<double>((std::uint64_t{1} << count) - 1);
    return std::lerp(format.decode[2 * index], format.decode[2 * index + 1], t);
  }
  Point point() { return {number(0, format.coord), number(1, format.coord)}; }
  void tuple(std::vector<double>& samples) {
    for (std::size_t j = 0; j < format.channels; ++j) {
      samples.push_back(number(j + 2, format.sample));
    }
  }
};

void lattice(MeshGeometry& mesh, std::uint32_t start, std::uint32_t columns, std::uint32_t rows,
             bool patch = false) {
  // Type 5 follows stream order. On a folded patch, larger v takes
  // precedence, then larger u. The first curve (p00..p03) runs along v.
  for (std::uint32_t outer = 1; outer < (patch ? columns : rows); ++outer) {
    for (std::uint32_t inner = 1; inner < (patch ? rows : columns); ++inner) {
      const auto x = patch ? outer : inner;
      const auto y = patch ? inner : outer;
      const auto i = start + (y - 1) * columns + (x - 1);
      mesh.triangles.push_back({i, i + 1, i + columns});
      mesh.triangles.push_back({i + 1, i + columns, i + columns + 1});
    }
  }
}

Result<void> read_triangles(Bits reader, std::size_t columns, MeshGeometry& mesh, Budget budget) {
  const auto& format = reader.format;
  const auto stride = (format.flag + 2 * format.coord + format.channels * format.sample + 7) / 8;
  const auto count = reader.bytes.size() / stride;
  if (count < 3 || reader.bytes.size() % stride != 0) {
    return invalid("Truncated mesh vertices");
  }
  if (count > budget.elements || count > std::numeric_limits<std::uint32_t>::max()) {
    return too_many();
  }
  std::size_t faces = 0;
  if (columns) {
    if (columns < 2 || count % columns || count / columns < 2) {
      return invalid("Incomplete mesh lattice");
    }
    faces = 2 * (columns - 1) * (count / columns - 1);
  } else {
    // Preflight each new face, ignoring the two flags after a zero as specified.
    auto check = reader;
    for (std::size_t i = 0; i < count; ++faces) {
      check.bit = 8 * (i * stride);
      const auto flag = check.flag();
      if ((i == 0 && flag) || flag == 3 || (!flag && count - i < 3)) {
        return invalid("Invalid free-form triangle edge flag or vertex count");
      }
      i += flag ? 1 : 3;
    }
  }
  auto status = budget.reserve(mesh, count, faces, format.channels);
  if (!status) {
    return status.error();
  }
  std::uint32_t next = 0;
  for (std::uint32_t i = 0; i < count; ++i) {
    const auto flag = reader.flag();
    mesh.vertices.push_back(reader.point());
    reader.tuple(mesh.samples);
    reader.align();
    if (!columns && next == i) {
      if (flag == 0) {
        mesh.triangles.push_back({i, i + 1, i + 2});
        next += 3;
      } else {
        const auto previous = mesh.triangles.back();
        mesh.triangles.push_back({previous[flag == 1 ? 1U : 0U], previous[2], i});
        ++next;
      }
    }
  }
  if (columns) {
    lattice(mesh, 0, static_cast<std::uint32_t>(columns),
            static_cast<std::uint32_t>(count / columns));
  }
  return {};
}

Point lerp(Point a, Point b, double t) {
  return {std::lerp(a.x, b.x, t), std::lerp(a.y, b.y, t)};
}

// Elevate the linear blends of opposite boundary curves to cubic degree,
// then subtract the elevated bilinear blend of the four corners.
void coons(Net& p) {
  for (unsigned y : {1U, 2U}) {
    const double v = y / 3.;
    const auto left = lerp(p[0], p[12], v);
    const auto right = lerp(p[3], p[15], v);
    for (unsigned x : {1U, 2U}) {
      const double u = x / 3.;
      const auto a = lerp(p[x], p[12 + x], v);
      const auto b = lerp(p[4 * y], p[4 * y + 3], u);
      const auto c = lerp(left, right, u);
      p[4 * y + x] = {a.x + b.x - c.x, a.y + b.y - c.y};
    }
  }
}

Result<PatchData> read_patches(Bits reader, unsigned points, Budget budget) {
  const auto& f = reader.format;
  // Unlike a Type 4 vertex, a patch packs all its fields consecutively.
  // Count complete records first so allocations cannot grow beyond the budget.
  auto count_records = [&](bool align) -> std::size_t {
    auto check = reader;
    std::size_t count = 0;
    while (check.left() >= 8) {
      const auto flag = check.flag();
      const auto size =
          (points - (flag ? 4U : 0U)) * 2 * f.coord + (flag ? 2U : 4U) * f.channels * f.sample;
      if (size > check.left() || (flag && !count)) {
        return 0;
      }
      check.bit += size;
      if (align) {
        check.align();
      }
      ++count;
    }
    return count;
  };
  auto count = count_records(false);
  const bool align = !count;
  if (align) {
    count = count_records(true);  // Also accept streams padding individual patches.
  }
  if (!count) {
    return invalid("Malformed or truncated patch mesh");
  }
  if (count > budget.elements || count > budget.triangles / 2) {
    return too_many();
  }
  if (count > budget.bytes / (sizeof(Net) + 4 * f.channels * sizeof(double))) {
    return too_large();
  }
  PatchData data;
  data.channels = f.channels;
  data.patches.reserve(count);
  data.corners.reserve(count * f.channels * 4);
  // PDF lists the perimeter in order, then the four internal controls.
  constexpr unsigned order[] = {0, 1, 2, 3, 7, 11, 15, 14, 13, 12, 8, 4, 5, 6, 10, 9};
  for (std::size_t i = 0; i < count; ++i) {
    const auto flag = reader.flag();
    Net patch{};
    if (flag) {
      const auto& prev = data.patches.back();
      for (unsigned j = 0; j < 4; ++j) {
        patch[j] = prev[order[(flag * 3 + j) % 12]];
      }
      const auto previous = data.colors(i - 1);
      for (unsigned j = 0; j < 2; ++j) {
        for (std::size_t c = 0; c < f.channels; ++c) {
          data.corners.push_back(previous[((flag + j) % 4) * f.channels + c]);
        }
      }
    }
    for (unsigned j = flag ? 4U : 0U; j < points; ++j) {
      patch[order[j]] = reader.point();
    }
    if (points == 12) {
      coons(patch);
    }
    for (unsigned j = flag ? 2U : 0U; j < 4; ++j) {
      reader.tuple(data.corners);
    }
    if (align) {
      reader.align();
    }
    data.patches.push_back(patch);
  }
  return data;
}

double difference(const Matrix3x2& m, Point a, Point b, Point c, Point d) {
  const auto x = (a.x - b.x) + (d.x - c.x);
  const auto y = (a.y - b.y) + (d.y - c.y);
  const auto length = std::hypot(m.a * x + m.c * y, m.b * x + m.d * y);
  return std::isfinite(length) ? length : std::numeric_limits<double>::infinity();
}

constexpr double tolerance = .125;  // pixels, for both the interior and edge approximation

// Bound error in *device* pixels. With h the cell width, bilinear interpolation
// has error <= h^2 (max|Suu|+max|Svv|)/8. Replacing it with two triangles adds
// at most h^2 max|Suv|/4. Bézier derivatives lie in the convex hull of their
// scaled control differences. Bound color interpolation separately.
double patch_error(const Net& p, Values colors, const Matrix3x2& m) {
  double uu = 0, vv = 0, uv = 0;
  for (unsigned i = 0; i < 16; ++i) {
    if (i % 4 < 2) {
      uu = std::max(uu, difference(m, p[i], p[i + 1], p[i + 1], p[i + 2]));
    }
    if (i < 8) {
      vv = std::max(vv, difference(m, p[i], p[i + 4], p[i + 4], p[i + 8]));
    }
    if (i % 4 < 3 && i < 12) {
      uv = std::max(uv, difference(m, p[i], p[i + 1], p[i + 4], p[i + 5]));
    }
  }
  double error = (6 * (uu + vv) / 8 + 9 * uv / 4) / tolerance;
  const auto n = colors.size() / 4;
  for (std::size_t i = 0; i < n; ++i) {
    const double delta = (colors[i] - colors[n + i]) + (colors[2 * n + i] - colors[3 * n + i]);
    error = std::max(error, std::abs(delta) * 128);  // 1/512 for a unit component.
  }
  return error;
}

// Recursive de Casteljau splitting evaluates the whole row with shared
// endpoints. Applying it to both axes gives the bicubic tensor surface.
void split(Point a, Point b, Point c, Point d, Point* out, std::size_t step, std::size_t cells) {
  if (cells == 1) {
    *out = a;
    out[step] = d;
    return;
  }
  const auto ab = lerp(a, b, .5), bc = lerp(b, c, .5), cd = lerp(c, d, .5);
  const auto left = lerp(ab, bc, .5), right = lerp(bc, cd, .5);
  const auto center = lerp(left, right, .5);
  split(a, ab, left, center, out, step, cells / 2);
  split(center, right, cd, d, out + (cells / 2) * step, step, cells / 2);
}

// Match independently encoded boundaries even if the two surfaces need
// different interior subdivisions. The edge's own control points alone
// determine its polyline. Any finer vertices lie on the same chords.
void match_edge(const Matrix3x2& m, const Point* p, std::size_t step, Point* out,
                std::size_t stride, std::size_t cells) {
  const auto curvature = std::max(difference(m, p[0], p[step], p[step], p[2 * step]),
                                  difference(m, p[step], p[2 * step], p[2 * step], p[3 * step]));
  auto segment = cells;
  for (auto error = 6 * curvature / 8 / tolerance; segment > 1 && error > 1; error *= .25) {
    segment /= 2;
  }
  if (segment == 1) {
    return;
  }
  for (std::size_t i = 0; i < cells; i += segment) {
    for (std::size_t j = 1; j < segment; ++j) {
      out[(i + j) * stride] = lerp(out[i * stride], out[(i + segment) * stride],
                                   static_cast<double>(j) / static_cast<double>(segment));
    }
  }
}

void subdivide(const Matrix3x2& m, const Net& net, Values colors, std::size_t cells,
               MeshGeometry& mesh, std::vector<Point>& rows) {
  const auto start = mesh.vertices.size();
  const auto width = cells + 1;
  mesh.vertices.resize(start + width * width);
  rows.resize(4 * width);
  for (std::size_t i = 0; i < 4; ++i) {
    const auto* p = net.data() + i * 4;
    split(p[0], p[1], p[2], p[3], rows.data() + i * width, 1, cells);
  }
  for (std::size_t x = 0; x < width; ++x) {
    split(rows[x], rows[x + width], rows[x + 2 * width], rows[x + 3 * width],
          mesh.vertices.data() + start + x, width, cells);
  }
  auto* grid = mesh.vertices.data() + start;
  match_edge(m, net.data(), 1, grid, 1, cells);
  match_edge(m, net.data() + 12, 1, grid + width * cells, 1, cells);
  match_edge(m, net.data(), 4, grid, width, cells);
  match_edge(m, net.data() + 3, 4, grid + cells, width, cells);
  const auto n = colors.size() / 4;
  for (std::size_t y = 0; y < width; ++y) {
    const auto u = static_cast<double>(y) / static_cast<double>(cells);
    for (std::size_t x = 0; x < width; ++x) {
      const auto v = static_cast<double>(x) / static_cast<double>(cells);
      for (std::size_t j = 0; j < n; ++j) {
        const auto a = std::lerp(colors[j], colors[n + j], v);
        const auto b = std::lerp(colors[3 * n + j], colors[2 * n + j], v);
        mesh.samples.push_back(std::lerp(a, b, u));
      }
    }
  }
  lattice(mesh, static_cast<std::uint32_t>(start), static_cast<std::uint32_t>(width),
          static_cast<std::uint32_t>(width), true);
}

Result<void> tessellate(const PatchData& data, const Matrix3x2& matrix, MeshGeometry& mesh,
                        Budget budget, std::size_t max_depth) {
  const auto count = data.patches.size();
  if (count > budget.triangles / 2 || count > budget.elements) {
    return too_many();
  }
  if (count > budget.bytes / sizeof(std::size_t)) {
    return too_large();
  }
  budget.bytes -= count * sizeof(std::size_t);
  std::vector<std::size_t> sizes(count);
  std::size_t faces = 0, points = 0, largest = 1;
  for (std::size_t i = 0; i < count; ++i) {
    double error = patch_error(data.patches[i], data.colors(i), matrix);
    if (!std::isfinite(error)) {
      return invalid("Non-finite patch geometry");
    }
    std::size_t cells = 1;
    for (std::size_t depth = 0; error > 1; ++depth) {
      if (depth >= max_depth) {
        return Error{ErrorCode::NestingDepthExceeded, 0, "Patch subdivision depth exceeded"};
      }
      if (cells > (budget.triangles - faces) / 8 / cells) {
        return too_many();
      }
      cells *= 2;
      error *= .25;
    }
    if (cells > (budget.triangles - faces) / 2 / cells ||
        cells + 1 > (budget.elements - points) / (cells + 1)) {
      return too_many();
    }
    faces += 2 * cells * cells;
    points += (cells + 1) * (cells + 1);
    largest = std::max(largest, cells);
    sizes[i] = cells;
  }
  const auto scratch = 4 * (largest + 1) * sizeof(Point);
  if (scratch > budget.bytes) {
    return too_large();
  }
  budget.bytes -= scratch;
  auto status = budget.reserve(mesh, points, faces, data.channels);
  if (!status) {
    return status.error();
  }
  std::vector<Point> rows;
  rows.reserve(4 * (largest + 1));
  for (std::size_t i = 0; i < count; ++i) {
    subdivide(matrix, data.patches[i], data.colors(i), sizes[i], mesh, rows);
  }
  return {};
}

std::size_t channels(const ShadingColor& color) {
  return color.functions.empty() ? color.space.components() : 1;
}

}  // namespace

Result<MeshShading> read_mesh(const doc::Document& doc, const cos::CosStream& stream, int type,
                              ShadingColor color, Matrix3x2 transform, std::size_t triangles,
                              std::size_t bytes) {
  const auto& dict = stream.dict;
  const auto field = [&](std::string_view key) -> Result<unsigned> {
    const auto* value = dict.get(key);
    if (!value) {
      return invalid("Missing mesh /" + std::string(key));
    }
    auto entry = doc.dereference(*value);
    if (!entry) {
      return entry.error();
    }
    const auto n = entry.value().as_int().value_or(0);
    if (n < 1 || n > std::numeric_limits<unsigned>::max()) {
      return invalid("Invalid mesh /" + std::string(key));
    }
    return static_cast<unsigned>(n);
  };
  auto coord = field("BitsPerCoordinate");
  auto sample = field("BitsPerComponent");
  auto extra = field(type == 5 ? "VerticesPerRow" : "BitsPerFlag");
  if (!coord || !sample || !extra) {
    return !coord ? coord.error() : !sample ? sample.error() : extra.error();
  }
  constexpr unsigned allowed[] = {1, 2, 4, 8, 12, 16, 24, 32};
  if (std::ranges::find(allowed, coord.value()) == std::end(allowed) ||
      std::ranges::find(allowed, sample.value()) == std::end(allowed) || sample.value() > 16 ||
      (type != 5 && extra.value() != 2 && extra.value() != 4 && extra.value() != 8)) {
    return invalid("Invalid mesh bit widths");
  }
  const auto n = channels(color);
  auto decode = shading_array(doc, dict, "Decode", 4 + n * 2);
  if (!decode) {
    return decode.error();
  }
  const Format format{coord.value(), sample.value(), type == 5 ? 0U : extra.value(), n,
                      decode.value()};
  auto decoded = doc.decode_stream(stream);
  if (!decoded) {
    return decoded.error();
  }
  const auto length = decoded.value().size();
  if (length > bytes || length > std::numeric_limits<std::size_t>::max() / 8) {
    return too_large();
  }
  Bits reader{decoded.value(), format};
  const auto& limits = doc.limits();
  Budget budget{limits.max_container_elements, triangles, bytes - length};
  auto mesh = std::make_shared<MeshGeometry>();
  if (type <= 5) {
    auto status = read_triangles(reader, type == 5 ? extra.value() : 0U, *mesh, budget);
    if (!status) {
      return status.error();
    }
  } else {
    auto patches = read_patches(reader, type == 6 ? 12U : 16U, budget);
    if (!patches) {
      return patches.error();
    }
    mesh->patches = std::make_shared<const PatchData>(std::move(patches).value());
    if (mesh->patches->bytes() > budget.bytes) {
      return too_large();
    }
    budget.bytes -= mesh->patches->bytes();
    auto status = tessellate(*mesh->patches, transform, *mesh, budget, limits.max_nesting_depth);
    if (!status) {
      return status.error();
    }
  }
  return MeshShading{std::move(color), std::move(mesh)};
}

Result<void> MeshCache::prepare(const DrawShading& cmd, const MeshShading& mesh, double scale,
                                const SecurityLimits& limits, std::size_t& bytes_left,
                                std::size_t& triangles_left) {
  const auto n = channels(mesh.color);
  if (!mesh.geometry || !n || n > max_channels || !std::isfinite(mesh.color.alpha)) {
    return invalid("Invalid mesh data");
  }
  const auto& data = *mesh.geometry;
  if (data.triangles.size() > triangles_left ||
      data.triangles.size() > limits.max_container_elements ||
      data.vertices.size() > limits.max_container_elements) {
    return too_many();
  }
  if (mesh_bytes(data) > limits.max_decompressed_bytes) {
    return too_large();
  }
  if (data.samples.size() / n != data.vertices.size() || data.samples.size() % n ||
      (data.patches && data.patches->channels != n)) {
    return invalid("Mesh sample count does not match vertices");
  }
  for (const auto& triangle : data.triangles) {
    if (std::ranges::max(triangle) >= data.vertices.size()) {
      return invalid("Mesh vertex index out of range");
    }
  }
  if (data.patches && scale > 1) {
    auto& refined = refined_[&cmd];
    const auto matrix = Matrix3x2::multiply(cmd.transform, Matrix3x2::scale(scale, scale));
    Budget budget{limits.max_container_elements, triangles_left, bytes_left};
    auto status = tessellate(*data.patches, matrix, refined, budget, limits.max_nesting_depth);
    if (!status) {
      return status.error();
    }
    bytes_left -= mesh_bytes(refined);
    triangles_left -= refined.triangles.size();
  } else {
    triangles_left -= data.triangles.size();
  }
  return {};
}

Result<void> reserve_samples(std::atomic_size_t& remaining, std::size_t count) {
  auto available = remaining.load(std::memory_order_relaxed);
  do {
    if (count > available) {
      return Error{ErrorCode::ContainerLimitExceeded, 0,
                   "Shading or soft mask sample budget exceeded"};
    }
  } while (
      !remaining.compare_exchange_weak(available, available - count, std::memory_order_relaxed));
  return {};
}

Result<std::vector<RgbaColor>> MeshCache::sample(const DrawShading& cmd, const MeshShading& mesh,
                                                 double scale, Window window,
                                                 std::atomic_size_t& remaining) const {
  // Paint the shading once, even on shared edges or where patches overlap.
  // A negative alpha distinguishes unpainted pixels from transparent ink.
  if (auto status = reserve_samples(remaining, window.area()); !status) {
    return status.error();
  }
  RgbaColor empty;
  empty.a = -1;
  std::vector<RgbaColor> band(window.area(), mesh.color.background.value_or(empty));
  const auto it = refined_.find(&cmd);
  const auto& data = it == refined_.end() ? *mesh.geometry : it->second;
  const auto n = channels(mesh.color);
  const auto matrix = Matrix3x2::multiply(cmd.transform, Matrix3x2::scale(scale, scale));
  const auto edge = [](Point p, Point q, Point r) {
    return (q.x - p.x) * (r.y - p.y) - (q.y - p.y) * (r.x - p.x);
  };
  std::array<double, max_channels> values;
  for (const auto& [i, j, k] : data.triangles) {
    const auto a = matrix.transform_point(data.vertices[i]);
    const auto b = matrix.transform_point(data.vertices[j]);
    const auto c = matrix.transform_point(data.vertices[k]);
    const auto area = edge(a, b, c);
    if (!std::isfinite(area)) {
      return invalid("Non-finite mesh triangle");
    }
    if (area == 0) {
      continue;
    }
    const Rect bounds{std::min({a.x, b.x, c.x}), std::min({a.y, b.y, c.y}),
                      std::max({a.x, b.x, c.x}), std::max({a.y, b.y, c.y})};
    const auto w = window.crop(bounds, 1);
    if (w.empty()) {
      continue;
    }
    // A small stream may repeat page-sized triangles thousands of times.
    if (auto status = reserve_samples(remaining, w.area()); !status) {
      return status.error();
    }
    for (auto y = w.top; y < w.bottom; ++y) {
      for (auto x = w.left; x < w.right; ++x) {
        const Point p{x + .5, y + .5};
        const auto u = edge(b, c, p) / area;
        const auto v = edge(c, a, p) / area;
        const auto t = edge(a, b, p) / area;
        if (!(u >= -1e-12 && v >= -1e-12 && t >= -1e-12)) {
          continue;
        }
        for (std::size_t z = 0; z < n; ++z) {
          values[z] = u * data.samples[n * i + z] + v * data.samples[n * j + z] +
                      t * data.samples[n * k + z];
        }
        auto sample = shading_color(mesh.color, Values(values).first(n));
        if (!sample) {
          return sample.error();
        }
        const auto offset = static_cast<std::size_t>(y - window.top) * (window.right - window.left);
        band[offset + x - window.left] = sample.value();
      }
    }
  }
  return band;
}

}  // namespace vellum::render::detail
