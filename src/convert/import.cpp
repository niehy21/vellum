#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <set>
#include <utility>

#include "../content/image_import.hpp"
#include "../content/word_boundary.hpp"
#include "../doc/doc_util.hpp"
#include "../doc/truetype_subset.hpp"
#include "../doc/utf8.hpp"
#include "import_markup.hpp"
#include "vellum/convert/convert.hpp"
#include "vellum/cos/serializer.hpp"
#include "vellum/doc/pages.hpp"

namespace vellum::convert {
namespace {

using cos::CosArray;
using cos::CosDict;
using cos::CosObject;
using cos::CosRef;
using detail::Block;
using detail::Cell;
using detail::Kind;
using detail::Run;
using doc::detail::allocate;

bool valid_page(double width, double height, double margin) {
  return std::isfinite(width) && std::isfinite(height) && std::isfinite(margin) && margin >= 0 &&
         width > margin * 2 && height > margin * 2 && width <= 14400 && height <= 14400;
}

Error invalid_page() {
  return {ErrorCode::SyntaxError, 0, "Invalid page dimensions, margins or font size"};
}

std::string num(double value) {
  return cos::format_pdf_real(std::round(1000 * value) / 1000);
}

CosObject box(double x0, double y0, double x1, double y1) {
  return CosObject::make_array({{CosObject::make_real(x0), CosObject::make_real(y0),
                                 CosObject::make_real(x1), CosObject::make_real(y1)}});
}

// Assemble independent leaves before balancing the page tree once. This also
// avoids copying a growing document for every image, page or link annotation.
struct Pages {
  doc::Document pdf;
  std::vector<CosRef> leaves;
  std::string stream;
  CosArray links;

  explicit Pages(const SecurityLimits& limits)
      : pdf(doc::Document::create_empty({ParseMode::Strict, limits})) {}

  Result<void> append(double width, double height, CosObject resources) {
    if (leaves.size() >= pdf.limits().max_container_elements ||
        stream.size() > pdf.limits().max_decompressed_bytes)
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Generated page content exceeds limit"};
    const auto data = std::as_bytes(std::span(stream));
    auto contents = doc::detail::store_stream(pdf, {}, {data.begin(), data.end()});
    if (!contents)
      return contents.error();
    stream.clear();
    CosDict page;
    page.set("Type", CosObject::make_name("Page"));
    page.set("MediaBox", box(0, 0, width, height));
    page.set("Resources", std::move(resources));
    page.set("Contents", CosObject(contents.value()));
    if (!links.elements.empty()) {
      page.set("Annots", CosObject::make_array(std::move(links)));
      links = {};
    }
    auto ref = allocate(pdf, CosObject::make_dict(std::move(page)));
    if (!ref)
      return ref.error();
    leaves.push_back(ref.value());
    return {};
  }

  Result<doc::Document> finish() {
    if (auto result = doc::rebuild_page_tree(pdf, leaves); !result)
      return result.error();
    return std::move(pdf);
  }
};

struct Face {
  doc::EmbeddedFont font;
  std::string key;
  bool shear;
};

// Separate East Asian scalars so they prefer a CJK family, including when a
// non-CJK font happens to contain some punctuation or a few ideographs.
constexpr unsigned east_asian = 8;
#ifdef _WIN32
constexpr auto monospace = "Consolas";
#elif defined(__APPLE__)
constexpr auto monospace = "Menlo";
#else
constexpr auto monospace = "DejaVu Sans Mono";
#endif

unsigned group(const Run& run, std::string_view scalar) {
  return run.style | (content::detail::cjk(scalar, false) ? east_asian : 0U);
}

struct Fonts {
  using Lookup = std::map<std::uint32_t, std::size_t>;
  std::array<Lookup, 16> maps;
  std::vector<Face> faces;
  CosObject resources;

