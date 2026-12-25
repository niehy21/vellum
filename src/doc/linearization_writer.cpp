#include <algorithm>
#include <bit>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <utility>

#include "linearization_graph.hpp"
#include "vellum/doc/linearize.hpp"
#include "vellum/doc/pages.hpp"
#include "writer_internal.hpp"

namespace vellum::doc {
using namespace writer_detail;
namespace {

using Refs = std::set<CosRef>;

// A hint describes one physical object. In particular, an object stream is
// counted once even when several of its members are referenced by a page.
struct Unit {
  Object* single = nullptr;
  std::vector<Object*> members;
  std::uint32_t number = 0;
  std::size_t length = 0;
};

struct Section {
  std::vector<Unit> units;
  std::size_t offset = 0;
  std::size_t length = 0;
  std::size_t content_count = 0;
  std::size_t content_offset = 0;
  std::size_t content_length = 0;
  std::vector<std::size_t> shared_ids;
};

struct Layout {
  Section open;
  std::vector<Section> pages;
  Section shared;
  Section rest;
  std::uint32_t parameters = 0;
  std::uint32_t first_xref = 0;
  std::uint32_t encryption = 0;
  std::uint32_t hint = 0;
  std::uint32_t main_xref = 0;
  std::uint32_t size = 0;
  std::uint32_t outline_first = 0;
  std::size_t outline_count = 0;
  std::size_t outline_length = 0;
};

// Never pack across a part or page boundary. Preserve splits pre-existing
// containers as necessary, while Generate can combine all eligible members.
void pack_section(Section& section, const Refs& refs, const Document& doc, Graph& graph,
                  const WriteOptions& opts, std::size_t batch) {
  std::map<std::uint64_t, std::vector<Object*>> groups;
  for (const auto ref : refs) {
    auto& object = graph.objects.at(ref);
    const auto& entry = doc.xref().entries.at(ref.obj_num);
    const bool generate = opts.object_streams == ObjectStreamMode::Generate;
    const bool preserve = opts.object_streams == ObjectStreamMode::Preserve &&
                          entry.type == XRefEntryType::Compressed;
    if ((generate || preserve) && eligible(ref, object.value, graph)) {
      groups[generate ? 0 : entry.field1].push_back(&object);
    } else {
      section.units.emplace_back().single = &object;
    }
  }
  const auto limit = doc.limits().max_decompressed_bytes;
  for (const auto& [owner, group] : groups) {
    std::size_t available = 0;
    Unit* current = nullptr;
    for (auto* member : group) {
      // Reserve room for the object/index pair, separator, and growth of
      // references when converting to ten-digit output numbers.
      const auto n = cos::serialize_object(member->value).size();
      if (n > limit / 3 || limit - 3 * n < 34) {
        section.units.emplace_back().single = member;
        current = nullptr;
        continue;
      }
      const auto bound = 3 * n + 34;
      if (!current || current->members.size() == batch || bound > available) {
        current = &section.units.emplace_back();
        available = limit;
      }
      current->members.push_back(member);
      available -= bound;
    }
  }
}

// Keep local content streams together in drawing order, immediately after
// the page dictionary. A shared stream has its own shared-object hint.
Result<void> place_contents(Section& page, Refs& local, const Document& doc, Graph& graph) {
  const auto* dict = page.units.front().single->value.as_dict();
  if (!dict) {
    return Error{ErrorCode::SyntaxError, 0, "Expected a page dictionary"};
  }
  if (!dict->contains("Resources")) {
    auto standalone = *dict;
    standalone.set("Resources", CosObject::make_dict({}));
    page.units.front().single->value = CosObject::make_dict(std::move(standalone));
    dict = page.units.front().single->value.as_dict();
  }
  const auto* contents = dict->get("Contents");
  if (!contents) {
    return {};
  }
  auto place = [&](const CosObject& object) {
    if (const auto ref = object.as_ref(); ref && local.contains(*ref)) {
      auto& stream = graph.objects.at(*ref);
      if (stream.value.is_stream()) {
        local.erase(*ref);
        page.units.emplace_back().single = &stream;
        ++page.content_count;
      }
    }
  };
  auto value = doc.dereference(*contents);
  if (!value) {
    return value.error();
  }
  if (const auto* array = value.value().as_array()) {
    for (const auto& item : array->elements) {
      place(item);
    }
  } else {
    place(*contents);
  }
  return {};
}

Result<Layout> plan_layout(const Document& doc, const WriteOptions& opts, Graph& graph, CosRef root,
                           bool encrypted, bool modern, std::size_t batch) {
  auto dependencies = detail::linearization_graph(doc, graph);
  if (!dependencies) {
    return dependencies.error();
  }
  const auto& deps = dependencies.value();
  Layout layout;
  layout.pages.resize(deps.pages.size());
  std::map<CosRef, std::size_t> uses;
  for (const auto& page : deps.pages) {
    for (const auto ref : page.objects) {
      ++uses[ref];
    }
  }

  // Parts 4 and 6 always include the actual catalog and first page dictionary.
  layout.open.units.emplace_back().single = &graph.objects.at(root);
  Refs placed = deps.open;
  placed.insert(root);
  pack_section(layout.open, deps.open, doc, graph, opts, batch);
  Refs shared;
  Refs outlines;
  if (const auto first = ref_for(*graph.objects.at(root).value.as_dict(), "Outlines");
      first && deps.outlines.contains(*first)) {
    for (const auto ref : deps.outlines) {
      if (!placed.contains(ref) && (deps.show_outlines || !uses.contains(ref))) {
        outlines.insert(ref);
      }
    }
    if (outlines.contains(*first)) {
      // Keep the outline dictionary first, and keep the complete group
      // contiguous so a generic outline hint can describe it in four words.
      graph.excluded.insert(outlines.begin(), outlines.end());
      placed.insert(outlines.begin(), outlines.end());
      layout.outline_count = outlines.size();
      outlines.erase(*first);
    } else {
      outlines.clear();
    }
  }
  for (std::size_t i = 0; i < deps.pages.size(); ++i) {
    const auto& page = deps.pages[i];
    auto& section = layout.pages[i];
    if (!page.objects.contains(page.page) || !placed.insert(page.page).second) {
      return Error{ErrorCode::SyntaxError, 0, "Page has no independent dictionary"};
    }
    section.units.emplace_back().single = &graph.objects.at(page.page);
    Refs local;
    for (const auto ref : page.objects) {
      if (!placed.insert(ref).second) {
        continue;
      }
      // The first page also owns any resources it shares with later pages.
      (i && uses.at(ref) > 1 ? shared : local).insert(ref);
    }
    if (auto status = place_contents(section, local, doc, graph); !status) {
      return status.error();
    }
    pack_section(section, local, doc, graph, opts, batch);
  }
  pack_section(layout.shared, shared, doc, graph, opts, batch);
  Refs rest;
  for (const auto& [ref, object] : graph.objects) {
    if (!placed.contains(ref)) {
      rest.insert(ref);
    }
  }
  pack_section(layout.rest, rest, doc, graph, opts, batch);
  if (layout.outline_count) {
    auto& section = deps.show_outlines ? layout.pages.front() : layout.rest;
    const auto first = *ref_for(*graph.objects.at(root).value.as_dict(), "Outlines");
    section.units.emplace_back().single = &graph.objects.at(first);
    pack_section(section, outlines, doc, graph, opts, batch);
  }

  // Within each xref, compressed members have the highest numbers. Physical
  // objects use consecutive numbers in file order, starting at 1 for Part 7.
  std::size_t count = graph.objects.size() + 3 + (encrypted ? 1U : 0U) + (modern ? 2U : 0U);
  const auto add_containers = [&](const Section& section) {
    for (const auto& unit : section.units) {
      count += unit.single ? 0U : 1U;
    }
  };
  for (const auto& page : layout.pages) {
    add_containers(page);
  }
  add_containers(layout.open);
  add_containers(layout.shared);
  add_containers(layout.rest);
  if (count > doc.limits().max_object_count || !std::in_range<std::uint32_t>(count)) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Linearized /Size exceeds object limit"};
  }
  std::uint32_t next = 1;
  std::vector<Object*> members;
  std::map<const Object*, std::uint32_t> physical;
  const auto number = [&](Section& section) {
    for (auto& unit : section.units) {
      unit.number = next++;
      if (unit.single) {
        physical[unit.single] = unit.number;
        unit.single->output = {unit.number, 0};
      }
      for (auto* member : unit.members) {
        physical[member] = unit.number;
        members.push_back(member);
      }
    }
  };
  const auto number_members = [&] {
    for (auto* member : members) {
      member->output = {next++, 0};
    }
    members.clear();
  };
  for (std::size_t i = 1; i < layout.pages.size(); ++i) {
    number(layout.pages[i]);
  }
  number(layout.shared);
  number(layout.rest);
  if (modern) {
    layout.main_xref = next++;
  }
  number_members();
  layout.parameters = next++;
  if (modern) {
    layout.first_xref = next++;
  }
  number(layout.open);
  if (encrypted) {
    layout.encryption = next++;
  }
  number(layout.pages.front());
  // The hint stream is the last physical object by number (F.3.6).
  // Compressed members still have to follow all the physical objects.
  layout.hint = next++;
  number_members();
  layout.size = next;
  if (next != count) {
    return Error{ErrorCode::SyntaxError, 0, "Inconsistent linearization object assignment"};
  }
  if (layout.outline_count) {
    const auto& section = deps.show_outlines ? layout.pages.front() : layout.rest;
    layout.outline_first = section.units[section.units.size() - layout.outline_count].number;
  }

