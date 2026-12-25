#include "vellum/doc/linearize.hpp"

#include <algorithm>
#include <cstddef>
#include <set>
#include <span>
#include <string>
#include <type_traits>
#include <utility>

#include "linearization_graph.hpp"

namespace vellum::doc {
namespace {

using cos::CosDict;
using cos::CosObject;
using cos::CosRef;
using Bytes = std::span<const std::byte>;

Error invalid(std::string message) {
  return {ErrorCode::SyntaxError, 0, std::move(message)};
}

bool direct(const CosObject& value) {
  if (const auto* dict = value.as_dict()) {
    return std::ranges::all_of(dict->entries, [](const auto& item) { return direct(item.value); });
  }
  if (const auto* array = value.as_array()) {
    return std::ranges::all_of(array->elements, direct);
  }
  return !value.is_ref();
}

Result<void> parameters(const cos::IndirectObject& object, std::size_t size,
                        LinearizationInfo& info) {
  const auto* dict = object.value.as_dict();
  const auto* version = dict ? dict->get("Linearized") : nullptr;
  if (!version || version->as_number() != 1.0) {
    return invalid("Expected /Linearized 1 in the first indirect object");
  }
  info.is_linearized = true;
  if (!direct(object.value)) {
    return invalid("Linearization parameters must be direct objects");
  }
  auto read = [dict](const char* name, auto& field) {
    const auto value = dict->get_int(name);
    using T = std::remove_reference_t<decltype(field)>;
    if (!value || *value <= 0 || !std::in_range<T>(*value)) {
      return false;
    }
    field = static_cast<T>(*value);
    return true;
  };
  if (!read("L", info.file_length) || !read("O", info.first_page_obj) ||
      !read("E", info.first_page_end) || !read("N", info.page_count) ||
      !read("T", info.main_xref_offset)) {
    return invalid("Expected positive integer /L, /O, /E, /N and /T linearization parameters");
  }
  if (dict->contains("P")) {
    const auto page = dict->get_int("P");
    if (!page || *page < 0 || *page >= info.page_count) {
      return invalid("First page /P outside /N pages");
    }
    info.first_page_number = static_cast<std::uint32_t>(*page);
  }
  const auto* h = dict->get("H");
  const auto* hints = h ? h->as_array() : nullptr;
  if (!hints || hints->elements.size() != 2) {
    return invalid("Expected /H [offset length] for the primary hint stream");
  }
  const auto start = hints->elements[0].as_int();
  const auto length = hints->elements[1].as_int();
  if (!start || !length || *start <= 0 || *length <= 0 || std::cmp_greater(*start, size) ||
      std::cmp_greater(*length, size - static_cast<std::size_t>(*start))) {
    return invalid("Primary hint stream /H range outside file");
  }
  info.hint_offset = static_cast<std::uint64_t>(*start);
  info.hint_length = static_cast<std::uint64_t>(*length);
  if (info.file_length != size) {
    return invalid("Linearization /L does not match file length");
  }
  return {};
}

bool at(const Document& doc, CosRef ref, std::uint64_t position) {
  const auto it = doc.xref().entries.find(ref.obj_num);
  return it != doc.xref().entries.end() && it->second.type == XRefEntryType::InUse &&
         it->second.field1 == position && it->second.field2 == ref.gen_num;
}

// Require the final startxref to belong to Part 11. A search from EOF alone
// could match the optional first-page footer or text embedded in a comment.
bool final_footer(cos::Lexer& lexer, std::size_t first_xref) {
  const auto marker = lexer.next_token();
  const auto offset = lexer.next_token();
  auto& reader = lexer.reader();
  if (!marker || marker.value().kind != cos::TokenKind::Keyword ||
      marker.value().text != "startxref" || reader.size() - marker.value().offset > 1024 ||
      !offset || offset.value().kind != cos::TokenKind::Integer ||
      !std::cmp_equal(offset.value().int_value, first_xref)) {
    return false;
  }
  const auto skip_space = [&] {
    while (reader.peek() && cos::is_pdf_whitespace(*reader.peek())) {
      reader.skip(1);
    }
  };
  skip_space();
  if (!reader.starts_with("%%EOF")) {
    return false;
  }
  reader.skip(5);
  skip_space();
  return reader.at_eof();
}

// The document parser has already decoded the rows. Check the section boundaries and
// each trailer separately, since the merged XRef alone loses these distinctions.
Result<CosDict> section(const Document& doc, std::size_t offset, std::size_t first,
                        std::size_t count, const LinearizationInfo& info) {
  const auto data = doc.original_bytes();
  const ParseOptions strict{ParseMode::Strict, doc.limits()};
  ByteReader cursor(data, offset);
  if (cursor.starts_with("xref")) {
    cos::Lexer lexer(cursor, strict);
    const auto keyword = lexer.next_token();
    const auto number = lexer.next_token();
    const auto size = lexer.next_token();
    if (!keyword || keyword.value().text != "xref" || !number ||
        number.value().kind != cos::TokenKind::Integer ||
        !std::cmp_equal(number.value().int_value, first) || !size ||
        size.value().kind != cos::TokenKind::Integer ||
        !std::cmp_equal(size.value().int_value, count)) {
      return invalid("Invalid linearized XRef subsection range");
    }
    auto& reader = lexer.reader();
    const auto eol = reader.read_byte();
    if (eol != '\r' && eol != '\n') {
      return invalid("Expected line break before XRef rows");
    }
    if (eol == '\r' && reader.peek() == '\n') {
      reader.skip(1);
    }
    // Table F.1: /T addresses the whitespace immediately before object zero's row.
    if (!first && info.main_xref_offset != reader.position() - 1) {
      return invalid("/T does not precede the main XRef entry for object 0");
    }
    if (count > reader.remaining() / 20 || !reader.skip(count * 20)) {
      return invalid("Truncated linearized XRef subsection");
    }
    auto trailer = lexer.next_token();
    if (!trailer || trailer.value().kind != cos::TokenKind::Keyword ||
        trailer.value().text != "trailer") {
      return invalid("Linearized XRef must have exactly one subsection");
    }
    cos::Parser parser(reader, strict);
    auto value = parser.parse_object();
    if (!value || !value.value().is_dict()) {
      return invalid("Missing linearized trailer dictionary");
    }
    if (!first && !final_footer(parser.lexer(), doc.summary().startxref_offset)) {
      return invalid("Invalid startxref or %%EOF after main XRef trailer");
    }
    return *value.value().as_dict();
  }

  cos::Parser parser(cursor, strict);
  auto object = parser.parse_indirect_object();
  if (!object || !at(doc, object.value().ref, offset)) {
    return invalid("Linearized XRef stream is missing its own entry");
  }
  const auto* stream = object.value().value.as_stream();
  if (!stream || stream->dict.get_name("Type") != "XRef") {
    return invalid("Expected a linearized /Type /XRef stream");
  }
  if (!first && !final_footer(parser.lexer(), doc.summary().startxref_offset)) {
    return invalid("Invalid startxref or %%EOF after main XRef stream");
  }
  // Table F.1 names the stream object. Some producers (including qpdf) count
  // the single preceding whitespace byte as for the classic table.
  if (!first && info.main_xref_offset != offset &&
      (!offset || info.main_xref_offset != offset - 1 ||
       !cos::is_pdf_whitespace(std::to_integer<std::uint8_t>(data[offset - 1])))) {
    return invalid("/T does not locate the main XRef stream");
  }
  const auto* index = stream->dict.get("Index");
  if (index || first) {
    const auto* a = index ? index->as_array() : nullptr;
    if (!a || a->elements.size() != 2 ||
        !std::cmp_equal(a->elements[0].as_int().value_or(-1), first) ||
        !std::cmp_equal(a->elements[1].as_int().value_or(-1), count)) {
      return invalid("Incorrect linearized XRef stream /Index");
    }
  }
  return stream->dict;
}

Result<void> check_xrefs(const Document& doc, const LinearizationInfo& info,
                         const cos::IndirectObject& params, std::size_t first_xref) {
  const auto& table = doc.xref();
  const auto size = table.entries.size();
  const auto split = params.ref.obj_num;
  if (doc.summary().startxref_offset != first_xref) {
    return invalid("Final startxref must point immediately after the linearization dictionary");
  }
  if (table.used_recovery_scan || table.xref_offsets.size() != 2 ||
      table.xref_offsets[0] != first_xref || split >= size ||
      !at(doc, params.ref, params.byte_offset)) {
    return invalid("Expected two linked, intact linearized XRef sections");
  }
  const auto main = table.xref_offsets[1];
  auto first = section(doc, first_xref, split, size - split, info);
  if (!first) {
    return first.error();
  }
  const auto* root = first.value().get("Root");
  if (!root || !root->is_ref() || root->as_ref()->obj_num < split ||
      !std::cmp_equal(first.value().get_int("Size").value_or(-1), size) ||
      !std::cmp_equal(first.value().get_int("Prev").value_or(-1), main) || main <= first_xref) {
    return invalid("Invalid first-page XRef /Size, /Root or /Prev");
  }
  if (info.first_page_end > main || info.first_page_end <= first_xref) {
    return invalid("First-page end /E outside the document body");
  }
  const auto catalog = table.entries.find(root->as_ref()->obj_num);
  if (catalog == table.entries.end() || catalog->second.type != XRefEntryType::InUse ||
      catalog->second.field1 <= first_xref || catalog->second.field1 >= info.hint_offset) {
    return invalid("Expected an uncompressed catalog in Part 4");
  }
  const auto root_value = doc.resolve_object(*root->as_ref());
  if (!root_value || !root_value.value().is_dict() ||
      root_value.value().as_dict()->get_name("Type") != "Catalog") {
    return invalid("First-page trailer /Root does not identify the catalog");
  }
  auto last = section(doc, main, 0, split, info);
  if (!last) {
    return last.error();
  }
  if (last.value().contains("Prev") || last.value().get_int("Size") != split) {
    return invalid("Invalid main XRef /Size or /Prev");
  }
  bool compressed = false;
  for (std::size_t number = 0; number < size; ++number) {
    if (!std::in_range<std::uint32_t>(number)) {
      return invalid("Linearized object number exceeds PDF limits");
    }
    const auto it = table.entries.find(static_cast<std::uint32_t>(number));
    if (it == table.entries.end() || (number == 0) != (it->second.type == XRefEntryType::Free)) {
      return invalid("Linearized XRef objects must be consecutive from object 1");
    }
    const auto& entry = it->second;
    if (number == split) {
      compressed = false;
    }
    // Validate row targets independently of the hint walk. Part 9 objects
    // such as /Info are not otherwise visited when inspecting linearization.
    if (number != 0) {
      const auto generation = entry.type == XRefEntryType::Compressed ? 0U : entry.field2;
      auto object = doc.resolve_object({it->first, static_cast<std::uint16_t>(generation)});
      if (!object) {
        return object.error();
      }
    }
    if (entry.type == XRefEntryType::InUse) {
      if (compressed) {
        return invalid("Uncompressed object follows compressed members in linearized XRef");
      }
      const bool first_group =
          entry.field1 < info.first_page_end || entry.field1 == info.hint_offset;
      if (entry.field1 > main || (number >= split) != first_group) {
        return invalid("XRef object lies on the wrong side of first-page end /E");
      }
    } else if (entry.type == XRefEntryType::Compressed) {
      compressed = true;
      if ((number >= split) != (entry.field1 >= split)) {
        return invalid("Compressed member and object stream belong to different XRef sections");
      }
    }
  }
  return {};
}

// Measure real object extents, including separators, without searching binary data
// for "endobj" or trusting lengths from the hints under test.
Result<std::size_t> end_of_object(const Document& doc, CosRef ref, std::size_t offset) {
  if (!at(doc, ref, offset)) {
    return invalid("Expected consecutive page or shared objects at byte " + std::to_string(offset));
  }
  cos::Parser parser(ByteReader(doc.original_bytes(), offset), {ParseMode::Strict, doc.limits()});
  auto object = parser.parse_indirect_object([&](CosRef length) -> Result<std::int64_t> {
    auto value = doc.dereference(CosObject(length));
    if (!value) {
      return value.error();
    }
    return value.value().as_int().value_or(-1);
  });
  if (!object) {
    return object.error();
  }
  if (object.value().ref != ref || object.value().byte_offset != offset) {
    return invalid("Object header disagrees with linearized XRef");
  }
  parser.lexer().skip_whitespace_and_comments();
  return parser.lexer().reader().position();
}

struct Page {
  std::size_t start = 0;
  std::size_t count = 0;
  std::size_t length = 0;
  std::size_t content_offset = 0;
  std::size_t content_length = 0;
  std::vector<std::uint32_t> shared;
};

struct Shared {
  std::uint32_t number;
  std::size_t length;
};

struct Layout {
  std::vector<Page> pages;
  std::vector<Shared> shared;
  std::size_t shared_start = 0;
};

// F.4 positions omit the entire primary hint object, including its wrapper.
std::uint64_t hint_position(std::size_t position, const LinearizationInfo& info) {
  return position > info.hint_offset ? position - info.hint_length : position;
}

Result<std::set<CosRef>> content_streams(const Document& doc, CosRef page) {
  auto object = doc.resolve_object(page);
  if (!object) {
    return object.error();
  }
  const auto* dict = object.value().as_dict();
  if (!dict || !dict->contains("MediaBox")) {
    return invalid("Linearized pages require an explicit /MediaBox");
  }
  std::set<CosRef> refs;
  if (const auto* contents = dict->get("Contents")) {
    auto value = doc.dereference(*contents);
    if (!value) {
      return value.error();
    }
    if (const auto* array = value.value().as_array()) {
      for (const auto& item : array->elements) {
        const auto ref = item.as_ref();
        if (!ref) {
          return invalid("Expected indirect stream references in /Contents");
        }
        refs.insert(*ref);
      }
    } else if (value.value().is_stream() && contents->is_ref()) {
      refs.insert(*contents->as_ref());
    } else {
      return invalid("Expected a stream or array in /Contents");
    }
  }
  return refs;
}

Result<Layout> measure(const Document& doc, const LinearizationInfo& info,
                       const std::vector<detail::PageDependencies>& pages) {
  const auto& entries = doc.xref().entries;
  std::vector<std::size_t> uses(entries.size());
  for (const auto& page : pages) {
    if (!page.objects.contains(page.page)) {
      return invalid("Missing page object in the page layout");
    }
    for (const auto ref : page.objects) {
      if (ref.obj_num >= uses.size()) {
        return invalid("Out-of-range reference in page layout");
      }
      ++uses[ref.obj_num];
    }
  }
  const auto first = entries.find(info.first_page_obj);
  if (first == entries.end() || first->second.type != XRefEntryType::InUse ||
      first->second.field1 >= doc.original_bytes().size()) {
    return invalid("First page /O must reference an uncompressed page object");
  }
  auto pos = static_cast<std::size_t>(first->second.field1);
  const auto hint_end = static_cast<std::size_t>(info.hint_offset + info.hint_length);
  if (hint_end != pos && info.hint_offset != info.first_page_end) {
    return invalid("Primary hint stream /H must precede or follow the first-page section");
  }
  Layout layout;
  std::uint64_t expected = info.first_page_obj;
  for (const auto& page : pages) {
    const bool is_first = layout.pages.empty();
    if (page.page.obj_num != expected || !at(doc, page.page, pos)) {
      return invalid("Page objects must start each page section in document order");
    }
    Page actual;
    actual.start = pos;
    auto contents = content_streams(doc, page.page);
    if (!contents) {
      return contents.error();
    }
    for (const auto ref : page.objects) {
      if (!is_first && uses[ref.obj_num] > 1) {
        actual.shared.push_back(ref.obj_num);
        continue;
      }
      if (ref.obj_num != expected++) {
        return invalid("Non-consecutive object numbers in page section");
      }
      auto end = end_of_object(doc, ref, pos);
      if (!end) {
        return end.error();
      }
      if (is_first) {
        layout.shared.push_back({ref.obj_num, end.value() - pos});
      }
      if (contents.value().contains(ref)) {
        if (!actual.content_length) {
          actual.content_offset = pos - actual.start;
        }
        actual.content_length = end.value() - actual.start - actual.content_offset;
      }
      ++actual.count;
      pos = end.value();
    }
    actual.length = pos - actual.start;
    layout.pages.push_back(std::move(actual));
    if (is_first) {
      if (pos != info.first_page_end) {
        return invalid("/E differs from the measured end of the first page");
      }
      if (pos == info.hint_offset) {
        pos = hint_end;
      }
      expected = 1;
    }
  }
  // Part 8 contains only resources shared outside the first page.
  for (std::size_t n = 1; n < uses.size(); ++n) {
    if (uses[n] < 2) {
      continue;
    }
    const CosRef ref{static_cast<std::uint32_t>(n), 0};
    if (pages.front().objects.contains(ref)) {
      continue;
    }
    if (n != expected++) {
      return invalid("Shared objects must immediately follow the remaining pages");
    }
    if (!layout.shared_start) {
      layout.shared_start = pos;
    }
    auto end = end_of_object(doc, ref, pos);
    if (!end) {
      return end.error();
    }
    layout.shared.push_back({ref.obj_num, end.value() - pos});
    pos = end.value();
  }
  return layout;
}

// Tables F.3-F.6 store columns, not rows. Width zero encodes a constant
// column. Field errors are sticky, checked before accepting each table.
class HintBits {
public:
  explicit HintBits(Bytes data) : data_(data) {}

