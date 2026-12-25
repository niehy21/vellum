#include "vellum/doc/stamping.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <ctime>
#include <limits>
#include <map>
#include <numbers>
#include <set>
#include <span>
#include <string_view>
#include <utility>

#include "../content/image_import.hpp"
#include "../core/font_name.hpp"
#include "annotations_internal.hpp"
#include "cms.hpp"
#include "doc_util.hpp"
#include "truetype_subset.hpp"
#include "utf8.hpp"
#include "vellum/cos/serializer.hpp"

namespace vellum::doc {
namespace {
using cos::CosArray;
using cos::CosDict;
using cos::CosObject;
using cos::CosRef;
using cos::format_pdf_real;

Error invalid(std::string message) {
  return {ErrorCode::SyntaxError, 0, std::move(message)};
}

Error too_large() {
  return {ErrorCode::ContainerLimitExceeded, 0, "Stamp exceeds document limits"};
}

bool positive(double value) {
  return std::isfinite(value) && value > 0;
}

bool unit(double value) {
  return value >= 0 && value <= 1;
}

std::string pair(double x, double y) {
  return format_pdf_real(x) + " " + format_pdf_real(y);
}

struct Size {
  double w, h;
};

struct Page {
  Size size;
  CosDict resources;
  std::string operators;
};

// Use a bottom-left origin in *displayed* points. Undo clockwise /Rotate
// and account for the original crop-box translation in default user space.
Result<Page> begin_page(const Document& doc, const ResolvedPage& page) {
  auto resources = detail::optional_dict(doc, page.dict, "Resources");
  if (!resources)
    return resources.error();
  auto units = detail::lookup(doc, page.dict, "UserUnit");
  if (!units)
    return units.error();
  const double u = units.value().is_null() ? 1 : units.value().as_number().value_or(0);
  const auto box = page.info.crop_box.value_or(page.info.media_box);
  Size size{(box.x1 - box.x0) * u, (box.y1 - box.y0) * u};
  if (!positive(u) || !positive(1 / u) || !positive(size.w) || !positive(size.h))
    return invalid("Invalid visible page dimensions");
  std::string matrix;
  switch (page.info.rotate) {
    case 0:
      matrix = "1 0 0 1 " + pair(box.x0, box.y0);
      break;
    case 90:
      matrix = "0 1 -1 0 " + pair(box.x1, box.y0);
      std::swap(size.w, size.h);
      break;
    case 180:
      matrix = "-1 0 0 -1 " + pair(box.x1, box.y1);
      break;
    case 270:
      matrix = "0 -1 1 0 " + pair(box.x0, box.y1);
      std::swap(size.w, size.h);
      break;
    default:
      return invalid("Rotation must be a multiple of 90 degrees");
  }
  std::string ops = "q\n/Artifact BMC\n" + matrix + " cm\n";
  if (u != 1)
    ops += pair(1 / u, 0) + " " + pair(0, 1 / u) + " 0 0 cm\n";
  ops += "0 0 " + pair(size.w, size.h) + " re W n\n";
  return Page{size, std::move(resources.value()), std::move(ops)};
}

// Clone the resource category as well as /Resources itself. Either can be
// inherited or shared by pages outside this operation's selection.
Result<std::string> bind_resource(const Document& doc, Page& page, std::string key,
                                  std::string_view stem, CosObject resource) {
  auto dict = detail::optional_dict(doc, page.resources, key);
  if (!dict)
    return dict.error();
  const auto limit = doc.limits().max_container_elements;
  if (dict.value().entries.size() >= limit ||
      (!page.resources.contains(key) && page.resources.entries.size() >= limit))
    return too_large();
  std::string name(stem);
  if (dict.value().contains(name)) {
    // A suffix beyond the entry count always leaves a free name in this range.
    std::set<std::string_view> names;
    for (const auto& entry : dict.value().entries) names.insert(entry.key);
    for (std::size_t i = 1; names.contains(name); ++i) name = std::string(stem) + std::to_string(i);
  }
  dict.value().set(name, std::move(resource));
  page.resources.set(std::move(key), CosObject::make_dict(std::move(dict.value())));
  return "/" + name;
}

Result<CosRef> store_ops(Document& doc, std::string_view text) {
  if (text.size() > doc.limits().max_decompressed_bytes)
    return Error{ErrorCode::DecompressionLimitExceeded, 0, "Stamp exceeds stream byte limit"};
  const auto bytes = std::as_bytes(std::span(text));
  return detail::store_stream(doc, {}, {bytes.begin(), bytes.end()});
}

struct Isolation {
  CosRef before{}, after{};
};

Result<void> finish_page(Document& doc, ResolvedPage& page, Page paint, StampOrder order,
                         Isolation& guard) {
  paint.operators += "EMC\nQ\n";
  auto stamp = store_ops(doc, paint.operators);
  if (!stamp)
    return stamp.error();
  auto contents = detail::lookup(doc, page.dict, "Contents");
  if (!contents)
    return contents.error();
  CosArray combined;
  if (const auto* array = contents.value().as_array())
    combined = *array;
  else if (contents.value().is_stream())
    combined.elements.push_back(*page.dict.get("Contents"));
  else if (!contents.value().is_null())
    return invalid("Expected /Contents stream or array");
  auto& streams = combined.elements;
  if (order == StampOrder::Underlay) {
    streams.insert(streams.begin(), CosObject(stamp.value()));
  } else {
    // An existing page can legally leave a clip, CTM, color or text state
    // active. Wrap it without decoding or rewriting its streams.
    if (!streams.empty()) {
      if (!guard.before.obj_num) {
        auto q = store_ops(doc, "q\n");
        auto restore = store_ops(doc, "\nQ\n");
        if (!q || !restore)
          return !q ? q.error() : restore.error();
        guard = {q.value(), restore.value()};
      }
      streams.insert(streams.begin(), CosObject(guard.before));
      streams.emplace_back(guard.after);
    }
    streams.emplace_back(stamp.value());
  }
  if (streams.size() > doc.limits().max_container_elements)
    return too_large();
  page.dict.set("Contents", CosObject::make_array(std::move(combined)));
  page.dict.set("Resources", CosObject::make_dict(std::move(paint.resources)));
  return doc.replace_object(page.info.ref, CosObject::make_dict(std::move(page.dict)));
}

// One subset per face per batch. Never silently turn unencodable scalars into
// question marks. Split into runs only where the selected face lacks a glyph.
struct Fonts {
  std::vector<EmbeddedFont> faces;
  std::map<std::uint32_t, std::size_t> indices;
  double ascent = 0, descent = 0;
};

// A command-line caller can identify an installed face by name. Studio
// supplies an explicit path and TTC face index, which take precedence.
Result<FontSpec> select_face(const FontSpec& spec) {
  if (spec.kind != FontKind::System || !spec.file_path.empty())
    return spec;
  const auto wanted = core::normalized_font_name(spec.name);
  if (!wanted.empty()) {
    static const auto installed = discover_system_fonts();
    auto matches = [&](std::string_view name) {
      return core::normalized_font_name(name) == wanted;
    };
    const SystemFontInfo* selected = nullptr;
    int best = -1;
    for (const auto& face : installed) {
      const bool exact = matches(face.display_name) || matches(face.postscript_name);
      if (!exact && !matches(face.family) && !std::ranges::any_of(face.localized_names, matches))
        continue;
      const int score = (exact ? 4 : 0) + (face.is_bold ? 0 : 2) + (face.is_italic ? 0 : 1);
      if (score > best) {
        best = score;
        selected = &face;
      }
    }
    if (selected)
      return FontSpec{FontKind::System, selected->display_name, selected->file_path,
                      selected->face_index};
  }
  return Error{ErrorCode::NotFound, 0, "Unknown system font: " + spec.name};
}

Result<Fonts> prepare_fonts(Document& doc, const FontSpec& font, std::string_view text) {
  if (text.size() > doc.limits().max_string_bytes)
    return Error{ErrorCode::StringLimitExceeded, 0, "Stamp text exceeds byte limit"};
  std::set<std::uint32_t> required;
  while (!text.empty()) {
    auto cp = detail::next_scalar(text);
    if (!cp)
      return cp.error();
    if (cp.value() != '\n' && cp.value() != '\r')
      required.insert(cp.value() == '\t' ? ' ' : cp.value());
    if (required.size() >= 65535 || required.size() > doc.limits().max_container_elements)
      return too_large();
  }
  if (required.empty())
    return invalid("Stamp text is empty");
  std::string characters;
  for (const auto cp : required) detail::append_utf8(characters, cp);
  auto spec = select_face(font);
  if (!spec)
    return spec.error();
  auto primary = embed_font_for_text(doc, spec.value(), characters, SystemFontCoverage::Available);
  if (!primary)
    return primary.error();
  Fonts fonts;
  const auto retain = [&](EmbeddedFont face) {
    const auto before = required.size();
    for (const auto& [cp, code] : face.unicode_to_code) {
      if (required.erase(cp))
        fonts.indices.emplace(cp, fonts.faces.size());
    }
    if (required.size() != before) {
      fonts.ascent = std::max(fonts.ascent, face.ascent_em);
      fonts.descent = std::min(fonts.descent, face.descent_em);
      fonts.faces.push_back(std::move(face));
    }
  };
  retain(std::move(primary.value()));
  if (!required.empty()) {
    const bool cjk = std::ranges::any_of(required, [](std::uint32_t cp) {
      return (cp >= 0x2e80 && cp <= 0x9fff) || (cp >= 0xac00 && cp <= 0xd7af) ||
             (cp >= 0xf900 && cp <= 0xfaff) || (cp >= 0xff01 && cp <= 0xffef) ||
             (cp >= 0x20000 && cp <= 0x323af);
    });
    auto supplemental = detail::embed_system_fonts(doc, spec.value().name, required, cjk);
    if (!supplemental)
      return supplemental.error();
    for (auto& face : supplemental.value()) retain(std::move(face));
  }
  if (!required.empty()) {
    char hex[8];
    const auto end = std::to_chars(hex, hex + sizeof(hex), *required.begin(), 16).ptr;
    return Error{ErrorCode::NotFound, 0,
                 "No installed font can display U+" + std::string(hex, end)};
  }
  for (auto& face : fonts.faces) {
    if (!face.font_resource.is_ref()) {
      auto ref = detail::allocate(doc, face.font_resource);
      if (!ref)
        return ref.error();
      face.font_resource = CosObject(ref.value());
    }
  }
  return fonts;
}

struct Mark {
  Size size;
  std::string operators;
  std::size_t op_count = 0;
};

// Produce a reusable mark centered at (0,0). Account for each face's own
// glyph advances, including when a single line mixes simple and CID fonts.
Result<Mark> text_mark(const SecurityLimits& limits, const Fonts& fonts,
                       std::span<const std::string> names, std::string_view text, double size,
                       StampPosition position) {
  struct Line {
    double width = 0;
    std::string ops;
  };
  std::vector<Line> lines(1);
  double width = 0;
  std::size_t total = 0, count = 2;
  std::size_t active = names.size();
  std::string run;
  const auto flush = [&]() {
    if (run.empty())
      return;
    const auto& face = fonts.faces[active];
    auto& line = lines.back();
    line.width += face.width_em(run) * size;
    width = std::max(width, line.width);
    const auto old = line.ops.size();
    line.ops += names[active] + " " + format_pdf_real(size) + " Tf " +
                cos::serialize_string({face.encode_utf8(run), face.is_composite}) + " Tj\n";
    total += line.ops.size() - old;
    count += 2;
    run.clear();
  };
  while (!text.empty()) {
    const auto before = text;
    auto cp = detail::next_scalar(text);
    if (!cp)
      return cp.error();
    if (cp.value() == '\n' || cp.value() == '\r') {
      flush();
      if (cp.value() == '\r' && text.starts_with('\n'))
        text.remove_prefix(1);
      lines.emplace_back();
    } else {
      const auto it = fonts.indices.find(cp.value() == '\t' ? ' ' : cp.value());
      if (it == fonts.indices.end())
        return invalid("The selected font cannot display all characters");
      if (active != it->second) {
        flush();
        active = it->second;
      }
      run += cp.value() == '\t' ? " " : before.substr(0, before.size() - text.size());
    }
    if (count + lines.size() > limits.max_content_ops ||
        lines.size() > limits.max_container_elements || total > limits.max_decompressed_bytes)
      return too_large();
  }
  flush();
  const double line_height = (fonts.ascent - fonts.descent) * size;
  const double leading = std::max(1.2 * size, line_height);
  const double height = line_height + static_cast<double>(lines.size() - 1) * leading;
  if (!positive(height) || !std::isfinite(width))
    return invalid("Invalid stamp text dimensions");
  Mark result{{width, height}, "BT\n", count + lines.size()};
  double y = height / 2 - fonts.ascent * size;
  for (const auto& line : lines) {
    double x = -line.width / 2;
    if (position == StampPosition::TopLeft || position == StampPosition::BottomLeft)
      x = -width / 2;
    if (position == StampPosition::TopRight || position == StampPosition::BottomRight)
      x = width / 2 - line.width;
    result.operators += "1 0 0 1 " + pair(x, y) + " Tm " + line.ops;
    y -= leading;
  }
  result.operators += "ET\n";
  return result;
}

struct Layout {
  StampPosition position;
  double margin_x, margin_y;
  double angle = 0, scale = 1;
  bool tiled = false;
};

Result<void> place(Page& page, const Mark& mark, Layout layout, const SecurityLimits& limits,
                   std::size_t& remaining_ops) {
  const double angle = std::remainder(layout.angle, 360.0);
  const double theta = angle * (std::numbers::pi / 180);
  // Keep right angles exact so a full row of edge-to-edge tiles fits.
  const double a = std::abs(angle) == 90 ? 0 : std::cos(theta) * layout.scale;
  const double b = std::abs(angle) == 180 ? 0 : std::sin(theta) * layout.scale;
  const double w = std::abs(a) * mark.size.w + std::abs(b) * mark.size.h;
  const double h = std::abs(a) * mark.size.h + std::abs(b) * mark.size.w;
  if (!std::isfinite(w) || !positive(h))
    return invalid("Invalid scaled stamp dimensions");
  double x = page.size.w / 2, y = page.size.h / 2;
  const double dx = w + layout.margin_x, dy = h + layout.margin_y;
  std::size_t cols = 1, rows = 1;
  if (layout.tiled) {
    if (!positive(dx) || !positive(dy))
      return invalid("Invalid stamp tile size");
    const double nx = std::max(1., std::floor((page.size.w + layout.margin_x) / dx));
    const double ny = std::max(1., std::floor((page.size.h + layout.margin_y) / dy));
    if (nx * ny > static_cast<double>(limits.max_pattern_tiles) ||
        nx * ny >= static_cast<double>(std::numeric_limits<std::size_t>::max()))
      return too_large();
    cols = static_cast<std::size_t>(nx);
    rows = static_cast<std::size_t>(ny);
    if (cols > limits.max_pattern_tiles / rows)
      return too_large();
    x -= (nx - 1) * dx / 2;
    y -= (ny - 1) * dy / 2;
  } else {
    const auto pos = layout.position;
    if (pos == StampPosition::TopLeft || pos == StampPosition::BottomLeft)
      x = layout.margin_x + w / 2;
    if (pos == StampPosition::TopRight || pos == StampPosition::BottomRight)
      x = page.size.w - layout.margin_x - w / 2;
    if (pos == StampPosition::TopLeft || pos == StampPosition::TopCenter ||
        pos == StampPosition::TopRight)
      y = page.size.h - layout.margin_y - h / 2;
    if (pos == StampPosition::BottomLeft || pos == StampPosition::BottomCenter ||
        pos == StampPosition::BottomRight)
      y = layout.margin_y + h / 2;
  }
  if (mark.op_count + 3 > remaining_ops / rows / cols)
    return too_large();
  remaining_ops -= (mark.op_count + 3) * rows * cols;
  const auto matrix = "q " + pair(a, b) + " " + pair(-b, a) + " ";
  for (std::size_t row = 0; row < rows; ++row) {
    for (std::size_t col = 0; col < cols; ++col) {
      const auto cx = x + static_cast<double>(col) * dx;
      const auto cy = y + static_cast<double>(row) * dy;
      if (!std::isfinite(cx) || !std::isfinite(cy))
        return invalid("Invalid stamp placement");
      page.operators += matrix + pair(cx, cy) + " cm\n" + mark.operators + "Q\n";
      if (page.operators.size() > limits.max_decompressed_bytes)
        return too_large();
    }
  }
  return {};
}

Result<std::string> local_date() {
  const auto now = std::time(nullptr);
  std::tm day{};
#ifdef _WIN32
  if (localtime_s(&day, &now) != 0)
#else
  if (!localtime_r(&now, &day))
#endif
    return invalid("Cannot determine the local date");
  char date[16]{};
  if (!std::strftime(date, sizeof(date), "%Y-%m-%d", &day))
    return invalid("Cannot format the local date");
  return std::string(date);
}

// Substitute exactly once. In particular, braces in a filename are literal.
Result<std::string> expand(std::string_view text, std::string_view page, std::string_view total,
                           std::string_view date, std::string_view filename, std::size_t limit) {
  std::string result;
  while (!text.empty()) {
    std::string_view part;
    if (text.starts_with("{page}")) {
      part = page;
      text.remove_prefix(6);
    } else if (text.starts_with("{total}")) {
      part = total;
      text.remove_prefix(7);
    } else if (text.starts_with("{date}")) {
      part = date;
      text.remove_prefix(6);
    } else if (text.starts_with("{filename}")) {
      part = filename;
      text.remove_prefix(10);
    } else {
      part = text.substr(0, text.find('{', 1));
      text.remove_prefix(part.size());
    }
    if (part.size() > limit - result.size())
      return Error{ErrorCode::StringLimitExceeded, 0, "Expanded stamp exceeds text limit"};
    result += part;
  }
  return result;
}

struct Batch {
  Fonts fonts;
  CosRef image{}, state{};
  Size image_size{};
  std::string date;
};

Result<Batch> prepare(Document& doc, const WatermarkOptions& options, std::size_t, std::size_t) {
  if (options.text.empty() == options.image.empty())
    return invalid("Supply either a text or an image watermark");
  if (!positive(options.scale) || !unit(options.opacity) || !std::isfinite(options.angle) ||
      options.position < StampPosition::TopLeft || options.position > StampPosition::Center ||
      (options.order != StampOrder::Underlay && options.order != StampOrder::Overlay))
    return invalid("Invalid watermark placement or opacity");
  Batch batch;
  if (options.image.empty()) {
    auto fonts = prepare_fonts(doc, options.font, options.text);
    if (!fonts)
      return fonts.error();
    batch.fonts = std::move(fonts.value());
  } else {
    auto image = content::detail::import_page_image(doc, options.image);
    if (!image)
      return image.error();
    auto imported = doc.resolve_object(image.value());
    if (!imported)
      return imported.error();
    const auto& stream = *imported.value().as_stream();
    // PNG data was fully decoded on import. Preserve a JPEG's original
    // bitstream, but first verify its scans and entropy data as well.
    if (stream.dict.get_name("Filter") == "DCTDecode") {
      if (auto decoded = doc.decode_stream(stream); !decoded)
        return decoded.error();
    }
    batch.image = image.value();
    batch.image_size = {static_cast<double>(*stream.dict.get_int("Width")),
                        static_cast<double>(*stream.dict.get_int("Height"))};
  }
  CosDict state;
  state.set("Type", CosObject::make_name("ExtGState"));
  state.set("CA", CosObject::make_real(options.opacity));
  state.set("ca", CosObject::make_real(options.opacity));
  auto ref = detail::allocate(doc, CosObject::make_dict(std::move(state)));
  if (!ref)
    return ref.error();
  batch.state = ref.value();
  return batch;
}

Result<Batch> prepare(Document& doc, const HeaderFooterOptions& options, std::size_t total,
                      std::size_t) {
  Batch batch;
  batch.date = options.date;
  std::string sample;
  for (const auto& slot : options.slots) {
    if (batch.date.empty() && slot.find("{date}") != slot.npos) {
      auto today = local_date();
      if (!today)
        return today.error();
      batch.date = std::move(today.value());
    }
    auto text = expand(slot, "0123456789", std::to_string(total), batch.date, options.filename,
                       doc.limits().max_string_bytes - sample.size());
    if (!text)
      return text.error();
    sample += text.value();
  }
  auto fonts = prepare_fonts(doc, options.font, sample);
  if (!fonts)
    return fonts.error();
  batch.fonts = std::move(fonts.value());
  return batch;
}

Result<Batch> prepare(Document& doc, const BatesOptions& options, std::size_t, std::size_t count) {
  if (options.digits == 0)
    return invalid("Bates numbering requires at least one digit");
  if (count - 1 > std::numeric_limits<std::uint64_t>::max() - options.start_number)
    return invalid("Bates numbering exceeds the maximum number");
  if (options.position != StampPosition::TopLeft && options.position != StampPosition::TopRight &&
      options.position != StampPosition::BottomLeft &&
      options.position != StampPosition::BottomRight)
    return invalid("Choose a corner for Bates numbering");
  const auto last = options.start_number + (count - 1);
  const auto width = std::max<std::size_t>(options.digits, std::to_string(last).size());
  const auto limit = doc.limits().max_string_bytes;
  if (width > limit || options.prefix.size() > limit - width ||
      options.suffix.size() > limit - width - options.prefix.size())
    return too_large();
  Batch batch;
  auto fonts = prepare_fonts(doc, options.font, options.prefix + "0123456789" + options.suffix);
  if (!fonts)
    return fonts.error();
  batch.fonts = std::move(fonts.value());
  return batch;
}

struct Painter {
  const Document& doc;
  const Batch& batch;
  Page& page;
  std::size_t remaining;
  std::vector<std::string> names;