  std::map<std::uint32_t, std::size_t> identifiers;
  for (const auto* section : {&layout.pages.front(), &layout.shared}) {
    for (const auto& unit : section->units) {
      identifiers.emplace(unit.number, identifiers.size());
    }
  }
  for (std::size_t i = 1; i < layout.pages.size(); ++i) {
    std::set<std::size_t> ids;
    for (const auto ref : deps.pages[i].objects) {
      const auto owner = physical.at(&graph.objects.at(ref));
      if (const auto it = identifiers.find(owner); it != identifiers.end()) {
        ids.insert(it->second);
      }
    }
    layout.pages[i].shared_ids.assign(ids.begin(), ids.end());
  }
  return layout;
}

// Tables F.3-F.6 are MSB-first, with byte alignment between columns, not rows.
class HintBits {
public:
  explicit HintBits(std::size_t limit) : limit_(limit) {}

  void put(std::size_t value, unsigned width) {
    if (width > 32 || std::cmp_greater(std::bit_width(value), width)) {
      overflow = true;
      return;
    }
    while (width) {
      if (!used_) {
        if (data.size() == limit_) {
          overflow = true;
          return;
        }
        data.push_back(std::byte{0});
      }
      const auto n = std::min(width, 8U - used_);
      width -= n;
      data.back() |=
          static_cast<std::byte>(((value >> width) & ((1U << n) - 1)) << (8U - used_ - n));
      used_ = (used_ + n) % 8U;
    }
  }
  void align() { used_ = 0; }
  void word(std::size_t n) { put(n, 32); }
  void half(std::size_t n) { put(n, 16); }

