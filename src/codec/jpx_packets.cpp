#include <bit>
#include <cmath>

#include "jpx_internal.hpp"
#include "jpx_tier1.hpp"

namespace vellum::codec::jpx {
namespace {

// Annex B.10. Unlike MQ byte input, a packet header always stuffs a zero
// after FF, including when FF ends the last field.
class Bits {
public:
  explicit Bits(Reader& reader) : in_(reader) {}
  unsigned bit() {
    if (!left_) {
      left_ = byte_ == 255 ? 7 : 8;
      byte_ = in_.u8();
      require(!(byte_ >> left_), "Invalid JPEG 2000 packet stuffing");
    }
    return (byte_ >> --left_) & 1U;
  }
  unsigned read(unsigned n) {
    require(n <= 32, "Invalid JPEG 2000 packet field width");
    unsigned result = 0;
    while (n--) result = (result << 1) | bit();
    return result;
  }
  unsigned passes() {
    if (!bit())
      return 1;
    if (!bit())
      return 2;
    const auto a = read(2);
    if (a != 3)
      return 3 + a;
    const auto b = read(5);
    return b < 31 ? 6 + b : 37 + read(7);
  }
  void align() {
    if (byte_ == 255)
      require(in_.u8() < 128, "Invalid JPEG 2000 packet padding");
  }

private:
  Reader& in_;
  unsigned byte_ = 0, left_ = 0;
};

struct Node {
  unsigned low = 0;
  bool known = false;
};

// Levels occupy consecutive slices, leaves first. Each internal node holds
// the minimum over its descendants. Thresholds persist across quality layers.
class Tree {
public:
  explicit Tree(Workspace& memory) : nodes_(&memory) {}
  void init(unsigned w, unsigned h) {
    width_ = w;
    height_ = h;
    std::size_t n = 0;
    while (true) {
      n += std::size_t{w} * h;
      if (w == 1 && h == 1)
        break;
      w = (w + 1) / 2;
      h = (h + 1) / 2;
    }
    nodes_.resize(n);
  }
  unsigned value(Bits& bits, std::size_t index, unsigned threshold) {
    std::array<Node*, 17> path{};
    std::size_t offset = 0, depth = 0, x = index % width_, y = index / width_;
    unsigned width = width_, height = height_;
    do {
      const auto pos = offset + y * width + x;
      require(depth < path.size() && pos < nodes_.size(), "Invalid JPEG 2000 tag tree");
      path[depth++] = &nodes_[pos];
      if (pos + 1 == nodes_.size())
        break;
      offset += std::size_t{width} * height;
      width = (width + 1) / 2;
      height = (height + 1) / 2;
      x /= 2;
      y /= 2;
    } while (true);
    unsigned lower = 0;
    while (depth) {
      auto& node = *path[--depth];
      node.low = std::max(node.low, lower);
      while (node.low < threshold && !node.known) {
        if (bits.bit())
          node.known = true;
        else
          ++node.low;
      }
      lower = node.low;
    }
    return lower;
  }

private:
  unsigned width_ = 0, height_ = 0;
  List<Node> nodes_;
};

struct Piece {
  unsigned passes, length;
  bool starts;
  Bytes data;
};

// A layer may end part-way through a codeword segment. Lengths are sent
// separately for each segment contribution (B.10.7).
unsigned segment_left(unsigned style, unsigned pass) {
  if (style & 4)
    return 1;
  if (!(style & 1))
    return 1024 - pass;
  if (pass < 10)
    return 10 - pass;
  return pass % 3 == 1 ? 2 : 1;
}

struct Block {
  std::size_t offset;
  unsigned width, height;
  unsigned passes = 0, planes = 0, lblock = 3;
  std::size_t pending = 0;
  List<Piece> pieces;
  Block(Workspace& memory, std::size_t start, unsigned w, unsigned h)
      : offset(start), width(w), height(h), pieces(&memory) {}

  void read(Bits& bits, unsigned style) {
    auto n = bits.passes();
    require(planes && passes + n <= 3 * planes - 2, "Excess JPEG 2000 coding passes");
    while (bits.bit()) require(++lblock <= 32, "Invalid JPEG 2000 Lblock");
    while (n) {
      const auto count = std::min(n, segment_left(style, passes));
      const auto length = bits.read(lblock + static_cast<unsigned>(std::bit_width(count)) - 1);
      pieces.push_back({count, length, !passes || segment_left(style, passes - 1) == 1, {}});
      passes += count;
      n -= count;
    }
  }