  Result<void> label(std::string_view text, double size, Layout layout) {
    if (text.empty())
      return {};
    auto mark = text_mark(doc.limits(), batch.fonts, names, text, size, layout.position);
    if (!mark)
      return mark.error();
    return place(page, mark.value(), layout, doc.limits(), remaining);
  }

  Result<void> draw(const WatermarkOptions& options, std::size_t, std::size_t, std::size_t) {
    auto state = bind_resource(doc, page, "ExtGState", "VOpacity", CosObject(batch.state));
    if (!state)
      return state.error();
    page.operators += state.value() + " gs\n";
    const Layout layout{options.position, options.margin_x, options.margin_y,
                        options.angle,    options.scale,    options.tiled};
    if (!batch.image.obj_num)
      return label(options.text, options.font_size, layout);
    auto name = bind_resource(doc, page, "XObject", "VImage", CosObject(batch.image));
    if (!name)
      return name.error();
    const auto [w, h] = batch.image_size;
    const Mark mark{{w, h},
                    pair(w, 0) + " " + pair(0, h) + " " + pair(-w / 2, -h / 2) + " cm " +
                        name.value() + " Do\n",
                    2};
    return place(page, mark, layout, doc.limits(), remaining);
  }

  Result<void> draw(const HeaderFooterOptions& options, std::size_t index, std::size_t total,
                    std::size_t) {
    for (std::size_t i = 0; i < options.slots.size(); ++i) {
      auto text = expand(options.slots[i], std::to_string(index + 1), std::to_string(total),
                         batch.date, options.filename, doc.limits().max_string_bytes);
      if (!text)
        return text.error();
      auto status = label(text.value(), options.font_size,
                          {static_cast<StampPosition>(i), options.margin_x, options.margin_y});
      if (!status)
        return status.error();
    }
    return {};
  }