  Result<void> load(doc::Document& pdf, const std::vector<Block>& blocks) {
    std::array<std::set<std::uint32_t>, 16> required;
    for (const auto& block : blocks) {
      for (const auto& cell : block.cells) {
        for (const auto& run : cell) {
          std::string_view text(run.text);
          while (!text.empty()) {
            const auto index = group(run, text);
            auto scalar = doc::detail::next_scalar(text);
            if (!scalar)
              return scalar.error();
            if (scalar.value() != '\n')
              required[index].insert(scalar.value());
          }
        }
      }
    }
    CosDict fonts;
    for (unsigned i = 0; i < required.size(); ++i) {
      if (required[i].empty())
        continue;
      const bool cjk = (i & east_asian) != 0;
      std::string name = cjk ? "Microsoft YaHei" : (i & detail::Code) ? monospace : "Arial";
      if (i & detail::Bold)
        name += " Bold";
      if (i & detail::Italic)
        name += " Italic";
      auto subset = doc::detail::embed_system_fonts(pdf, name, required[i], cjk);
      if (!subset)
        return subset.error();
      for (auto& font : subset.value()) {
        for (const auto& [ch, code] : font.unicode_to_code) {
          maps[i].emplace(ch, faces.size());
          required[i].erase(ch);
        }
        auto key = "F" + std::to_string(faces.size());
        fonts.set(key, font.font_resource);
        // Most CJK families only ship upright faces.
        const bool shear = (i & detail::Italic) &&
                           font.pdf_base_font.find("Italic") == std::string::npos &&
                           font.pdf_base_font.find("Oblique") == std::string::npos;
        faces.push_back({std::move(font), std::move(key), shear});
      }
      if (!required[i].empty()) {
        std::string ch;
        doc::detail::append_utf8(ch, *required[i].begin());
        return Error{ErrorCode::NotFound, 0, "Install an embeddable font covering character " + ch};
      }
    }
    CosDict res;
    if (!fonts.entries.empty())
      res.set("Font", CosObject::make_dict(std::move(fonts)));
    resources = CosObject::make_dict(std::move(res));
    return {};
  }
};

struct Piece {
  const Face* face;
  const Run* run;
  std::string_view text;
  double width;
};

struct Line {
  std::vector<Piece> pieces;
  double width = 0;

  void append(Piece piece) {
    width += piece.width;
    if (!pieces.empty()) {
      auto& last = pieces.back();
      if (last.face == piece.face && last.run == piece.run &&
          last.text.data() + last.text.size() == piece.text.data()) {
        last.text = {last.text.data(), last.text.size() + piece.text.size()};
        last.width += piece.width;
        return;
      }
    }
    pieces.push_back(piece);
  }
};

// Keep pieces as views into the original UTF-8 runs. Wrap Latin words at
// spaces, CJK at character boundaries, and split oversized tokens by scalar.
using Lines = std::vector<Line>;

Result<Lines> wrap(const Cell& cell, const Fonts& fonts, double size, double width, bool literal,
                   std::size_t limit, double hanging = 0) {
  Lines lines(1);
  Line word;
  Line spaces;
  auto flush = [&] {
    if (word.pieces.empty())
      return;
    if (!lines.back().pieces.empty() && lines.back().width + spaces.width + word.width >
                                            width + (lines.size() == 1 ? hanging : 0)) {
      lines.emplace_back();
      spaces.pieces.clear();
      spaces.width = 0;
    }
    for (const auto& p : spaces.pieces) lines.back().append(p);
    for (const auto& p : word.pieces) lines.back().append(p);
    word.pieces.clear();
    word.width = 0;
    spaces.pieces.clear();
    spaces.width = 0;
  };
  for (const auto& run : cell) {
    std::string_view text(run.text);
    while (!text.empty()) {
      if (lines.size() > limit)
        return Error{ErrorCode::ContainerLimitExceeded, 0, "Too many lines of text"};
      const auto before = text;
      const auto cp = doc::detail::next_scalar(text).value();  // validated during font collection
      if (cp == '\n') {
        flush();
        spaces = {};
        lines.emplace_back();
        continue;
      }
      const auto scalar = before.substr(0, before.size() - text.size());
      const auto index = group(run, scalar);
      const auto& face = fonts.faces[fonts.maps[index].at(cp)];
      const auto advance = face.font.width_em(scalar) * size;
      if (advance > width)
        return invalid_page();
      const Piece glyph{&face, &run, scalar, advance};
      if (cp == ' ' && !literal) {
        flush();
        if (!lines.back().pieces.empty())
          spaces.append(glyph);
        continue;
      }
      const bool single = literal || (index & east_asian);
      if (single || word.width + advance > width)
        flush();
      word.append(glyph);
      if (single || cp == '-')
        flush();
    }
  }
  flush();
  return lines;
}

std::string rectangle(double x, double y, double width, double height) {
  return num(x) + " " + num(y) + " " + num(width) + " " + num(height) + " re ";
}

class Typesetter {
public:
  explicit Typesetter(const TextOptions& settings)
      : opt(settings),
        pages(opt.limits),
        y(opt.page_height - opt.margin),
        width(opt.page_width - 2 * opt.margin),
        height(opt.page_height - 2 * opt.margin),
        em(opt.font_size),
        budget(opt.limits.max_decompressed_bytes) {}