  void decode(Workspace& memory, const Coding& coding, unsigned orientation, unsigned roi,
              double step, Plane& plane) const {
    if (pieces.empty())
      return;
    List<Segment> segments{&memory};
    List<std::byte> buffer{&memory};
    // Most blocks are a single span into the original tile. Only concatenate
    // segments split between layers, and release that storage after this block.
    std::size_t size = 0;
    for (std::size_t i = 0; i < pieces.size(); ++i) {
      if (!pieces[i].starts || (i + 1 < pieces.size() && !pieces[i + 1].starts))
        size += pieces[i].length;
    }
    buffer.reserve(size);
    for (std::size_t i = 0; i < pieces.size();) {
      const auto& part = pieces[i++];
      auto& segment = segments.emplace_back(Segment{part.passes, part.data});
      if (i == pieces.size() || pieces[i].starts)
        continue;
      const auto start = buffer.size();
      buffer.insert(buffer.end(), part.data.begin(), part.data.end());
      do {
        const auto& extra = pieces[i++];
        segment.passes += extra.passes;
        buffer.insert(buffer.end(), extra.data.begin(), extra.data.end());
      } while (i < pieces.size() && !pieces[i].starts);
      segment.bytes = Bytes(buffer).subspan(start);
    }
    require(offset < plane.pixels.size(), "Invalid JPEG 2000 band offset");
    decode_block(segments, coding.style, orientation, planes, roi, coding.reversible, step,
                 std::span(plane.pixels).subspan(offset), plane.bounds.width(), width, height);
  }
};

struct Band {
  Tree inclusion, zero;
  List<Block> blocks;
  unsigned orientation = 0, planes = 0;
  double step = 1;

  explicit Band(Workspace& memory) : inclusion(memory), zero(memory), blocks(&memory) {}

  void read(Bits& bits, unsigned layer, unsigned style) {
    for (std::size_t i = 0; i < blocks.size(); ++i) {
      auto& block = blocks[i];
      if (!block.passes) {
        if (inclusion.value(bits, i, layer + 1) > layer)
          continue;
        const auto skipped = zero.value(bits, i, planes);
        require(skipped < planes, "Invalid JPEG 2000 zero planes");
        block.planes = planes - skipped;
      } else if (!bits.bit())
        continue;
      block.read(bits, style);
    }
  }
};

struct Precinct {
  unsigned component, resolution;
  Coord x, y;
  List<Band> bands;
  Precinct(Workspace& memory, unsigned c, unsigned r, Coord px, Coord py)
      : component(c), resolution(r), x(px), y(py), bands(&memory) {}
};
struct Packet {
  std::size_t precinct;
  unsigned layer;
};

struct Tile {
  Workspace& memory;
  const Grid& grid;
  const Header& header;
  List<Precinct> precincts{&memory};
  List<Packet> packets{&memory};
  std::size_t block_count = 0;
  std::size_t next = 0;
  std::size_t ordered = 0;
  std::size_t header_bytes = 0;
  std::size_t scans_left = memory.limits.max_content_ops;

  void add_band(Precinct& precinct, unsigned orientation, Rect area, Rect res, unsigned bx,
                unsigned by, unsigned stride) {
    const auto c = precinct.component, r = precinct.resolution;
    const auto& q = header.quant[c];
    const auto index = r ? 3 * (r - 1) + orientation : 0;
    const auto value = q.steps[q.type == 1 ? 0 : index];
    const auto reduction = q.type == 1 && r ? r - 1 : 0;
    const auto exponent = (value >> 11) - std::min(value >> 11, reduction);
    const unsigned gain = (orientation & 1) + (orientation >> 1);

    // B.5. The high-pass samples have odd component-grid coordinates.
    const auto axis = [](Coord v, unsigned high) { return (v + 1 - high) / 2; };
    const unsigned hx = orientation & 1, hy = orientation >> 1;
    const Rect band =
        !r ? res : Rect{axis(res.x0, hx), axis(res.y0, hy), axis(res.x1, hx), axis(res.y1, hy)};
    area.x0 = std::max(area.x0, band.x0);
    area.y0 = std::max(area.y0, band.y0);
    area.x1 = std::min(area.x1, band.x1);
    area.y1 = std::min(area.y1, band.y1);
    if (area.x0 >= area.x1 || area.y0 >= area.y1)
      return;
    const auto columns = ceil_div(area.x1, bx) - area.x0 / bx,
               rows = ceil_div(area.y1, by) - area.y0 / by;
    const auto count = static_cast<std::size_t>(columns * rows);
    memory.count(block_count + count);
    block_count += count;
    auto& b = precinct.bands.emplace_back(memory);
    b.orientation = orientation;
    b.planes = q.guard + exponent + header.roi[c];
    if (b.planes)
      --b.planes;
    b.step =
        std::ldexp(1.0 + (value & 2047) / 2048.0,
                   static_cast<int>(grid.components[c].depth + gain) - static_cast<int>(exponent));
    b.inclusion.init(static_cast<unsigned>(columns), static_cast<unsigned>(rows));
    b.zero.init(static_cast<unsigned>(columns), static_cast<unsigned>(rows));
    b.blocks.reserve(count);
    const auto low = res.reduced(2, 2);
    for (auto y = area.y0; y < area.y1;) {
      const auto end_y = std::min(area.y1, (y / by + 1) * by);
      for (auto x = area.x0; x < area.x1;) {
        const auto end_x = std::min(area.x1, (x / bx + 1) * bx);
        const auto pos =
            (y - band.y0 + hy * low.height()) * stride + x - band.x0 + hx * low.width();
        b.blocks.emplace_back(memory, static_cast<std::size_t>(pos),
                              static_cast<unsigned>(end_x - x), static_cast<unsigned>(end_y - y));
        x = end_x;
      }
      y = end_y;
    }
  }

