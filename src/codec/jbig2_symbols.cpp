#include "jbig2_symbols.hpp"

#include <algorithm>
#include <bit>
#include <utility>

namespace vellum::codec::jbig2 {
namespace {

// Annex A. Statistics are local to an entire segment (including all the
// aggregate text regions of a symbol dictionary), one context tree per field.
enum Field { DH, DW, EX, AI, FS, DS, DT, IT, RI, RDW, RDH, RDX, RDY, RSIZE, BMSIZE, FieldCount };

Coordinate number(std::optional<Coordinate> value) {
  require(value.has_value(), "Unexpected JBIG2 out-of-band integer");
  return *value;
}

struct TextFlags {
  bool refinement = false;
  unsigned strip_bits = 0;
  unsigned corner = 1;
  bool transposed = false;
  unsigned op = 0;
  bool ink = false;
  int offset = 0;
};

class SymbolsDecoder {
public:
  SymbolsDecoder(Reader& in, Budget& budget, const References& refs, bool huffman)
      : in_(in), budget_(budget), refs_(refs), huffman_(huffman) {
    for (const auto* dictionary : refs.dictionaries) {
      const auto& imported = dictionary->exported;
      budget.objects(imported.size());
      symbols_.insert(symbols_.end(), imported.begin(), imported.end());
    }
    if (huffman_) {
      // Defaults used inside refinement/aggregate dictionaries (Table 17).
      for (const auto field : {EX, AI, RSIZE, BMSIZE}) {
        tables_[field] = &Huffman::standard(1);
      }
      for (const auto field : {RDW, RDH, RDX, RDY}) {
        tables_[field] = &Huffman::standard(15);
      }
      tables_[FS] = &Huffman::standard(6);
      tables_[DS] = &Huffman::standard(8);
      tables_[DT] = &Huffman::standard(11);
    }
  }

  Dictionary dictionary(unsigned flags);
  Bitmap text(unsigned flags, Coordinate w, Coordinate h);

private:
  void select(Field field, unsigned choice, unsigned first, unsigned count = 2) {
    if (choice == 3) {
      require(next_ < refs_.tables.size(), "Missing custom JBIG2 Huffman table");
      tables_[field] = refs_.tables[next_++];
    } else {
      require(choice < count, "Reserved JBIG2 Huffman table selection");
      tables_[field] = &Huffman::standard(first + choice);
    }
  }

  void start(std::size_t total, bool need_ids) {
    id_bits_ = total ? static_cast<unsigned>(std::bit_width(total - 1)) : 0U;
    if (!huffman_) {
      if (need_ids) {
        check_limit(id_bits_ < 32, "Too many JBIG2 symbol IDs");
        const auto size = std::size_t{1} << id_bits_;
        budget_.charge(size);
        ids_.resize(size);
      }
      mq_.emplace(arithmetic_data(in_.rest()));
    }
  }

  std::optional<Coordinate> read(Field field) {
    return huffman_ ? tables_[field]->read(in_) : mq_->integer(integers_[field]);
  }
  Coordinate value(Field field) { return number(read(field)); }
  const Bitmap& symbol() {
    Coordinate index;
    if (!huffman_) {
      index = mq_->id(ids_, id_bits_);
    } else if (symbol_codes_) {
      index = number(symbol_codes_->read(in_));
    } else {
      index = in_.bits(std::max(id_bits_, 1U));
    }
    require(index >= 0 && std::cmp_less(index, symbols_.size()), "Invalid JBIG2 symbol ID");
    return *symbols_[static_cast<std::size_t>(index)];
  }
  Bitmap refinement(const Bitmap& base, Coordinate w, Coordinate h, Coordinate dx, Coordinate dy);
  Bitmap instances(Coordinate w, Coordinate h, Coordinate count, const TextFlags& flags);
  Bitmap aggregate(Coordinate w, Coordinate h);
  void collective(Coordinate width, Coordinate height, const std::vector<Coordinate>& widths);