  Result<doc::Document> compose(std::span<const Block> blocks) {
    while (!blocks.empty()) {
      const auto& block = blocks.front();
      std::size_t count = 1;
      if (block.kind == Kind::Row) {
        while (count < blocks.size() && blocks[count].kind == Kind::Row &&
               !blocks[count].table_start)
          ++count;
        if (auto status = table(blocks.first(count)); !status)
          return status.error();
      } else if (block.kind == Kind::Rule) {
        if (auto status = reserve(em); !status)
          return status.error();
        pages.stream +=
            "0.66 0.74 0.79 rg " + rectangle(opt.margin, y - em * .35, width, 0.75) + "f\n";
        y -= em;
      } else if (auto status = paragraph(block); !status)
        return status.error();
      blocks = blocks.subspan(count);
    }
    if (pages.stream.empty() && pages.leaves.empty())
      return Error{ErrorCode::SyntaxError, 0, "Markup has no printable content"};
    if (!pages.stream.empty()) {
      if (auto status = page(); !status)
        return status.error();
    }
    return pages.finish();
  }

  const TextOptions& opt;
  Pages pages;
  Fonts fonts;

private:
  double y;
  const double width, height, em;
  std::size_t budget;

  Result<void> page() {
    y = opt.page_height - opt.margin;
    return pages.append(opt.page_width, opt.page_height, fonts.resources);
  }

  Result<void> reserve(double amount) {
    if (amount > height)
      return invalid_page();
    if (y - amount < opt.margin) {
      if (!pages.stream.empty())
        return page();
      y = opt.page_height - opt.margin;
    }
    return {};
  }

  Result<void> link(const std::string& target, double x, double base, double span, double size) {
    if (pages.links.elements.size() >= opt.limits.max_container_elements ||
        target.size() > budget || target.size() > opt.limits.max_string_bytes)
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Hyperlink budget exceeded"};
    budget -= target.size();
    CosDict action;
    action.set("S", CosObject::make_name("URI"));
    action.set("URI", CosObject::make_string(target));
    CosDict annot;
    annot.set("Type", CosObject::make_name("Annot"));
    annot.set("Subtype", CosObject::make_name("Link"));
    annot.set("F", CosObject::make_int(4));
    annot.set("Rect", box(x, base - 0.25 * size, x + span, base + size));
    annot.set("Border", CosObject::make_array({{CosObject::make_int(0), CosObject::make_int(0),
                                                CosObject::make_int(0)}}));
    annot.set("A", CosObject::make_dict(std::move(action)));
    auto ref = allocate(pages.pdf, CosObject::make_dict(std::move(annot)));
    if (!ref)
      return ref.error();
    pages.links.elements.emplace_back(ref.value());
    return {};
  }

  Result<void> paint(const Line& line, double x, double baseline, double size,
                     bool heading = false) {
    auto& content = pages.stream;
    const auto offset = content.size();
    double left = x;
    for (std::size_t i = 0; i < line.pieces.size(); ++i) {
      const auto& piece = line.pieces[i];
      const auto& uri = piece.run->uri;
      if (uri && (i == 0 || uri != line.pieces[i - 1].run->uri))
        left = x;
      const auto& face = *piece.face;
      const auto text = cos::serialize_string({face.font.encode_utf8(piece.text), true});
      content += uri ? "0.0 0.37 0.59 rg " : heading ? "0.06 0.17 0.27 rg " : "0.12 0.18 0.24 rg ";
      content += "BT /" + face.key + " " + num(size) + " Tf 1 0 " + (face.shear ? "0.19" : "0") +
                 " 1 " + num(x) + " " + num(baseline) + " Tm " + text + " Tj ET\n";
      x += piece.width;
      if (uri && (i + 1 == line.pieces.size() || uri != line.pieces[i + 1].run->uri)) {
        if (auto result = link(*uri, left, baseline, x - left, size); !result)
          return result.error();
        content += rectangle(left, baseline - .14 * size, x - left, .055 * size) + "f\n";
      }
    }
    const auto bytes = content.size() - offset;
    if (bytes > budget || content.size() > opt.limits.max_decompressed_bytes)
      return Error{ErrorCode::ContainerLimitExceeded, 0, "Generated text exceeds byte limit"};
    budget -= bytes;
    return {};
  }