  Result<void> draw(const BatesOptions& options, std::size_t, std::size_t, std::size_t offset) {
    auto number = std::to_string(options.start_number + offset);
    if (number.size() < options.digits)
      number.insert(0, options.digits - number.size(), '0');
    return label(options.prefix + number + options.suffix, options.font_size,
                 {options.position, options.margin_x, options.margin_y});
  }
};

template <typename Options>
Result<void> stamp(Document& doc, const Options& options, StampOrder order) {
  if (!positive(options.font_size) || !std::ranges::all_of(options.color_rgb, unit) ||
      !std::isfinite(options.margin_x) || options.margin_x < 0 ||
      !std::isfinite(options.margin_y) || options.margin_y < 0)
    return invalid("Invalid stamp style or margins");
  auto pages = resolve_pages(doc);
  if (!pages)
    return pages.error();
  const auto total = pages.value().size();
  auto range = parse_page_range(options.page_range.empty() ? "1-z" : options.page_range, total);
  if (!range)
    return range.error();
  auto& indices = range.value();
  std::vector<bool> seen(total);
  std::erase_if(indices, [&](std::size_t index) {
    const bool duplicate = seen[index];
    seen[index] = true;
    return duplicate;
  });
  if (indices.empty())
    return invalid("Stamp page range is empty");

  auto draft = doc;
  auto batch = prepare(draft, options, total, indices.size());
  if (!batch)
    return batch.error();
  // Marked pagination artifacts and transparent graphics require PDF 1.4.
  const auto& header = draft.summary().header;
  if (header.major == 1 && header.minor < 4) {
    auto root = detail::catalog(draft);
    if (!root)
      return root.error();
    auto version = detail::lookup(draft, root.value(), "Version");
    if (!version)
      return version.error();
    if (!version.value().is_name() || version.value().as_name()->value < "1.4") {
      root.value().set("Version", CosObject::make_name("1.4"));
      if (auto status = detail::replace_catalog(draft, std::move(root.value())); !status)
        return status.error();
    }
  }
  Isolation guard;
  for (std::size_t i = 0; i < indices.size(); ++i) {
    const auto index = indices[i];
    auto& page = pages.value()[index];
    auto paint = begin_page(draft, page);
    if (!paint)
      return paint.error();
    // Include page setup, clip, marked content, color, opacity and restoration.
    if (draft.limits().max_content_ops < 11)
      return too_large();
    Painter painter{draft, batch.value(), paint.value(), draft.limits().max_content_ops - 11, {}};
    for (const auto& face : batch.value().fonts.faces) {
      auto name = bind_resource(draft, paint.value(), "Font", "VStamp", face.font_resource);
      if (!name)
        return name.error();
      painter.names.push_back(std::move(name.value()));
    }
    if (!painter.names.empty())
      paint.value().operators += detail::rgb_operands(options.color_rgb) + " rg\n";
    if (auto status = painter.draw(options, index, total, i); !status)
      return status.error();
    auto status = finish_page(draft, page, std::move(paint.value()), order, guard);
    if (!status)
      return status.error();
  }
  doc = std::move(draft);
  return {};
}

}  // namespace

// A signature appearance shares the stamp compositor and font fallback path,
// but owns a private resource dictionary in a Form, never page content.
Result<void> detail::signature_appearance(Document& doc, CosDict& widget, int rotation,
                                          const SignOptions& opts, std::string_view common_name,
                                          std::string_view utc) {
  const auto& seal = *opts.visible;
  const auto [x0, y0, x1, y1] = seal.rect;
  if (!std::ranges::all_of(seal.rect, [](double v) { return std::isfinite(v); }) ||
      !positive(x1 - x0) || !positive(y1 - y0) || !std::ranges::all_of(seal.ink_color, unit) ||
      (!seal.strokes.empty() && !seal.image.empty()))
    return invalid("Invalid signature rectangle, ink or image");
  auto numbers = [](std::array<double, 4> values) {
    CosArray array;
    for (auto v : values) array.elements.push_back(CosObject::make_real(v));
    return CosObject::make_array(std::move(array));
  };
  widget.set("Rect", numbers(seal.rect));
  Page page{{x1 - x0, y1 - y0}, {}, "q\n"};
  auto& ops = page.operators;
  auto& [w, h] = page.size;
  CosDict form;
  form.set("Type", CosObject::make_name("XObject"));
  form.set("Subtype", CosObject::make_name("Form"));
  form.set("BBox", numbers({0, 0, w, h}));
  if (rotation == 90)
    ops += "0 1 -1 0 " + pair(w, 0) + " cm\n";
  else if (rotation == 180)
    ops += "-1 0 0 -1 " + pair(w, h) + " cm\n";
  else if (rotation == 270)
    ops += "0 -1 1 0 " + pair(0, h) + " cm\n";
  else if (rotation != 0)
    return invalid("Invalid page rotation");
  if (rotation == 90 || rotation == 270)
    std::swap(w, h);
  const double pad = std::min(w * .04, h * .11);
  const double inner = h - 2 * pad;
  const auto name =
      seal.show_name
          ? std::string(common_name.empty() ? std::string_view(opts.signer_name) : common_name)
          : std::string{};
  std::string details;
  auto line = [&](std::string_view value) {
    if (value.empty())
      return;
    if (!details.empty())
      details += '\n';
    details += value;
  };
  if (seal.show_date) {
    const std::string t(utc);
    line(t.substr(0, 4) + "-" + t.substr(4, 2) + "-" + t.substr(6, 2) + "  " + t.substr(8, 2) +
         ":" + t.substr(10, 2) + ":" + t.substr(12, 2) + " UTC");
  }
  if (seal.show_reason)
    line(opts.reason);
  if (seal.show_location)
    line(opts.location);
  const bool label = !name.empty() || !details.empty();
  const bool graphic = !seal.image.empty() || !seal.strokes.empty();
  if (!label && !graphic)
    return invalid("Empty signature appearance");
  const auto divider = label ? (seal.image.empty() ? w * .46 : std::min(w * .4, h * 1.25)) : w;
  const auto area = divider - 2 * pad;
  ops += "0.967 0.98 0.991 rg 0 0 " + pair(w, h) + " re f\n";
  ops += "0.08 0.40 0.44 rg 0 0 " + pair(pad * .23, h) + " re f\n";
  if (graphic && label)
    ops += "0.78 0.85 0.89 RG 0.65 w " + pair(divider, pad) + " m " + pair(divider, h - pad) +
           " l S\n";
  if (!seal.image.empty()) {
    auto ref = content::detail::import_page_image(doc, seal.image);
    if (!ref)
      return ref.error();
    auto image = doc.resolve_object(ref.value());
    if (!image || !image.value().is_stream())
      return invalid("Missing seal image");
    const auto& stream = *image.value().as_stream();
    if (stream.dict.get_name("Filter") == "DCTDecode") {
      if (auto decoded = doc.decode_stream(stream); !decoded)
        return decoded.error();
    }
    auto resource = bind_resource(doc, page, "XObject", "Seal", CosObject(ref.value()));
    if (!resource)
      return resource.error();
    const double iw = static_cast<double>(stream.dict.get_int("Width").value_or(0));
    const double ih = static_cast<double>(stream.dict.get_int("Height").value_or(0));
    if (!positive(iw) || !positive(ih))
      return invalid("Invalid seal image size");
    const auto scale = std::min(area / iw, inner / ih);
    ops += "q " + pair(iw * scale, 0) + " " + pair(0, ih * scale) + " " +
           pair((divider - iw * scale) / 2, (h - ih * scale) / 2) + " cm " + resource.value() +
           " Do Q\n";
  }
  std::size_t count = 20;
  if (!seal.strokes.empty()) {
    ops += rgb_operands(seal.ink_color) + " RG 1 J 1 j " +
           format_pdf_real(std::min(area * .014, inner * .027)) + " w\n";
    for (const auto& stroke : seal.strokes) {
      if (stroke.empty())
        return invalid("Empty signature stroke");
      bool first = true;
      for (const auto& [x, y] : stroke) {
        if (!unit(x) || !unit(y))
          return invalid("Signature ink outside pad");
        const auto point = pair(pad + area * x, h - pad - inner * y);
        ops += point + (first ? " m " : " l ");
        if (stroke.size() == 1)
          ops += point + " l ";
        first = false;
        if (++count > doc.limits().max_content_ops ||
            ops.size() > doc.limits().max_decompressed_bytes)
          return too_large();
      }
      ops += "S\n";
      ++count;
    }
  }
  const double left = graphic ? divider + pad : pad;
  const double available = w - pad - left;
  auto draw_text = [&](const std::string& text, bool heading, double top,
                       double height) -> Result<void> {
    if (text.empty())
      return {};
    auto spec = seal.font;
    if (heading && spec.kind == FontKind::Builtin && spec.name == "Helvetica")
      spec.name = "Helvetica-Bold";
    auto fonts = prepare_fonts(doc, spec, text);
    if (!fonts)
      return fonts.error();
    std::vector<std::string> names;
    for (const auto& face : fonts.value().faces) {
      auto key = bind_resource(doc, page, "Font", "Sig", face.font_resource);
      if (!key)
        return key.error();
      names.push_back(std::move(key.value()));
    }
    auto mark = text_mark(doc.limits(), fonts.value(), names, text, 1, StampPosition::TopLeft);
    if (!mark)
      return mark.error();
    const auto [width, depth] = mark.value().size;
    if (!positive(width))
      return invalid("Empty signature text");
    const auto scale = std::min({available / width, height / depth, heading ? h * .204 : h * .134});
    if (!positive(scale))
      return invalid("Invalid signature text scale");
    double y = top - height / 2;
    if (!name.empty() && !details.empty())
      y = heading ? top - height + depth * scale / 2 : top - depth * scale / 2;
    ops += heading ? "q .055 .17 .25 rg " : "q .18 .30 .38 rg ";
    ops += pair(scale, 0) + " " + pair(0, scale) + " " + pair(left + width * scale / 2, y) +
           " cm\n" + mark.value().operators + "Q\n";
    count += mark.value().op_count + 4;
    return {};
  };
  const auto title = name.empty() ? 0 : details.empty() ? inner : inner * .33;
  const auto gap = details.empty() || name.empty() ? 0 : inner * .10;
  if (auto status = draw_text(name, true, h - pad, title); !status)
    return status.error();
  if (auto status = draw_text(details, false, h - pad - title - gap, inner - title - gap); !status)
    return status.error();
  ops += "Q\n";
  if (count > doc.limits().max_content_ops || ops.size() > doc.limits().max_decompressed_bytes)
    return too_large();
  form.set("Resources", CosObject::make_dict(std::move(page.resources)));
  auto data = std::as_bytes(std::span(ops));
  auto ref = store_stream(doc, std::move(form), {data.begin(), data.end()});
  if (!ref)
    return ref.error();
  CosDict ap;
  ap.set("N", CosObject(ref.value()));
  widget.set("AP", CosObject::make_dict(std::move(ap)));
  return {};
}

Result<void> add_watermark(Document& doc, const WatermarkOptions& options) {
  return stamp(doc, options, options.order);
}

Result<void> add_header_footer(Document& doc, const HeaderFooterOptions& options) {
  return stamp(doc, options, StampOrder::Overlay);
}

Result<void> add_bates(Document& doc, const BatesOptions& options) {
  return stamp(doc, options, StampOrder::Overlay);
}

}  // namespace vellum::doc