  void component(unsigned c, Rect tile, Plane& plane) {
    const auto& comp = grid.components[c];
    const auto& coding = header.coding[c];
    const auto& q = header.quant[c];
    require(q.type == 1 || q.count >= 3 * coding.levels + 1,
            "Missing JPEG 2000 quantization steps");
    const auto bounds = tile.reduced(comp.dx, comp.dy);
    plane.bounds = bounds;
    limit(!bounds.height() || bounds.width() <= plane.pixels.max_size() / bounds.height(),
          "JPEG 2000 tile size overflow");
    for (unsigned r = 0; r <= coding.levels; ++r) {
      const auto scale = Coord{1} << (coding.levels - r);
      const auto res = bounds.reduced(scale, scale);
      if (!res.width() || !res.height())
        continue;
      const auto pw = 1U << (coding.precincts[r] & 15), ph = 1U << (coding.precincts[r] >> 4);
      const auto w = pw >> (r != 0), h = ph >> (r != 0);
      const auto bx = std::min(w, 1U << coding.cbx), by = std::min(h, 1U << coding.cby);
      const auto nx = ceil_div(res.x1, pw) - res.x0 / pw, ny = ceil_div(res.y1, ph) - res.y0 / ph;
      limit(nx * ny <= (memory.limits.max_container_elements - packets.size()) / header.layers,
            "JPEG 2000 packet limit");
      // Even an empty packet occupies at least one byte. Reject impossible
      // layer/precinct products before allocating their tag trees.
      require(nx * ny <= (header_bytes - packets.size()) / header.layers,
              "JPEG 2000 packet count exceeds tile data");
      for (Coord y = res.y0 / ph; y < ceil_div(res.y1, ph); ++y) {
        for (Coord x = res.x0 / pw; x < ceil_div(res.x1, pw); ++x) {
          // Position progressions compare precinct origins in the reference
          // grid, clipped to the tile origin for the partial first precinct.
          const auto px = std::max(tile.x0, x * pw * scale * comp.dx);
          const auto py = std::max(tile.y0, y * ph * scale * comp.dy);
          auto& p = precincts.emplace_back(memory, c, r, px, py);
          const Rect area{x * w, y * h, (x + 1) * w, (y + 1) * h};
          for (unsigned o = r ? 1U : 0U; o <= (r ? 3U : 0U); ++o)
            add_band(p, o, area, res, bx, by, bounds.width());
          for (unsigned l = 0; l < header.layers; ++l) packets.push_back({precincts.size() - 1, l});
        }
      }
    }
  }

  void order(Progression range) {
    require(range.order <= 4 && range.c0 < range.c1 && range.c1 <= grid.count &&
                range.r0 < range.r1 && range.r1 <= 33 && range.layers &&
                range.layers <= header.layers,
            "Invalid JPEG 2000 progression");
    auto rest = std::span(packets).subspan(ordered);
    limit(rest.size() <= scans_left, "JPEG 2000 progression work limit");
    scans_left -= rest.size();
    const auto end = std::ranges::partition(rest, [&](Packet p) {
                       const auto& b = precincts[p.precinct];
                       return p.layer < range.layers && b.resolution >= range.r0 &&
                              b.resolution < range.r1 && b.component >= range.c0 &&
                              b.component < range.c1;
                     }).begin();
    auto key = [&](Packet p) -> std::array<Coord, 5> {
      const auto& b = precincts[p.precinct];
      const auto c = b.component, r = b.resolution, l = p.layer;
      switch (range.order) {
        case 0:
          return {l, r, c, b.y, b.x};
        case 1:
          return {r, l, c, b.y, b.x};
        case 2:
          return {r, b.y, b.x, c, l};
        case 3:
          return {b.y, b.x, c, r, l};
        default:
          return {c, b.y, b.x, r, l};
      }
    };
    std::ranges::sort(rest.begin(), end, {}, key);
    ordered += static_cast<std::size_t>(end - rest.begin());
  }