  Result<void> code_block(std::span<const Line> lines, double size, double leading) {
    // Paint a single background per page fragment. Adjacent antialiased
    // rectangles leave distracting hairlines at fractional device scales.
    const double inset = .48 * em;
    if (2 * inset + leading > height)
      return invalid_page();
    const auto total = static_cast<double>(lines.size()) * leading + 2 * inset;
    if (auto status = reserve(std::min(total, height)); !status)
      return status.error();
    while (!lines.empty()) {
      if (auto status = reserve(leading + 2 * inset); !status)
        return status.error();
      const auto capacity = std::max(1., std::floor((y - opt.margin - 2 * inset) / leading));
      const auto count = std::min(lines.size(), static_cast<std::size_t>(capacity));
      const auto h = leading * static_cast<double>(count) + 2 * inset;
      pages.stream += "0.94 0.96 0.98 rg " + rectangle(opt.margin, y - h, width, h) +
                      "f 0.04 0.47 0.52 rg " + rectangle(opt.margin, y - h, .24 * em, h) + "f\n";
      double base = y - inset - 1.09 * size;
      for (const auto& line : lines.first(count)) {
        if (auto status = paint(line, opt.margin + em, base, size); !status)
          return status.error();
        base -= leading;
      }
      y -= h;
      lines = lines.subspan(count);
    }
    y -= em * .78;
    return {};
  }

  Result<void> paragraph(const Block& block) {
    const bool heading = block.kind == Kind::Heading;
    const bool code = block.kind == Kind::Pre;
    const bool list = block.kind == Kind::ListItem;
    constexpr double scales[]{1, 2.25, 1.85, 1.60, 1.43, 1.31, 1.21};
    const auto size = em * (heading ? scales[block.level] : code ? .94 : 1);
    const auto leading = size * (heading ? 1.35 : 1.5);
    const double pad = code ? em : 0;
    const double indent = list ? std::min((.45 + 1.5 * block.level) * em, width * .35) : 0;
    const double hanging = list ? std::min(1.6 * em, width * .2) : 0;
    const auto lines = wrap(block.cells.front(), fonts, size, width - 2 * pad - indent - hanging,
                            code, opt.limits.max_container_elements, hanging);
    if (!lines)
      return lines.error();
    if (code)
      return code_block(lines.value(), size, leading);
    if (heading) {
      if (!pages.stream.empty())
        y -= em * .55;
      if (auto status = reserve(
              std::min(height, leading * static_cast<double>(lines.value().size()) + 1.5 * em));
          !status)
        return status.error();
    }
    bool first = true;
    for (const auto& line : lines.value()) {
      if (auto status = reserve(leading); !status)
        return status.error();
      const auto x = opt.margin + indent + (first ? 0 : hanging);
      const auto baseline = y - (leading - size) * .5 - .84 * size;
      if (auto status = paint(line, x, baseline, size, heading); !status)
        return status.error();
      y -= leading;
      first = false;
    }
    y -= em * (list ? .2 : heading ? .62 : .78);
    return {};
  }