  Bytes data;
  bool overflow = false;

private:
  std::size_t limit_;
  unsigned used_ = 0;
};

struct Range {
  std::size_t low = std::numeric_limits<std::size_t>::max();
  std::size_t high = 0;

  void add(std::size_t n) {
    low = std::min(low, n);
    high = std::max(high, n);
  }
  unsigned width() const { return static_cast<unsigned>(std::bit_width(high - low)); }
};

// All offsets in the decoded payload are measured as if Part 5 were absent.
// This also makes them independent of the Flate output and AES padding.
Result<Bytes> make_hints(const Layout& layout, std::size_t prefix, std::size_t outline_offset,
                         CosDict& dict, std::size_t limit) {
  const auto& first = layout.pages.front();
  const auto& shared = layout.shared;
  const auto total = first.units.size() + shared.units.size();
  Range counts, lengths, groups, content_offsets, content_lengths;
  std::size_t max_shared = 0;
  for (const auto& page : layout.pages) {
    counts.add(page.units.size());
    lengths.add(page.length);
    content_offsets.add(page.content_offset);
    content_lengths.add(page.content_length);
    max_shared = std::max(max_shared, page.shared_ids.size());
  }
  const auto count_bits = static_cast<unsigned>(std::bit_width(max_shared));
  const auto id_bits = static_cast<unsigned>(std::bit_width(total));
  HintBits bits(limit);
  bits.word(counts.low);
  bits.word(prefix + first.offset);
  bits.half(counts.width());
  bits.word(lengths.low);
  bits.half(lengths.width());
  bits.word(content_offsets.low);
  bits.half(content_offsets.width());
  bits.word(content_lengths.low);
  bits.half(content_lengths.width());
  bits.half(count_bits);
  bits.half(id_bits);
  bits.half(0);  // No fractional positioning hints.
  bits.half(4);

  const auto column = [&](auto field, unsigned width) {
    for (const auto& page : layout.pages) {
      bits.put(field(page), width);
    }
    bits.align();
  };
  const auto delta_length = [&](const Section& page) { return page.length - lengths.low; };
  column([&](const Section& page) { return page.units.size() - counts.low; }, counts.width());
  column(delta_length, lengths.width());
  column([](const Section& page) { return page.shared_ids.size(); }, count_bits);
  for (const auto& page : layout.pages) {
    for (const auto id : page.shared_ids) {
      bits.put(id, id_bits);
    }
  }
  bits.align();
  // The numerator column has width zero.
  column([&](const Section& page) { return page.content_offset - content_offsets.low; },
         content_offsets.width());
  column([&](const Section& page) { return page.content_length - content_lengths.low; },
         content_lengths.width());

  dict.set("S", integer(bits.data.size()));
  for (const auto* section : {&first, &shared}) {
    for (const auto& unit : section->units) {
      groups.add(unit.length);
    }
  }
  bits.word(shared.units.empty() ? 0 : shared.units.front().number);
  bits.word(shared.units.empty() ? 0 : prefix + shared.offset);
  bits.word(first.units.size());
  bits.word(total);
  bits.half(0);  // One physical object per group.
  bits.word(groups.low);
  bits.half(groups.width());
  for (const auto* section : {&first, &shared}) {
    for (const auto& unit : section->units) {
      bits.put(unit.length - groups.low, groups.width());
    }
  }
  bits.align();
  for (std::size_t i = 0; i < total; ++i) {
    bits.put(0, 1);  // No signatures.
  }
  bits.align();
  if (layout.outline_count) {
    dict.set("O", integer(bits.data.size()));
    bits.word(layout.outline_first);
    bits.word(prefix + outline_offset);
    bits.word(layout.outline_count);
    bits.word(layout.outline_length);
  }
  if (bits.overflow) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Annex F hint size or field overflow"};
  }
  return std::move(bits.data);
}

}  // namespace