  std::uint32_t read(std::uint32_t width) {
    if (width > 32 || !ok_) {
      ok_ = false;
      return 0;
    }
    std::uint32_t value = 0;
    for (std::uint32_t i = 0; i < width; ++i) {
      if (data_.empty()) {
        ok_ = false;
        return 0;
      }
      value = (value << 1) | ((std::to_integer<unsigned>(data_.front()) >> (7U - bit_)) & 1U);
      if (++bit_ == 8) {
        bit_ = 0;
        data_ = data_.subspan(1);
      }
    }
    return value;
  }

  std::uint32_t width() {
    const auto n = read(16);
    ok_ = ok_ && n <= 32;
    return n;
  }

  void align() {
    if (bit_ && read(8 - bit_) != 0) {
      ok_ = false;
    }
  }

  bool done() {
    align();
    return ok_ && data_.empty();
  }

private:
  Bytes data_;
  unsigned bit_ = 0;
  bool ok_ = true;
};

// Resolve the group index of each referenced physical object before checking
// the page table. All allocation sizes are bounded by the measured layout.
Result<void> shared_table(Bytes data, const LinearizationInfo& info, Layout& layout,
                          std::size_t xref_size) {
  HintBits bits(data);
  const auto first_number = bits.read(32);
  const auto first_position = bits.read(32);
  const auto first_groups = bits.read(32);
  const auto groups = bits.read(32);
  const auto object_bits = bits.width();
  const std::uint64_t min_length = bits.read(32);
  const auto length_bits = bits.width();
  const auto boundary = layout.pages.front().count;
  const auto& objects = layout.shared;
  if (first_groups == 0 || first_groups > groups || first_groups > boundary ||
      groups > objects.size() ||
      first_number != (boundary < objects.size() ? objects[boundary].number : 0) ||
      first_position != hint_position(layout.shared_start, info)) {
    return invalid("Shared object hint table F.5 disagrees with the shared objects section");
  }
  std::vector<std::uint64_t> lengths;
  for (std::size_t i = 0; i < groups; ++i) {
    lengths.push_back(min_length + bits.read(length_bits));
  }
  bits.align();
  std::size_t signatures = 0;
  for (std::size_t i = 0; i < groups; ++i) {
    signatures += bits.read(1);
  }
  bits.align();
  for (std::size_t i = 0; i < signatures; ++i) {
    for (int word = 0; word < 4; ++word) {
      bits.read(32);  // Optional 128-bit cache identifier, opaque to the layout check.
    }
  }
  std::vector<std::uint32_t> ids(xref_size);
  std::size_t index = 0;
  for (std::uint32_t id = 0; id < groups; ++id) {
    const auto limit = id < first_groups ? boundary : objects.size();
    const auto extra = bits.read(object_bits);
    if ((id == first_groups && index != boundary) || index >= limit || extra >= limit - index) {
      return invalid("Shared object hint table F.6 group crosses a section boundary");
    }
    std::uint64_t length = 0;
    const auto end = index + extra + 1;
    for (; index < end; ++index) {
      ids[objects[index].number] = id;
      length += objects[index].length;
    }
    if (length != lengths[id]) {
      return invalid("Shared object hint table F.6 group length differs from measured bytes");
    }
  }
  if (index != objects.size() || std::ranges::min(lengths) != min_length || !bits.done()) {
    return invalid("Invalid shared object hint table F.5/F.6 length, minimum or object count");
  }
  for (auto& page : layout.pages) {
    for (auto& number : page.shared) {
      number = ids[number];
    }
    std::ranges::sort(page.shared);
    page.shared.erase(std::unique(page.shared.begin(), page.shared.end()), page.shared.end());
  }
  return {};
}

Result<void> page_table(Bytes data, const LinearizationInfo& info, const Layout& layout) {
  HintBits bits(data);
  const std::uint64_t min_objects = bits.read(32);
  const auto first_offset = bits.read(32);
  const auto object_bits = bits.width();
  const std::uint64_t min_length = bits.read(32);
  const auto length_bits = bits.width();
  const std::uint64_t min_content_offset = bits.read(32);
  const auto offset_bits = bits.width();
  const std::uint64_t min_content_length = bits.read(32);
  const auto content_bits = bits.width();
  const auto shared_bits = bits.width();
  const auto id_bits = bits.width();
  const auto numerator_bits = bits.width();
  const auto denominator = bits.read(16);

  const auto& pages = layout.pages;
  if (first_offset != hint_position(pages.front().start, info) ||
      min_objects != std::ranges::min_element(pages, {}, &Page::count)->count ||
      min_length != std::ranges::min_element(pages, {}, &Page::length)->length || !denominator) {
    return invalid("Page offset hint table F.3 disagrees with the measured page layout");
  }
  for (const auto& page : pages) {
    if (min_objects + bits.read(object_bits) != page.count) {
      return invalid("Page offset hint table F.4 has an incorrect page object count");
    }
  }
  bits.align();
  for (const auto& page : pages) {
    if (min_length + bits.read(length_bits) != page.length) {
      return invalid("Page offset hint table F.4 has an incorrect page byte length");
    }
  }
  bits.align();
  for (const auto& page : pages) {
    if (bits.read(shared_bits) != page.shared.size()) {
      return invalid("Page offset hint table F.4 has an incorrect shared reference count");
    }
  }
  bits.align();
  for (const auto& page : pages) {
    std::vector<std::uint32_t> ids;
    for (std::size_t i = 0; i < page.shared.size(); ++i) {
      ids.push_back(bits.read(id_bits));
    }
    std::ranges::sort(ids);
    if (ids != page.shared) {
      return invalid("Page offset hint table F.4 refers to the wrong shared object groups");
    }
  }
  bits.align();
  for (const auto& page : pages) {
    for (std::size_t i = 0; i < page.shared.size(); ++i) {
      // F.4 item 5 reserves values >= denominator for objects needed
      // outside the content stream (such as annotations).
      bits.read(numerator_bits);
    }
  }
  bits.align();
  std::vector<std::uint64_t> offsets;
  for (std::size_t i = 0; i < pages.size(); ++i) {
    offsets.push_back(min_content_offset + bits.read(offset_bits));
  }
  bits.align();
  bool seen_min_length = false;
  for (std::size_t i = 0; i < pages.size(); ++i) {
    const auto length = min_content_length + bits.read(content_bits);
    seen_min_length |= length == min_content_length;
    // Acrobat and qpdf request the whole page. A narrower hint must delimit
    // the actual /Contents objects, including the stream wrappers.
    const auto& page = pages[i];
    if (!(offsets[i] == 0 && length == page.length) &&
        !(offsets[i] == page.content_offset && length == page.content_length)) {
      return invalid("Page offset hint table F.4 does not match the /Contents range");
    }
  }
  if (!seen_min_length || std::ranges::min(offsets) != min_content_offset || !bits.done()) {
    return invalid("Invalid page offset hint table F.3/F.4 length, minimum or bit widths");
  }
  return {};
}

Result<void> hints(const Document& doc, const LinearizationInfo& info, Layout& layout,
                   std::optional<CosRef>& context) {
  const auto start = static_cast<std::size_t>(info.hint_offset);
  const auto& entries = doc.xref().entries;
  const auto entry = std::ranges::find_if(entries, [&](const auto& item) {
    return item.second.type == XRefEntryType::InUse && item.second.field1 == start;
  });
  if (entry == entries.end()) {
    return invalid("/H does not point to an indirect object");
  }
  context = CosRef{entry->first, static_cast<std::uint16_t>(entry->second.field2)};
  auto end = end_of_object(doc, *context, start);
  if (!end) {
    return end.error();
  }
  auto object = doc.resolve_object(*context);
  if (!object) {
    return object.error();
  }
  const auto* stream = object.value().as_stream();
  if (!stream) {
    return invalid("Expected primary hint stream at /H");
  }
  for (const auto& field : stream->dict.entries) {
    if (field.key == "Length" && field.value.is_ref()) {
      end = end_of_object(doc, *field.value.as_ref(), end.value());
      if (!end) {
        return end.error();
      }
    } else if (!direct(field.value)) {
      return invalid("Hint stream dictionary requires direct values");
    }
  }
  if (end.value() - start != info.hint_length) {
    return invalid("/H length differs from the measured primary hint object length");
  }
  auto decoded = doc.decode_stream(*stream);
  if (!decoded) {
    return decoded.error();
  }
  Bytes data(decoded.value());
  const auto s = stream->dict.get_int("S");
  if (!s || *s < 36 || std::cmp_greater_equal(*s, data.size())) {
    return invalid("Primary hint stream /S outside decoded data");
  }
  const auto split = static_cast<std::size_t>(*s);
  // Additional hint tables (e.g. /O for outlines) may follow F.6.
  auto limit = data.size();
  for (const auto key : {"T", "O", "A", "E", "V", "I", "C", "L", "R", "B"}) {
    if (const auto offset = stream->dict.get_int(key)) {
      if (*offset <= *s || std::cmp_greater_equal(*offset, data.size())) {
        return invalid("Optional hint table offset outside decoded data");
      }
      limit = std::min(limit, static_cast<std::size_t>(*offset));
    }
  }
  auto shared = shared_table(data.subspan(split, limit - split), info, layout, entries.size());
  if (!shared) {
    return shared;
  }
  return page_table(data.first(split), info, layout);
}

Result<void> inspect_file(const Document& doc, LinearizationInfo& info,
                          std::optional<CosRef>& context) {
  const auto bytes = doc.original_bytes();
  auto header = cos::Parser::parse_header(bytes, ParseMode::Strict);
  if (!header) {
    return header.error();
  }
  cos::Parser parser(ByteReader(bytes.first(std::min<std::size_t>(1024, bytes.size()))),
                     {ParseMode::Strict, doc.limits()});
  auto first = parser.parse_indirect_object();
  if (!first) {
    return invalid("Missing linearization dictionary in the first 1024 bytes");
  }
  context = first.value().ref;
  auto status = parameters(first.value(), bytes.size(), info);
  if (!status) {
    return status;
  }
  if (!doc.dirty_objects().empty() || doc.trailer_dirty()) {
    return invalid("Unsaved edits invalidate the original linearization layout");
  }
  cos::Lexer after(ByteReader(bytes, parser.lexer().reader().position()));
  after.skip_whitespace_and_comments();
  status = check_xrefs(doc, info, first.value(), after.reader().position());
  if (!status) {
    return status;
  }
  const auto selected = info.first_page_number.value_or(0);
  auto pages = detail::page_dependencies(doc, selected);
  if (!pages) {
    return pages.error();
  }
  if (pages.value().size() != info.page_count) {
    return invalid("/N differs from the number of pages in the page tree");
  }
  auto& order = pages.value();
  const auto middle = order.begin() + static_cast<std::ptrdiff_t>(selected);
  std::rotate(order.begin(), middle, middle + 1);
  if (order.front().page.obj_num != info.first_page_obj) {
    return invalid("/O does not identify the first page specified by /P");
  }
  auto layout = measure(doc, info, order);
  if (!layout) {
    return layout.error();
  }
  return hints(doc, info, layout.value(), context);
}

}  // namespace

bool LinearizationReport::valid() const noexcept {
  return info.is_linearized && std::ranges::none_of(issues, [](const CheckIssue& issue) {
           return issue.severity == CheckIssue::Severity::Error;
         });
}

LinearizationReport Linearizer::inspect(const Document& doc) {
  LinearizationReport report;
  std::optional<CosRef> context;
  auto status = inspect_file(doc, report.info, context);
  if (!status) {
    report.issues.push_back(
        {CheckIssue::Severity::Error, status.error().code, context, status.error().message});
  }
  return report;
}

}  // namespace vellum::doc