  Result<void> table(std::span<const Block> rows) {
    std::size_t count = 0;
    for (const auto& row : rows) count = std::max(count, row.cells.size());
    if (!count)
      return {};
    const auto col_width = width / static_cast<double>(count);
    const auto size = std::min(em, col_width / 3.5);
    if (size < std::min(6., em))
      return Error{ErrorCode::SyntaxError, 0, "Too many table columns for page width"};
    // Let small tables keep compact columns, leaving room for a wider final
    // column. The 1.5 em inter-cell gap also disambiguates adjacent words.
    const auto pad = .75 * size;
    const auto leading = 1.42 * size;
    const auto inset = .36 * size;
    const double pitch = std::min(col_width, 14. * size);
    const auto last = width - pitch * static_cast<double>(count - 1);
    const auto col = [&](std::size_t i) { return i + 1 == count ? last : pitch; };
    if (height < leading + inset * 2)
      return invalid_page();
    for (std::size_t r = 0; r < rows.size(); ++r) {
      const auto& row = rows[r];
      std::vector<Lines> columns;
      std::size_t nlines = 1;
      for (std::size_t i = 0; i < row.cells.size(); ++i) {
        auto cell = wrap(row.cells[i], fonts, size, col(i) - 2 * pad, false,
                         opt.limits.max_container_elements);
        if (!cell)
          return cell.error();
        nlines = std::max(nlines, cell.value().size());
        columns.push_back(std::move(cell.value()));
      }
      // Keep a row together when possible, split exceptionally tall rows
      // across pages on line boundaries, including empty cells.
      const double total = static_cast<double>(nlines) * leading + 2 * inset;
      const auto extra = row.header && r + 1 < rows.size() ? leading + 2 * inset : 0;
      if (auto status = reserve(std::min(height, total + extra)); !status)
        return status.error();
      std::size_t line = 0;
      while (line < nlines) {
        if (auto status = reserve(leading + 2 * inset); !status)
          return status.error();
        const auto capacity = std::max(1., std::floor((y - opt.margin - 2 * inset) / leading));
        const auto batch = std::min(nlines - line, static_cast<std::size_t>(capacity));
        const double h = static_cast<double>(batch) * leading + 2 * inset;
        const double top = y;
        y -= h;
        if (row.header || r % 2 == 0) {
          pages.stream += row.header ? "0.84 0.92 0.94 rg " : "0.96 0.97 0.98 rg ";
          pages.stream += rectangle(opt.margin, y, width, h) + "f\n";
        }
        pages.stream += "0.7 0.78 0.82 RG 0.45 w " + rectangle(opt.margin, y, width, h);
        for (std::size_t i = 1; i < count; ++i) {
          const auto x = num(opt.margin + pitch * static_cast<double>(i));
          pages.stream += x + " " + num(y) + " m " + x + " " + num(top) + " l ";
        }
        pages.stream += "S\n";
        for (std::size_t i = 0; i < columns.size(); ++i) {
          const double x = opt.margin + pitch * static_cast<double>(i) + pad;
          for (std::size_t j = 0; j < batch && j + line < columns[i].size(); ++j) {
            const double base = top - inset - static_cast<double>(j) * leading - 1.05 * size;
            if (auto status = paint(columns[i][j + line], x, base, size); !status)
              return status.error();
          }
        }
        line += batch;
      }
    }
    y -= .82 * em;
    return {};
  }
};

Result<doc::Document> text_to_pdf(std::string_view input, bool html, const TextOptions& opt) {
  if (!valid_page(opt.page_width, opt.page_height, opt.margin) || !std::isfinite(opt.font_size) ||
      opt.font_size < 1 || opt.font_size > opt.page_width - opt.margin * 2)
    return invalid_page();
  auto parsed = detail::parse_markup(input, html, opt.limits);
  if (!parsed)
    return parsed.error();
  Typesetter layout(opt);
  if (auto status = layout.fonts.load(layout.pages.pdf, parsed.value()); !status)
    return status.error();
  return layout.compose(parsed.value());
}

}  // namespace

Result<doc::Document> images_to_pdf(std::span<const std::vector<std::byte>> images,
                                    const ImageOptions& options) {
  if (images.empty())
    return Error{ErrorCode::SyntaxError, 0, "At least one image is required"};
  if (options.fit_to_page && !valid_page(options.page_width, options.page_height, options.margin))
    return invalid_page();
  Pages pages(options.limits);
  // The 16-bit PNG importer may need to raise /Version in the catalog.
  CosDict catalog;
  catalog.set("Type", CosObject::make_name("Catalog"));
  if (auto status = doc::detail::replace_catalog(pages.pdf, std::move(catalog)); !status)
    return status.error();
  for (const auto& image : images) {
    const auto dimensions = content::detail::page_image_size(image, options.limits);
    if (!dimensions)
      return dimensions.error();
    const double w = dimensions.value().first, h = dimensions.value().second;
    const double width = options.fit_to_page ? options.page_width : w;
    const double height = options.fit_to_page ? options.page_height : h;
    if (!valid_page(width, height, 0))
      return invalid_page();
    const double scale = options.fit_to_page ? std::min((width - 2 * options.margin) / w,
                                                        (height - 2 * options.margin) / h)
                                             : 1;
    auto ref = content::detail::import_page_image(pages.pdf, image);
    if (!ref)
      return ref.error();
    CosDict xobjects, resources;
    xobjects.set("Im0", CosObject(ref.value()));
    resources.set("XObject", CosObject::make_dict(std::move(xobjects)));
    pages.stream = "q " + num(w * scale) + " 0 0 " + num(h * scale) + " " +
                   num((width - w * scale) / 2) + " " + num((height - h * scale) / 2) +
                   " cm /Im0 Do Q\n";
    if (auto status = pages.append(width, height, CosObject::make_dict(std::move(resources)));
        !status)
      return status.error();
  }
  return pages.finish();
}

Result<doc::Document> markdown_to_pdf(std::string_view markdown, const TextOptions& options) {
  return text_to_pdf(markdown, false, options);
}

Result<doc::Document> html_to_pdf(std::string_view html, const TextOptions& options) {
  return text_to_pdf(html, true, options);
}

}  // namespace vellum::convert