Result<Bytes> Writer::Revision::linearized(Graph& graph, bool modern, std::size_t batch) {
  auto planned = plan_layout(doc_, opts_, graph, *ref_for(trailer_, "Root"), security_ != nullptr,
                             modern, batch);
  if (!planned) {
    return planned.error();
  }
  auto& layout = planned.value();
  graph.rewrite(trailer_);

  // Serialize every payload exactly once, including its final object number,
  // compression, IV and padding. All body offsets initially exclude Parts 1-3
  // and 5. Only these relative offsets are needed to measure the hint groups.
  Bytes header;
  header.swap(out_);
  const auto emit_section = [&](Section& section) -> Result<void> {
    section.offset = out_.size();
    for (auto& unit : section.units) {
      const auto start = out_.size();
      Result<void> status;
      if (unit.single) {
        status = emit(unit.single->output, std::move(unit.single->value), &graph);
      } else {
        std::string pairs;
        std::string body;
        for (auto* member : unit.members) {
          graph.rewrite(member->value);
          pairs +=
              std::to_string(member->output.obj_num) + " " + std::to_string(body.size()) + "\n";
          body += cos::serialize_object(member->value);
          body += '\n';
        }
        const auto limit = doc_.limits().max_decompressed_bytes;
        if (pairs.size() > limit || body.size() > limit - pairs.size()) {
          return Error{ErrorCode::DecompressionLimitExceeded, 0, "Object stream exceeds limit"};
        }
        status = write_group(unit.number, unit.members, std::move(pairs), body);
      }
      if (!status) {
        return status;
      }
      unit.length = out_.size() - start;
      if (unit.number >= layout.outline_first &&
          unit.number - layout.outline_first < layout.outline_count) {
        layout.outline_length += unit.length;
      }
    }
    section.length = out_.size() - section.offset;
    if (section.content_count) {
      section.content_offset = section.units.front().length;
      for (std::size_t i = 1; i <= section.content_count; ++i) {
        section.content_length += section.units[i].length;
      }
    }
    return {};
  };
  if (auto status = emit_section(layout.open); !status) {
    return status.error();
  }
  if (security_) {
    trailer_.set("Encrypt", CosObject::make_ref(layout.encryption, 0));
    begin({layout.encryption, 0});
    append(cos::serialize_object(CosObject::make_dict(security_->dictionary()), syntax_));
    append("\nendobj\n");
  }
  for (auto& page : layout.pages) {
    if (auto status = emit_section(page); !status) {
      return status.error();
    }
  }
  for (auto* section : {&layout.shared, &layout.rest}) {
    if (auto status = emit_section(*section); !status) {
      return status.error();
    }
  }

  trailer_.set("Size", integer(layout.size));
  update_id(trailer_, out_, rows_, opts_.deterministic_id);
  const auto first_trailer = trailer_;
  const auto& first = layout.pages.front();
  const auto outline_offset = layout.outline_count ? rows_.at(layout.outline_first).field1 : 0;

  // Part 2 has a fixed allocation. Part 3 contains the high-numbered
  // subsection and its /Prev runs forward to Part 11.
  Bytes body;
  body.swap(out_);
  header.swap(out_);
  Rows main_rows;
  while (!rows_.empty() && rows_.begin()->first < layout.parameters) {
    main_rows.insert(main_rows.end(), rows_.extract(rows_.begin()));
  }
  begin({layout.parameters, 0});
  const auto dictionary = out_.size();
  constexpr std::size_t reserved = 200;
  append(std::string(reserved, ' '));
  append("\nendobj\n");
  const auto first_xref = out_.size();
  rows_[layout.hint] = {XRefEntryType::InUse, 0, 0};
  const auto write_front = [&](std::int64_t prev) -> Result<void> {
    trailer_ = first_trailer;
    trailer_.set("Prev", CosObject::make_int(prev));
    if (modern) {
      return binary(layout.first_xref, true);
    }
    auto status = classic();
    if (status) {
      append("startxref\n0\n%%EOF\n");
    }
    return status;
  };
  if (auto status = write_front(std::numeric_limits<std::int64_t>::max()); !status) {
    return status.error();
  }
  const auto prefix = out_.size();

  CosDict hint_dict;
  if (outline_offset > std::numeric_limits<std::size_t>::max() - prefix) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Linearized outline offset too large"};
  }
  auto hints = make_hints(layout, prefix, static_cast<std::size_t>(outline_offset), hint_dict,
                          doc_.limits().max_decompressed_bytes);
  if (!hints) {
    return hints.error();
  }
  const auto filter = CosObject::make_name("FlateDecode");
  auto encoded = doc_.codecs().encode_pipeline(hints.value(), filter);
  if (!encoded) {
    return encoded.error();
  }
  hint_dict.set("Filter", filter);
  if (auto status = stream_object({layout.hint, 0}, std::move(hint_dict), encoded.value());
      !status) {
    return status.error();
  }
  const auto hint_data = View(out_).subspan(prefix);
  const Bytes hint(hint_data.begin(), hint_data.end());
  const auto hint_offset = prefix + first.offset;
  const auto first_end = hint_offset + hint.size() + first.length;
  const auto main_xref = prefix + hint.size() + body.size();
  if ((!modern && std::cmp_greater(main_xref, 9'999'999'999ULL)) ||
      !std::in_range<std::int64_t>(main_xref)) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Linearized XRef offset too large"};
  }
  // Rebase only physical offsets. Type 2 entries already contain their final
  // container number and member index.
  for (auto& [n, row] : rows_) {
    if (row.type == XRefEntryType::InUse && n != layout.parameters && n != layout.first_xref) {
      if (n == layout.hint) {
        row.field1 = hint_offset;
      } else {
        row.field1 += prefix + (row.field1 >= first.offset ? hint.size() : 0);
      }
    }
  }
  for (auto& [n, row] : main_rows) {
    if (row.type == XRefEntryType::InUse) {
      row.field1 += prefix + hint.size();
    }
  }
  out_.resize(first_xref);
  if (auto status = write_front(static_cast<std::int64_t>(main_xref)); !status) {
    return status.error();
  }
  if (out_.size() > prefix) {
    return Error{ErrorCode::SyntaxError, 0, "First-page XRef exceeded its reserved size"};
  }
  out_.resize(prefix, std::byte{' '});
  out_.back() = std::byte{'\n'};
  out_.reserve(main_xref);
  const auto before = View(body).first(first.offset);
  const auto after = View(body).subspan(first.offset);
  out_.insert(out_.end(), before.begin(), before.end());
  out_.insert(out_.end(), hint.begin(), hint.end());
  out_.insert(out_.end(), after.begin(), after.end());

  // Part 11. For tables /T points to the whitespace just before entry zero.
  // For streams it is the object offset. The final startxref points backwards
  // to Part 3, so an ordinary reader sees that section as the newest revision.
  rows_ = std::move(main_rows);
  trailer_ = {};
  trailer_.set("Size", integer(layout.parameters));
  const auto t = modern ? main_xref
                        : main_xref + std::string("xref\n0 ").size() +
                              std::to_string(layout.parameters).size();
  if (auto status = modern ? binary(layout.main_xref) : classic(); !status) {
    return status.error();
  }
  append("startxref\n" + std::to_string(first_xref) + "\n%%EOF\n");
  const auto params = "<< /Linearized 1 /L " + std::to_string(out_.size()) + " /H [" +
                      std::to_string(hint_offset) + " " + std::to_string(hint.size()) + "] /O " +
                      std::to_string(first.units.front().number) + " /E " +
                      std::to_string(first_end) + " /N " + std::to_string(layout.pages.size()) +
                      " /T " + std::to_string(t) + " >>";
  if (params.size() > reserved) {
    return Error{ErrorCode::ContainerLimitExceeded, 0, "Linearization parameters too long"};
  }
  std::ranges::copy(bytes(params), std::span(out_).subspan(dictionary).begin());
  return std::move(out_);
}

Result<Bytes> Linearizer::write_linearized(const Document& doc, const WriteOptions& opts) {
  // Annex F requires each page to stand alone, without fetching its ancestors.
  // The caller's edits and lazy stream sources remain untouched.
  auto prepared = doc;
  if (auto status = push_inherited_attributes_to_pages(prepared); !status) {
    return status.error();
  }
  return Writer::Revision(prepared, opts).full(true);
}

}  // namespace vellum::doc