  Reader& in_;
  Budget& budget_;
  const References& refs_;
  bool huffman_;
  std::size_t next_ = 0;
  std::array<const Huffman*, FieldCount> tables_{};
  std::array<IntContext, FieldCount> integers_{};
  std::optional<MQ> mq_;
  std::optional<Huffman> symbol_codes_;
  unsigned id_bits_ = 0;
  Contexts ids_, refinement_stats_;
  Template refinement_template_;
  Symbols symbols_;
};

Bitmap SymbolsDecoder::refinement(const Bitmap& base, Coordinate w, Coordinate h, Coordinate dx,
                                  Coordinate dy) {
  Bitmap out(budget_, w, h);
  if (huffman_) {
    const auto length = value(RSIZE);
    require(length > 0 && std::cmp_less_equal(length, in_.remaining()),
            "Invalid JBIG2 refinement size");
    MQ substream(arithmetic_data(in_.take(static_cast<std::size_t>(length))));
    refine(out, refinement_template_, substream, refinement_stats_, base, dx, dy);
  } else {
    refine(out, refinement_template_, *mq_, refinement_stats_, base, dx, dy);
  }
  return out;
}

// 6.4.5. In strip coordinates S advances from one instance to the next,
// and T is the baseline plus an optional within-strip displacement.
Bitmap SymbolsDecoder::instances(Coordinate w, Coordinate h, Coordinate count,
                                 const TextFlags& flags) {
  check_limit(count >= 0 && std::cmp_less_equal(count, budget_.instances),
              "JBIG2 instance limit exceeded");
  budget_.instances -= static_cast<std::size_t>(count);
  require(!count || !symbols_.empty(), "No symbols for JBIG2 text");
  Bitmap out(budget_, w, h, flags.ink);
  const Coordinate strips = 1 << flags.strip_bits;
  const bool right = (flags.corner & 2U) != 0, bottom = (flags.corner & 1U) == 0;
  Coordinate strip = -value(DT) * strips;
  Coordinate first = 0;
  while (count > 0) {
    strip += value(DT) * strips;
    first += value(FS);
    // Keep subsequent arithmetic bounded even with wide custom Huffman ranges.
    require(std::in_range<std::int32_t>(first) && std::in_range<std::int32_t>(strip),
            "JBIG2 strip position overflow");
    Coordinate s = first;
    for (;;) {
      require(count > 0, "Excess JBIG2 text instances");
      const auto within = strips == 1 ? 0 : huffman_ ? in_.bits(flags.strip_bits) : value(IT);
      require(within >= 0 && within < strips, "Invalid JBIG2 within-strip offset");
      const Coordinate t = strip + within;
      const auto* instance = &symbol();
      Bitmap refined;
      if (flags.refinement) {
        const auto ri = huffman_ ? in_.bits(1) : value(RI);
        require(ri == 0 || ri == 1, "Invalid JBIG2 refinement indicator");
        if (ri) {
          const auto dw = value(RDW), dh = value(RDH);
          const auto dx = value(RDX) + (dw >> 1), dy = value(RDY) + (dh >> 1);
          refined = refinement(*instance, instance->width + dw, instance->height + dh, dx, dy);
          instance = &refined;
        }
      }
      const auto span = (flags.transposed ? instance->height : instance->width) - 1;
      const bool trailing = flags.transposed ? bottom : right;
      if (trailing) {
        s += span;
      }
      const auto x = (flags.transposed ? t : s) - (right ? instance->width - 1 : 0);
      const auto y = (flags.transposed ? s : t) - (bottom ? instance->height - 1 : 0);
      out.combine(budget_, *instance, x, y, flags.op);
      if (!trailing) {
        s += span;
      }
      --count;
      const auto delta = read(DS);
      if (!delta) {
        break;
      }
      s += *delta + flags.offset;
      require(std::in_range<std::int32_t>(s), "JBIG2 symbol position overflow");
    }
  }
  return out;
}

Bitmap SymbolsDecoder::text(unsigned flags, Coordinate w, Coordinate h) {
  TextFlags text;
  text.refinement = (flags & 2) != 0;
  text.strip_bits = (flags >> 2) & 3;
  text.corner = (flags >> 4) & 3;
  text.transposed = (flags & 64) != 0;
  text.op = (flags >> 7) & 3;
  text.ink = (flags & 512) != 0;
  text.offset = static_cast<int>((flags >> 10) & 31);
  if (text.offset >= 16) {
    text.offset -= 32;
  }
  if (huffman_) {
    const unsigned tables = in_.u16();
    require(!(tables & 0x8000), "Reserved JBIG2 text flags");
    select(FS, tables & 3, 6);
    select(DS, (tables >> 2) & 3, 8, 3);
    select(DT, (tables >> 4) & 3, 11, 3);
    select(RDW, (tables >> 6) & 3, 14);
    select(RDH, (tables >> 8) & 3, 14);
    select(RDX, (tables >> 10) & 3, 14);
    select(RDY, (tables >> 12) & 3, 14);
    if (tables & 0x4000) {
      select(RSIZE, 3, 1);
    }
  }
  refinement_template_.index = flags >> 15;
  if (text.refinement) {
    refinement_template_.read_at(in_, true);
  }
  const auto count = in_.u32();
  if (huffman_) {
    check_limit(symbols_.size() <= budget_.bytes / sizeof(Coordinate),
                "JBIG2 symbol table too large");
    symbol_codes_ = Huffman::symbols(in_, symbols_.size());
    budget_.charge(symbol_codes_->storage());
  }
  start(symbols_.size(), true);
  return instances(w, h, count, text);
}

Bitmap SymbolsDecoder::aggregate(Coordinate w, Coordinate h) {
  const auto count = value(AI);
  require(count > 0, "Empty JBIG2 aggregate symbol");
  if (count > 1) {
    return instances(w, h, count, {.refinement = true});
  }
  const auto& base = symbol();
  const auto dx = value(RDX), dy = value(RDY);
  return refinement(base, w, h, dx, dy);
}

void SymbolsDecoder::collective(Coordinate width, Coordinate height,
                                const std::vector<Coordinate>& widths) {
  const auto size = value(BMSIZE);
  require(size >= 0 && std::cmp_less_equal(size, in_.remaining()), "Invalid JBIG2 collective size");
  Bitmap bitmap(budget_, width, height);
  if (!size) {
    std::ranges::copy(in_.take(bitmap.data.size()), bitmap.data.begin());
  } else {
    Reader mmr(in_.take(static_cast<std::size_t>(size)));
    bitmap.mmr(mmr);
  }
  Coordinate x = 0;
  for (auto w : widths) {
    symbols_.push_back(std::make_shared<Bitmap>(bitmap.crop(budget_, x, 0, w, height)));
    x += w;
  }
}

Dictionary SymbolsDecoder::dictionary(unsigned flags) {
  const bool aggregate_mode = (flags & 2) != 0;
  require((flags & 0xe000) == 0 && (huffman_ || !(flags & 0xfc)), "Invalid JBIG2 dictionary flags");
  if (huffman_) {
    select(DH, (flags >> 2) & 3, 4);
    select(DW, (flags >> 4) & 3, 2);
    if (flags & 64) {
      select(BMSIZE, 3, 1);
    }
    if (flags & 128) {
      select(AI, 3, 1);
    }
  }
  Template coding{(flags >> 10) & 3};
  if (!huffman_) {
    coding.read_at(in_);
  }
  refinement_template_.index = (flags >> 12) & 1;
  if (aggregate_mode) {
    refinement_template_.read_at(in_, true);
  }
  const auto exports = in_.u32(), added = in_.u32();
  budget_.objects(added);
  const auto total = symbols_.size() + added;
  require(exports <= total, "Too many JBIG2 symbol exports");
  Contexts stats;
  if (flags & 256) {
    require(!refs_.dictionaries.empty() && refs_.dictionaries.back()->retained,
            "Missing retained JBIG2 bitmap contexts");
    const auto& previous = *refs_.dictionaries.back();
    stats = previous.generic_stats;
    refinement_stats_ = previous.refinement_stats;
  }
  start(total, aggregate_mode);
  Coordinate height = 0;
  std::vector<Coordinate> widths;
  while (symbols_.size() < total) {
    height += value(DH);
    require(height > 0 && height <= UINT32_MAX, "Invalid JBIG2 height class");
    Coordinate width = 0, sum = 0;
    const auto begin = symbols_.size();
    widths.clear();
    while (auto delta = read(DW)) {
      require(symbols_.size() + widths.size() < total, "Excess JBIG2 symbols");
      width += *delta;
      require(width > 0 && width <= UINT32_MAX, "Invalid JBIG2 symbol width");
      if (aggregate_mode) {
        symbols_.push_back(std::make_shared<Bitmap>(aggregate(width, height)));
      } else if (huffman_) {
        sum += width;
        require(sum <= UINT32_MAX, "JBIG2 collective width overflow");
        widths.push_back(width);
      } else {
        auto bitmap = std::make_shared<Bitmap>(budget_, width, height);
        generic(*bitmap, coding, *mq_, stats);
        symbols_.push_back(std::move(bitmap));
      }
    }
    if (!widths.empty()) {
      collective(sum, height, widths);
    }
    require(symbols_.size() > begin, "Empty JBIG2 height class");
  }

  Dictionary result;
  if (flags & 512) {
    budget_.charge(stats.size() + refinement_stats_.size());
    result.retained = true;
    result.generic_stats = std::move(stats);
    result.refinement_stats = std::move(refinement_stats_);
  }
  // Export runs alternate starting at 'not exported'. A zero initial run
  // allows export of the first symbol. Bound empty runs even under MQ padding.
  bool include = false;
  std::size_t index = 0;
  for (std::size_t runs = 0; index < total; ++runs) {
    require(runs <= total * 2, "Too many JBIG2 export runs");
    const auto count = value(EX);
    require(count >= 0 && std::cmp_less_equal(count, total - index), "Invalid JBIG2 export run");
    const auto end = index + static_cast<std::size_t>(count);
    if (include) {
      require(end - index <= exports - result.exported.size(), "Excess JBIG2 symbol exports");
      for (auto i = index; i < end; ++i) {
        result.exported.push_back(symbols_[i]);
      }
    }
    index = end;
    include = !include;
  }
  require(result.exported.size() == exports, "Missing JBIG2 symbol exports");
  return result;
}

}  // namespace

Dictionary decode_dictionary(Reader& in, Budget& budget, const References& refs) {
  const auto flags = in.u16();
  return SymbolsDecoder(in, budget, refs, (flags & 1) != 0).dictionary(flags);
}

Bitmap decode_text(Reader& in, Budget& budget, const References& refs, Coordinate w, Coordinate h) {
  const auto flags = in.u16();
  return SymbolsDecoder(in, budget, refs, (flags & 1) != 0).text(flags, w, h);
}

}  // namespace vellum::codec::jbig2
