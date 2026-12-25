#include "jpx_internal.hpp"

namespace vellum::codec::jpx {
namespace {

Coding coding(Reader& in, unsigned flags, const SecurityLimits& limits) {
  Coding value;
  value.levels = in.u8();
  value.cbx = in.u8() + 2;
  value.cby = in.u8() + 2;
  value.style = in.u8();
  const auto transform = in.u8();
  limit(value.levels <= 32 && value.levels <= limits.max_jpx_levels,
        "JPEG 2000 decomposition limit");
  limit(value.cbx + value.cby <= 12 &&
            (1U << (value.cbx + value.cby)) <= limits.max_jpx_codeblock_samples,
        "JPEG 2000 code-block limit");
  require(value.style < 64 && transform <= 1, "Invalid JPEG 2000 coding style");
  value.reversible = transform == 1;
  for (unsigned r = 0; r <= value.levels; ++r) {
    auto& p = value.precincts[r];
    p = (flags & 1) ? in.u8() : 0xff;
    require(!r || ((p & 15) && (p >> 4)), "Invalid JPEG 2000 precinct");
  }
  return value;
}

Quantization quantization(Reader& in) {
  Quantization q;
  const auto style = in.u8();
  q.guard = style >> 5;
  q.type = style & 31;
  require(q.type <= 2, "Unknown JPEG 2000 quantization");
  while (!in.data.empty()) {
    require(q.count < q.steps.size(), "Excess JPEG 2000 quantization steps");
    q.steps[q.count++] = q.type ? in.u16() : in.u8() << 8;
  }
  require(q.count && (q.type == 1 ? q.count == 1 : q.count % 3 == 1),
          "Invalid JPEG 2000 quantization steps");
  return q;
}

// Z indices in Annex A.7 describe logical order. A PLM byte count or
// a packed packet header may span marker segments.
struct Directory {
  std::array<Bytes, 256> entries{};
  unsigned count = 0;
  void add(Reader in) {
    const auto index = in.u8();
    require(!in.data.empty() && entries[index].empty(), "Invalid JPEG 2000 directory index");
    entries[index] = in.data;
    ++count;
  }
  auto ordered() const {
    const auto segments = std::span(entries).first(count);
    for (auto s : segments) require(!s.empty(), "Missing JPEG 2000 directory index");
    return segments;
  }
};

// Length directories are redundant for sequential decoding. Validate their
// fields, but determine actual boundaries from SOT and the packet headers.
void lengths(const Directory& tiles, const Directory& packets, bool main, unsigned tile_count) {
  for (auto chunk : tiles.ordered()) {
    Reader in{chunk};
    const auto style = in.u8();
    const unsigned index = (style >> 4) & 3;
    require(index != 3 && !(style & 0x8f) && !in.data.empty(), "Invalid TLM style");
    while (!in.data.empty()) {
      const unsigned tile = index == 2 ? in.u16() : index ? in.u8() : 0U;
      const unsigned size = style & 64 ? in.u32() : in.u16();
      require(tile < tile_count && size >= 14, "Invalid TLM entry");
    }
  }
  unsigned remaining = 0;
  for (auto chunk : packets.ordered()) {
    Reader in{chunk};
    while (!in.data.empty()) {
      if (main && !remaining) {
        remaining = in.u8();
        continue;
      }
      Coord size = 0;
      unsigned digit;
      do {
        if (main) {
          require(remaining != 0, "Invalid PLM packet length");
          --remaining;
        }
        digit = in.u8();
        size = (size << 7) | (digit & 127);
        require(size <= 0xffffffff, "JPEG 2000 packet length overflow");
      } while (digit & 128);
    }
  }
  require(!remaining, "Truncated PLM");
}

}  // namespace

// Annex A. A tile COD/QCD supersedes the main-header defaults. COC/QCC
// exceptions in the same header take precedence independent of marker order.
void parse_header(Workspace& memory, Reader in, const Grid& grid, Header& header,
                  List<std::byte>& packed, bool main, bool first) {
  unsigned exceptions = 0, quant_exceptions = 0, roi = 0;
  Directory tiles, packets, fields;
  std::size_t markers = 0;
  bool cod = false, qcd = false, poc = false;
  while (!in.data.empty()) {
    memory.count(++markers);
    const auto code = in.marker();
    if (code >= 0x30 && code <= 0x3f)
      continue;
    Reader arg = in.segment();
    auto component = [&]() {
      const auto c = arg.u8();
      require(c < grid.count, "Unknown JPEG 2000 component");
      return c;
    };
    switch (code) {
      case 0x52: {
        require(first && !cod, "Unexpected COD");
        cod = true;
        header.flags = arg.u8();
        header.order = arg.u8();
        header.layers = arg.u16();
        header.transform = arg.u8();
        require(header.flags <= 7 && header.order < 5 && header.layers && header.transform <= 1 &&
                    (!header.transform || grid.count >= 3),
                "Invalid COD");
        const auto value = coding(arg, header.flags, memory.limits);
        for (unsigned c = 0; c < grid.count; ++c)
          if (!(exceptions & (1U << c)))
            header.coding[c] = value;
        break;
      }
      case 0x53: {
        const unsigned c = component(), flags = arg.u8();
        require(first && flags < 2 && !(exceptions & (1U << c)), "Invalid COC");
        exceptions |= 1U << c;
        header.coding[c] = coding(arg, flags, memory.limits);
        break;
      }
      case 0x5c: {
        require(first && !qcd, "Unexpected QCD");
        qcd = true;
        const auto value = quantization(arg);
        for (unsigned c = 0; c < grid.count; ++c)
          if (!(quant_exceptions & (1U << c)))
            header.quant[c] = value;
        break;
      }
      case 0x5d: {
        const unsigned c = component();
        require(first && !(quant_exceptions & (1U << c)), "Unexpected QCC");
        quant_exceptions |= 1U << c;
        header.quant[c] = quantization(arg);
        break;
      }
      case 0x5e: {
        const unsigned c = component();
        require(first && !(roi & (1U << c)) && !arg.u8(), "Invalid RGN");
        roi |= 1U << c;
        header.roi[c] = arg.u8();
        break;
      }
      case 0x5f:
        require(!poc && !arg.data.empty() && arg.data.size() % 7 == 0, "Invalid POC");
        poc = true;
        header.poc = arg.take(arg.data.size());
        break;
      case 0x60:
      case 0x61:
        require(main == (code == 0x60), "Misplaced PPM/PPT");
        fields.add(arg);
        continue;
      case 0x55:
      case 0x57:
      case 0x58:
        require(main == (code != 0x58), "Misplaced packet length marker");
        (code == 0x55 ? tiles : packets).add(arg);
        continue;
      case 0x64:
        arg.u16();  // COM
        continue;
      default:
        // Unknown length-bearing marker segments are skipped (A.1).
        require(code >= 0x50 && code < 0x90 && code != 0x51, "Unexpected JPEG 2000 marker");
        continue;
    }
    require(arg.data.empty(), "Invalid JPEG 2000 segment length");
  }
  require(!main || (cod && qcd), "Missing JPEG 2000 coding defaults");
  lengths(tiles, packets, main, grid.tiles);
  std::size_t total = 0;
  const auto fragments = fields.ordered();
  for (auto fragment : fragments) {
    limit(fragment.size() <= memory.limits.max_decompressed_bytes - total,
          "JPEG 2000 packed header limit");
    total += fragment.size();
  }
  packed.reserve(total);
  for (auto fragment : fragments) packed.insert(packed.end(), fragment.begin(), fragment.end());
}

}  // namespace vellum::codec::jpx