  void progression(Bytes changes) {
    if (changes.empty()) {
      order({0, 0, header.layers, 33, grid.count, header.order});
      return;
    }
    Reader in{changes};
    while (!in.data.empty()) order({in.u8(), in.u8(), in.u16(), in.u8(), in.u8(), in.u8()});
  }

  void packet(Reader& body, Reader& fields) {
    require(next < ordered, "Excess JPEG 2000 packets");
    const auto current = packets[next++];
    auto& p = precincts[current.precinct];
    if ((header.flags & 2) && body.data.size() >= 2 && Reader{body}.u16() == 0xff91) {
      body.u16();
      require(body.u16() == 4, "Invalid JPEG 2000 SOP");
      body.u16();
    }
    Bits bits(fields);
    const bool present = bits.bit() != 0;
    if (present) {
      for (auto& b : p.bands) b.read(bits, current.layer, header.coding[p.component].style);
    }
    bits.align();
    if (header.flags & 4)
      require(fields.u16() == 0xff92, "Missing JPEG 2000 EPH");
    if (!present)
      return;
    for (auto& band : p.bands) {
      for (auto& block : band.blocks) {
        while (block.pending < block.pieces.size()) {
          auto& piece = block.pieces[block.pending++];
          piece.data = body.take(piece.length);
        }
      }
    }
  }

  void synthesize(Planes& planes) const {
    List<double> scratch{&memory};
    for (unsigned c = 0; c < grid.count; ++c) {
      const auto bounds = planes[c].bounds;
      planes[c].pixels.resize(std::size_t{bounds.width()} * bounds.height());
    }
    for (const auto& p : precincts) {
      const auto c = p.component;
      for (const auto& band : p.bands)
        for (const auto& block : band.blocks)
          block.decode(memory, header.coding[c], band.orientation, header.roi[c], band.step,
                       planes[c]);
    }
    for (unsigned c = 0; c < grid.count; ++c) {
      auto& plane = planes[c];
      const auto bounds = plane.bounds;
      const auto& coding = header.coding[c];
      if (!coding.levels || plane.pixels.empty())
        continue;
      scratch.resize(std::max(bounds.width(), bounds.height()));
      for (auto n = coding.levels; n > 0; --n) {
        const auto scale = Coord{1} << (n - 1);
        const auto r = bounds.reduced(scale, scale);
        inverse_dwt(plane.pixels, bounds.width(), static_cast<unsigned>(r.x0),
                    static_cast<unsigned>(r.y0), r.width(), r.height(), coding.reversible, scratch);
      }
    }
  }
};

}  // namespace

void decode_tile(Workspace& memory, const Grid& grid, Rect tile, Header& header,
                 std::span<const Part> parts, bool ppm, Planes& planes) {
  Tile model{memory, grid, header};
  for (const auto& part : parts)
    model.header_bytes += ppm ? part.packed.size() : part.header.size() + part.body.size();
  for (const auto& part : parts) {
    List<std::byte> ppt{&memory};
    if (part.index)
      header.poc = {};
    parse_header(memory, {part.header}, grid, header, ppt, false, !part.index);
    require(!ppm || ppt.empty(), "Conflicting JPEG 2000 packed headers");
    if (!part.index) {
      if (header.transform) {
        for (unsigned c = 1; c <= 2; ++c) {
          require(grid.components[c].dx == grid.components[0].dx &&
                      grid.components[c].dy == grid.components[0].dy &&
                      header.coding[c].reversible == header.coding[0].reversible,
                  "Incompatible JPEG 2000 color transform components");
        }
      }
      for (unsigned c = 0; c < grid.count; ++c) model.component(c, tile, planes[c]);
      model.progression(header.poc);
    } else if (!header.poc.empty()) {
      model.ordered = model.next;
      model.progression(header.poc);
    }
    Reader body{part.body}, packed{ppm ? part.packed : Bytes(ppt)};
    Reader& fields = ppm || !ppt.empty() ? packed : body;
    while (!fields.data.empty()) model.packet(body, fields);
    require(body.data.empty(), "Excess JPEG 2000 tile data");
  }
  require(model.next == model.packets.size(), "Missing JPEG 2000 packets");
  model.synthesize(planes);
}

}  // namespace vellum::codec::jpx
