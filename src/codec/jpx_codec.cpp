#include <cmath>
#include <stdexcept>
#include <utility>

#include "codec_limits.hpp"
#include "jpx_internal.hpp"

namespace vellum::codec {
namespace jpx {
namespace {

struct Channel {
  unsigned component = 0, depth = 0, column = 0;
  bool palette = false;
};

struct Container {
  unsigned width = 0, height = 0, components = 0, bpc = 0;
  unsigned space = 0, entries = 0, row_size = 0;
  Bytes icc, palette, map, definitions, depths;
  std::array<Channel, 4> channels{};
  std::array<unsigned, 4> offsets{}, formats{};

  void read_header(Reader in, Workspace& memory);
  void configure(const Grid& grid, ImageInfo& info, Workspace& memory);
  unsigned lookup(unsigned index, const Channel& channel) const;
};

constexpr unsigned tag(const char (&s)[5]) {
  return (unsigned(s[0]) << 24) | (unsigned(s[1]) << 16) | (unsigned(s[2]) << 8) | unsigned(s[3]);
}

std::pair<unsigned, Reader> box(Reader& in) {
  const auto available = in.data.size();
  Coord size = in.u32();
  const auto type = in.u32();
  if (!size)
    size = available;
  else if (size == 1) {
    size = Coord{in.u32()} << 32;
    size |= in.u32();
  }
  const auto prefix = available - in.data.size();
  require(size >= prefix && size <= available, "Invalid JP2 box length");
  return {type, Reader{in.take(static_cast<std::size_t>(size) - prefix)}};
}

void Container::read_header(Reader in, Workspace& memory) {
  std::size_t boxes = 0;
  while (!in.data.empty()) {
    memory.count(++boxes);
    auto [type, arg] = box(in);
    require(components || type == tag("ihdr"), "Missing JP2 image header");
    switch (type) {
      case tag("ihdr"):
        require(!components && arg.data.size() == 14, "Invalid JP2 ihdr");
        height = arg.u32();
        width = arg.u32();
        components = arg.u16();
        bpc = arg.u8();
        require(width && height && components && components <= 4 && arg.u8() == 7,
                "Invalid JP2 image");
        break;
      case tag("bpcc"):
        require(depths.empty() && arg.data.size() == components, "Invalid JP2 bpcc");
        depths = arg.data;
        break;
      case tag("colr"): {
        if (space || !icc.empty())
          break;
        const auto method = arg.u8();
        arg.take(2);
        if (method == 1) {
          const auto id = arg.u32();
          if (id == 16 || id == 17 || id == 18 || id == 12)
            space = id;
        } else if (method == 2 || method == 3) {
          require(!arg.data.empty(), "Empty JP2 profile");
          limit(arg.data.size() <= memory.limits.max_decompressed_bytes, "JP2 profile limit");
          icc = arg.data;
        }
        break;
      }
      case tag("pclr"): {
        require(!entries, "Duplicate JP2 palette");
        entries = arg.u16();
        const auto columns = arg.u8();
        require(entries && columns && columns <= 4, "Invalid JP2 palette size");
        memory.count(entries);
        for (unsigned i = 0; i < columns; ++i) {
          offsets[i] = row_size;
          formats[i] = arg.u8() + 1;
          const auto depth = (formats[i] - 1) % 128 + 1;
          require(depth <= 16, "Invalid JP2 palette depth");
          row_size += (depth + 7) / 8;
        }
        require(arg.data.size() == row_size * entries, "Invalid JP2 palette data");
        palette = arg.data;
        break;
      }
      case tag("cmap"):
        require(
            map.empty() && !arg.data.empty() && arg.data.size() <= 16 && arg.data.size() % 4 == 0,
            "Invalid JP2 component mapping");
        map = arg.data;
        break;
      case tag("cdef"):
        require(definitions.empty() && !arg.data.empty(), "Invalid JP2 channel definitions");
        definitions = arg.data;
        break;
    }
  }
}

unsigned Container::lookup(unsigned index, const Channel& channel) const {
  const auto i = row_size * std::min(index, entries - 1) + offsets[channel.column];
  Reader entry{palette.subspan(i)};
  auto value = channel.depth > 8 ? entry.u16() : entry.u8();
  if (formats[channel.column] > 128)
    value ^= 1U << (channel.depth - 1);
  return value & ((1U << channel.depth) - 1);
}

void Container::configure(const Grid& grid, ImageInfo& info, Workspace& memory) {
  info.width = grid.image.width();
  info.height = grid.image.height();
  if (components) {
    require(width == info.width && height == info.height && components == grid.count,
            "JP2 header disagrees with SIZ");
    for (unsigned c = 0; c < components; ++c) {
      const auto& comp = grid.components[c];
      const auto format =
          bpc == 255 && !depths.empty() ? std::to_integer<unsigned>(depths[c]) : bpc;
      require(format == comp.depth - 1 + (comp.is_signed ? 128 : 0),
              "JP2 sample depth disagrees with SIZ");
    }
  }
  info.channels = map.empty() ? grid.count : static_cast<unsigned>(map.size() / 4);
  limit(info.channels <= memory.limits.max_jpx_components, "JP2 channel limit");
  require(!entries || !map.empty(), "Missing JP2 component map");
  Reader mappings{map};
  for (unsigned c = 0; c < info.channels; ++c) {
    auto& channel = channels[c];
    channel.component = c;
    if (!map.empty()) {
      channel.component = mappings.u16();
      const auto type = mappings.u8();
      channel.column = mappings.u8();
      require(channel.component < grid.count && type <= 1 && channel.column < formats.size() &&
                  (type ? formats[channel.column] != 0 : channel.column == 0),
              "Invalid JP2 channel");
      channel.palette = type == 1;
    }
    channel.depth = channel.palette ? (formats[channel.column] - 1) % 128 + 1
                                    : grid.components[channel.component].depth;
    info.bits = std::max(info.bits, channel.depth);
  }
  if (!definitions.empty()) {
    Reader defs{definitions};
    const auto count = defs.u16();
    require(count <= info.channels && defs.data.size() == count * 6, "Invalid JP2 cdef size");
    std::array<bool, 4> used{}, assigned{};
    auto source = channels;
    for (unsigned i = 0; i < count; ++i) {
      const auto index = defs.u16(), kind = defs.u16(), assoc = defs.u16();
      require(index < info.channels && (kind <= 2 || kind == 65535),
              "Invalid JP2 channel definition");
      if (kind == 65535 || (!kind && (!assoc || assoc == 65535)))
        continue;
      const auto dest = kind ? info.channels - 1 : assoc - 1;
      require(dest < info.channels && !assigned[dest] && !used[index], "Conflicting JP2 channels");
      if (kind)
        info.alpha = kind;
      channels[dest] = source[index];
      used[index] = assigned[dest] = true;
    }
    unsigned next = 0;
    for (unsigned i = 0; i < info.channels; ++i) {
      if (!assigned[i]) {
        while (used[next]) ++next;
        channels[i] = source[next++];
      }
    }
  }
  if (space)
    info.color_channels = space == 17 ? 1U : space == 12 ? 4U : 3U;
  if (icc.size() >= 20) {
    const auto sig = Reader{icc.subspan(16)}.u32();
    if (sig == tag("GRAY"))
      info.color_channels = 1;
    if (sig == tag("RGB "))
      info.color_channels = 3;
    if (sig == tag("CMYK"))
      info.color_channels = 4;
  }
  require(space != 18 || info.channels >= 3, "Invalid JP2 sYCC");
}

Bytes unwrap(Bytes input, Container& file, Workspace& memory) {
  if (Reader{input}.u16() == 0xff4f)
    return input;
  Reader in{input};
  auto [type, sig] = box(in);
  require(type == tag("jP  ") && sig.data.size() == 4 && sig.u32() == 0x0d0a870a,
          "Invalid JP2 signature");
  auto [brand, ftyp] = box(in);
  require(brand == tag("ftyp") && ftyp.data.size() >= 8 && ftyp.data.size() % 4 == 0,
          "Invalid JP2 file type");
  Bytes codestream;
  std::size_t boxes = 2;
  while (!in.data.empty()) {
    memory.count(++boxes);
    auto [id, arg] = box(in);
    if (id == tag("jp2h")) {
      require(!file.components, "Duplicate JP2 header");
      file.read_header(arg, memory);
    } else if (id == tag("jp2c") && codestream.empty()) {
      require(file.components && !arg.data.empty(), "Invalid JP2 codestream");
      codestream = arg.data;
    }
  }
  require(!codestream.empty(), "Missing JP2 codestream");
  return codestream;
}

Grid read_grid(Reader in, Workspace& memory) {
  const auto& limits = memory.limits;
  Grid grid{};
  in.u16();
  auto& r = grid.image;
  r.x1 = in.u32();
  r.y1 = in.u32();
  r.x0 = in.u32();
  r.y0 = in.u32();
  grid.tw = in.u32();
  grid.th = in.u32();
  grid.tx = in.u32();
  grid.ty = in.u32();
  grid.count = in.u16();
  require(r.x0 < r.x1 && r.y0 < r.y1 && grid.tx <= r.x0 && grid.ty <= r.y0 &&
              grid.tx + grid.tw > r.x0 && grid.ty + grid.th > r.y0 && grid.count,
          "Invalid JPEG 2000 grid");
  limit(r.width() <= limits.max_jpx_dimension && r.height() <= limits.max_jpx_dimension &&
            grid.count <= 4 && grid.count <= limits.max_jpx_components,
        "JPEG 2000 dimension or component limit");
  const auto nx = ceil_div(r.x1 - grid.tx, grid.tw), ny = ceil_div(r.y1 - grid.ty, grid.th);
  limit(nx * ny <= 65535 && nx * ny <= limits.max_jpx_tiles, "JPEG 2000 tile limit");
  grid.columns = static_cast<unsigned>(nx);
  grid.tiles = static_cast<unsigned>(nx * ny);
  memory.count(grid.tiles);
  for (unsigned i = 0; i < grid.count; ++i) {
    const auto type = in.u8();
    auto& c = grid.components[i];
    c = {(type & 127) + 1, in.u8(), in.u8(), type >= 128};
    require(c.depth <= 16 && c.dx && c.dy, "Invalid JPEG 2000 component");
  }
  require(in.data.empty(), "Invalid SIZ length");
  return grid;
}

Bytes header_bytes(Reader& in, bool main) {
  const auto start = in.data;
  while (true) {
    const auto before = in.data;
    const auto code = in.marker();
    if (code == (main ? 0x90U : 0x93U)) {
      if (main)
        in.data = before;
      return start.first(start.size() - before.size());
    }
    if (code < 0x30 || code > 0x3f)
      in.segment();
  }
}

List<Part> tile_parts(Workspace& memory, Reader in, Reader ppm) {
  List<Part> parts{&memory};
  const bool packed = !ppm.data.empty();
  while (true) {
    const auto code = in.marker();
    if (code == 0xd9)
      break;
    require(code == 0x90 && in.u16() == 10, "Expected SOT");
    const auto tile = in.u16(), length = in.u32(), index = in.u8(), total = in.u8();
    // Psot is measured from the FF90 itself, excluding marker fill bytes.
    require((length == 0 || length >= 14) && in.data.size() >= 2, "Invalid tile-part size");
    const auto extent = length ? length - 12 : in.data.size() - 2;
    Reader part{in.take(extent)};
    const auto header = header_bytes(part, false);
    Bytes headers;
    if (packed)
      headers = ppm.take(ppm.u32());
    memory.count(parts.size() + 1);
    parts.push_back({tile, index, total, header, part.data, headers});
  }
  require(ppm.data.empty() && in.data.empty(), "Trailing JPEG 2000 data");
  std::ranges::sort(parts, {}, [](const Part& p) { return std::pair{p.tile, p.index}; });
  return parts;
}

void inverse_color(std::array<double, 4>& v, bool reversible) {
  const double y = v[0], cb = v[1], cr = v[2];
  if (reversible) {
    v[1] = y - std::floor((cb + cr) / 4);
    v[0] = v[1] + cr;
    v[2] = v[1] + cb;
  } else {
    v[0] = y + 1.402 * cr;
    v[1] = y - 0.344136 * cb - 0.714136 * cr;
    v[2] = y + 1.772 * cb;
  }
}

void write_tile(const Grid& grid, Rect tile, const Header& header, const Planes& planes,
                const Container& file, const ImageInfo& info, std::vector<std::byte>& output) {
  const auto maximum = (1U << info.bits) - 1;
  const auto stride = output.size() / info.height;
  for (Coord y = tile.y0; y < tile.y1; ++y) {
    auto row =
        std::span(output).subspan(static_cast<std::size_t>(y - grid.image.y0) * stride, stride);
    auto bit = static_cast<std::size_t>(tile.x0 - grid.image.x0) * info.channels * info.bits;
    for (Coord x = tile.x0; x < tile.x1; ++x) {
      std::array<double, 4> values{};
      for (unsigned c = 0; c < grid.count; ++c) {
        const auto& comp = grid.components[c];
        const auto& plane = planes[c];
        const auto& b = plane.bounds;
        if (plane.pixels.empty())
          continue;
        const auto ix = std::clamp(x / comp.dx, b.x0, b.x1 - 1) - b.x0;
        const auto iy = std::clamp(y / comp.dy, b.y0, b.y1 - 1) - b.y0;
        values[c] = plane.pixels[static_cast<std::size_t>(iy * b.width() + ix)];
      }
      if (header.transform)
        inverse_color(values, header.coding[0].reversible);
      else if (file.space == 18)
        inverse_color(values, false);
      for (unsigned i = 0; i < info.channels; ++i) {
        const auto& channel = file.channels[i];
        const auto& comp = grid.components[channel.component];
        const auto center = 1U << (comp.depth - 1);
        // Signed components already have zero DC offset. Bias the signed
        // range to unsigned PDF sample codes only at the output boundary.
        const double sample = std::round(values[channel.component]) + (comp.is_signed ? 0 : center);
        const double bias = comp.is_signed && !channel.palette ? center : 0;
        unsigned value = static_cast<unsigned>(std::clamp(sample + bias, 0.0, 2.0 * center - 1));
        if (channel.palette)
          value = file.lookup(value, channel);
        const auto range = (1U << channel.depth) - 1;
        value = (value * maximum + range / 2) / range;
        for (auto left = info.bits; left;) {
          const auto free = 8U - static_cast<unsigned>(bit % 8);
          const auto n = std::min(left, free);
          left -= n;
          row[bit / 8] |= static_cast<std::byte>(((value >> left) & ((1U << n) - 1)) << (free - n));
          bit += n;
        }
      }
    }
  }
}

std::vector<std::byte> decode(Bytes input, const SecurityLimits& limits, ImageInfo* metadata) {
  Workspace memory(limits);
  Container file;
  Reader in{unwrap(input, file, memory)};
  require(in.marker() == 0x4f && in.marker() == 0x51, "Missing JPEG 2000 SOC/SIZ");
  const auto grid = read_grid(in.segment(), memory);
  ImageInfo info;
  file.configure(grid, info, memory);
  const auto stride = ceil_div(Coord{info.width} * info.channels * info.bits, 8);
  const auto budget = detail::output_limit(input.size(), limits);
  limit(stride <= budget / info.height, "JPEG 2000 output limit");
  const auto size = static_cast<std::size_t>(stride * info.height);
  if (metadata)
    limit(file.icc.size() <= limits.max_decompressed_bytes - size, "JP2 profile budget");
  Header header;
  List<std::byte> ppm{&memory};
  parse_header(memory, {header_bytes(in, true)}, grid, header, ppm, true, true);
  const auto parts = tile_parts(memory, in, {ppm});
  require(parts.size() >= grid.tiles, "Missing JPEG 2000 tiles");
  std::vector<std::byte> output(size);
  std::span<const Part> remaining(parts);
  for (unsigned i = 0; i < grid.tiles; ++i) {
    std::size_t count = 0;
    while (count < remaining.size() && remaining[count].tile == i) ++count;
    require(count && count <= 256, "Missing or excessive tile-parts");
    for (std::size_t j = 0; j < count; ++j)
      require(remaining[j].index == j && (!remaining[j].total || remaining[j].total == count),
              "Inconsistent tile-part numbering");
    const auto tx = grid.tx + (i % grid.columns) * grid.tw,
               ty = grid.ty + (i / grid.columns) * grid.th;
    const Rect tile{std::max(tx, grid.image.x0), std::max(ty, grid.image.y0),
                    std::min(tx + grid.tw, grid.image.x1), std::min(ty + grid.th, grid.image.y1)};
    Planes planes{Plane(memory), Plane(memory), Plane(memory), Plane(memory)};
    Header local = header;
    decode_tile(memory, grid, tile, local, remaining.first(count), !ppm.empty(), planes);
    write_tile(grid, tile, local, planes, file, info, output);
    remaining = remaining.subspan(count);
  }
  require(remaining.empty(), "Invalid JPEG 2000 tile index");
  if (metadata) {
    info.icc.assign(file.icc.begin(), file.icc.end());
    *metadata = std::move(info);
  }
  return output;
}

class Codec final : public ICodec {
public:
  std::string_view name() const noexcept override { return "JPXDecode"; }
  Result<std::size_t> probe_encoded_size(Bytes input, const cos::CosDict*,
                                         const SecurityLimits& limits) const override {
    // A raw inline codestream ends at EOC. Skip all length-delimited data
    // (including COM and packet headers), where FF D9 or " EI " can occur.
    // A JP2 container may have additional boxes after jp2c. The inline
    // reader's bounded candidate validation handles that case.
    try {
      Reader in{input};
      if (in.u16() != 0xff4f)
        return Error{ErrorCode::NotImplemented, 0, "JP2 is not self-terminating"};
      header_bytes(in, true);
      for (std::size_t parts = 0;; ++parts) {
        const auto marker = in.marker();
        if (marker == 0xd9)
          return input.size() - in.data.size();
        require(parts < limits.max_container_elements && marker == 0x90 && in.u16() == 10,
                "Invalid JPEG 2000 tile-part");
        in.u16();
        const auto length = in.u32();
        if (!length) {
          // A zero-length SOT denotes the final tile-part through EOC.
          in.take(2);
          header_bytes(in, false);
          while (in.data.size() >= 2) {
            if (in.u8() != 255)
              continue;
            const auto code = in.u8();
            if (code == 0xd9)
              return input.size() - in.data.size();
            if (code == 0x91)
              in.segment();
          }
          return Error{ErrorCode::CodecError, 0, "Missing JPEG 2000 EOC"};
        }
        require(length >= 14, "Invalid JPEG 2000 tile-part size");
        in.take(length - 10);
      }
    } catch (const Error& error) {
      return error;
    }
  }
  Result<std::vector<std::byte>> decode(Bytes input, const cos::CosDict*,
                                        const SecurityLimits& limits) const override {
    return run(input, limits, nullptr);
  }
  Result<std::vector<std::byte>> decode_image(Bytes input, const cos::CosDict*,
                                              const SecurityLimits& limits,
                                              ImageInfo& info) const override {
    return run(input, limits, &info);
  }

private:
  static Result<std::vector<std::byte>> run(Bytes input, const SecurityLimits& limits,
                                            ImageInfo* info) {
    try {
      return jpx::decode(input, limits, info);
    } catch (const Error& error) {
      return error;
    } catch (const std::bad_alloc&) {
      return Error{ErrorCode::DecompressionLimitExceeded, 0, "JPEG 2000 allocation failed"};
    } catch (const std::length_error&) {
      return Error{ErrorCode::DecompressionLimitExceeded, 0, "JPEG 2000 allocation too large"};
    }
  }
};
}  // namespace
}  // namespace jpx

std::shared_ptr<const ICodec> make_jpx_codec() {
  return std::make_shared<jpx::Codec>();
}

}  // namespace vellum::codec
