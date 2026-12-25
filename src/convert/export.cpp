#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <utility>

#include "../content/heading_levels.hpp"
#include "../content/word_boundary.hpp"
#include "../doc/utf8.hpp"
#include "export_internal.hpp"
#include "vellum/convert/convert.hpp"
#include "vellum/doc/pages.hpp"
#include "vellum/render/rasterizer.hpp"

namespace vellum::convert::detail {

void Markup::operator+=(std::string_view value) {
  if (full_ || value.size() > limit_ - data_.size()) {
    full_ = true;
    return;
  }
  data_ += value;
}

Result<void> Markup::status() const {
  if (full_) {
    return Error{ErrorCode::StringLimitExceeded, 0, "Export exceeds the document byte limit"};
  }
  return {};
}

void Markup::text(std::string_view value, bool office) {
  while (!value.empty() && !full_) {
    // An OOXML reader interprets these literal sequences as escaped UTF-16.
    // Escape just the leading underscore, preserving the user's text.
    if (office && value.size() >= 7 && value.starts_with("_x") && value[6] == '_' &&
        value.substr(2, 4).find_first_not_of("0123456789ABCDEFabcdef") == value.npos) {
      *this += "_x005F_";
      value.remove_prefix(1);
      continue;
    }
    const auto before = value;
    const auto scalar = doc::detail::next_scalar(value);
    const auto cp = scalar ? scalar.value() : 0U;
    if ((cp < 32 && cp != 9 && cp != 10 && cp != 13) || cp == 0xfffe || cp == 0xffff) {
      *this += "\ufffd";
    } else if (cp == '&') {
      *this += "&amp;";
    } else if (cp == '<') {
      *this += "&lt;";
    } else if (cp == '>') {
      *this += "&gt;";
    } else if (cp == '\r') {
      *this += "&#13;";
    } else {
      *this += before.substr(0, before.size() - value.size());
    }
  }
}

void Markup::base64(std::span<const std::byte> bytes) {
  constexpr std::string_view abc =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  const std::size_t groups = bytes.size() / 3 + (bytes.size() % 3 ? 1U : 0U);
  if (full_ || groups > (limit_ - data_.size()) / 4) {
    full_ = true;
    return;
  }
  auto i = data_.size();
  data_.resize(i + groups * 4, '=');
  while (!bytes.empty()) {
    const auto a = std::to_integer<unsigned>(bytes.front());
    const auto b = bytes.size() > 1 ? std::to_integer<unsigned>(bytes[1]) : 0U;
    const auto c = bytes.size() > 2 ? std::to_integer<unsigned>(bytes[2]) : 0U;
    data_[i++] = abc[a >> 2];
    data_[i++] = abc[((a & 3U) << 4) | (b >> 4)];
    if (bytes.size() > 1) {
      data_[i++] = abc[((b & 15U) << 2) | (c >> 6)];
    }
    if (bytes.size() <= 2) {
      break;
    }
    data_[i++] = abc[c & 63U];
    bytes = bytes.subspan(3);
  }
}

namespace {

using namespace content;

class StyledRun {
public:
  explicit StyledRun(const RunWriter& write) : write_(write) {}

  void words(std::span<const TextWord> words, bool leading_space = false) {
    for (const auto& word : words) {
      for (const auto& glyph : word.glyphs) {
        // Keep separating spaces outside emphasis when the style changes.
        if (glyph.is_bold != bold_ || glyph.is_italic != italic_) {
          flush();
          if (leading_space) {
            write_(" ", false, false);
            leading_space = false;
          }
          bold_ = glyph.is_bold;
          italic_ = glyph.is_italic;
        }
        if (leading_space) {
          text_ += ' ';
          leading_space = false;
        }
        text_ += glyph.utf8;
      }
      leading_space = true;
    }
  }

  void flush() {
    if (!text_.empty()) {
      write_(text_, bold_, italic_);
      text_.clear();
    }
  }

private:
  const RunWriter& write_;
  std::string text_;
  bool bold_ = false;
  bool italic_ = false;
};

struct Figure {
  render::DrawImage* image;
  Rect bounds;
};

Result<void> emit_figure(Figure figure, const SecurityLimits& limits, LayoutWriter& writer) {
  const auto box = figure.bounds;
  auto& image = *figure.image;
  auto& matrix = image.transform;
  render::Pixmap pixmap;
  if (matrix.b == 0 && matrix.c == 0 && matrix.a > 0 && matrix.d > 0 &&
      matrix.transform_rect({0, 0, 1, 1}) == box && image.alpha == 1) {
    pixmap = std::move(image.image);
  } else {
    // Retain page orientation and crop. Rasterize this image alone, with
    // transparent margins, at the source resolution (bounded by page limits).
    const auto dx = std::hypot(matrix.a, matrix.b);
    const auto dy = std::hypot(matrix.c, matrix.d);
    if (!(dx > 0 && dy > 0)) {
      return {};
    }
    const auto scale = std::min({image.image.width / dx, image.image.height / dy,
                                 16384 / box.width(), 16384 / box.height()});
    render::DisplayList isolated;
    isolated.width = box.width();
    isolated.height = box.height();
    matrix.e -= box.x0;
    matrix.f -= box.y0;
    isolated.commands.push_back(std::move(image));
    render::RasterOptions opts;
    opts.dpi = 72 * scale;
    opts.background = {0, 0, 0, 0};
    auto rendered = render::rasterize(isolated, opts, limits);
    if (!rendered) {
      return rendered.error();
    }
    pixmap = std::move(rendered).value();
  }
  auto png = render::encode_png(pixmap);
  if (!png) {
    return png.error();
  }
  return writer.figure(png.value(), box);
}

Result<void> write_page(const doc::Document& document, PageLayout& page,
                        render::ResourceCache& cache, LayoutWriter& writer) {
  std::vector<Figure> figures;
  render::DisplayList list;
  if (writer.include_images() || !page.blocks.empty()) {
    render::DisplayListOptions opts;
    opts.use_system_font_fallbacks = false;
    auto built = render::build_display_list(document, page.page_index, opts, &cache);
    if (!built) {
      return built.error();
    }
    list = std::move(built).value();
    if (auto ok = recover_tables(page, list, document.limits()); !ok) {
      return ok;
    }
  }
  content::detail::refine_headings(page);
  if (writer.include_images()) {
    for (std::size_t i = 0; i < std::min(list.first_annotation, list.commands.size()); ++i) {
      auto* image = std::get_if<render::DrawImage>(&list.commands[i]);
      if (!image || image->alpha <= 0) {
        continue;
      }
      auto box = image->transform.transform_rect({0, 0, 1, 1});
      box = {std::max(0., box.x0), std::max(0., box.y0), std::min(list.width, box.x1),
             std::min(list.height, box.y1)};
      if (!box.empty()) {
        figures.push_back({image, box});
      }
    }
    std::ranges::stable_sort(figures, {},
                             [](const Figure& f) { return std::pair{f.bounds.y0, f.bounds.x0}; });
  }
  writer.begin_page(page.page_index);
  auto next = figures.begin();
  for (const auto& text : page.blocks) {
    while (next != figures.end() && next->bounds.y0 < text.bbox.y0) {
      if (auto ok = emit_figure(*next++, document.limits(), writer); !ok) {
        return ok;
      }
    }
    if (auto ok = writer.block(text); !ok) {
      return ok;
    }
  }
  for (; next != figures.end(); ++next) {
    if (auto ok = emit_figure(*next, document.limits(), writer); !ok) {
      return ok;
    }
  }
  return writer.end_page();
}

}  // namespace

void write_runs(std::span<const content::TextLine> lines, const RunWriter& write) {
  StyledRun run(write);
  for (std::size_t i = 0; i < lines.size(); ++i) {
    run.words(lines[i].words,
              i && !content::detail::adjacent_cjk(lines[i - 1].text, lines[i].text));
  }
  run.flush();
}

void write_cell(const content::TextLine& line, const content::TextTableCell& cell,
                const RunWriter& write) {
  StyledRun run(write);
  run.words(std::span(line.words).subspan(cell.first_word, cell.word_count));
  run.flush();
}

Result<void> write_pages(const doc::Document& document, LayoutWriter& writer) {
  const auto count = doc::page_count(document);
  if (!count) {
    return count.error();
  }
  render::ResourceCache cache(document);
  auto glyphs = document.limits().max_object_count;
  for (std::size_t index = 0; index < count.value(); ++index) {
    auto text =
        content::TextExtractor{}.extract_page(document, index, {}, &cache.font_cache(document));
    if (!text) {
      return text.error();
    }
    if (text.value().glyphs.size() > glyphs) {
      return Error{ErrorCode::ContainerLimitExceeded, index, "Too many glyphs to export"};
    }
    glyphs -= text.value().glyphs.size();
    auto page = content::analyze_layout(text.value());
    if (auto ok = write_page(document, page, cache, writer); !ok) {
      return ok;
    }
  }
  return {};
}

}  // namespace vellum::convert::detail

namespace vellum::convert {
namespace {

class HtmlWriter final : public detail::LayoutWriter {
public:
  explicit HtmlWriter(std::size_t limit) : out_(limit) {
    out_ += R"(<!doctype html>
<html><head><meta charset="utf-8"><meta name="viewport" content="width=device-width, initial-scale=1">
<title>PDF</title>
<style>
body{max-width:52rem;margin:auto;padding:0 5vw;color:#182330;background:white;
font:1rem/1.6 system-ui,sans-serif;overflow-wrap:anywhere}
section{padding:1.5rem 0}section+section{border-top:1px solid #aaa;break-before:page}
h1,h2,h3,h4,h5,h6{line-height:1.25;break-after:avoid}
figure{margin:1rem auto}img{display:block;max-width:100%;height:auto;margin:auto}
table{border-collapse:collapse;width:100%;text-align:start}
th,td{padding:.4rem .7rem;border:1px solid #becad5;text-align:start}
th{background:#edf3f7}div{overflow:auto}
</style></head><body>
)";
  }

  void begin_page(std::size_t index) override {
    out_ += "<section id=\"page-" + std::to_string(index + 1) + "\">\n";
  }

  Result<void> block(const content::TextBlock& text) override {
    const auto run = [&](std::string_view value, bool bold, bool italic) {
      if (bold) {
        out_ += "<strong>";
      }
      if (italic) {
        out_ += "<em>";
      }
      out_.text(value);
      if (italic) {
        out_ += "</em>";
      }
      if (bold) {
        out_ += "</strong>";
      }
    };
    if (text.table) {
      out_ += "<div><table>\n";
      for (std::size_t r = 0; r < text.table->rows.size(); ++r) {
        out_ += "<tr>";
        for (const auto& cell : text.table->rows[r]) {
          out_ += r ? "<td>" : "<th scope=\"col\">";
          detail::write_cell(text.lines[r], cell, run);
          out_ += r ? "</td>" : "</th>";
        }
        out_ += "</tr>\n";
      }
      out_ += "</table></div>\n";
    } else {
      const std::string tag =
          text.kind == content::BlockKind::Heading ? "h" + std::to_string(text.heading_level) : "p";
      out_ += "<" + tag + ">";
      detail::write_runs(text.lines, run);
      out_ += "</" + tag + ">\n";
    }
    return out_.status();
  }

  Result<void> figure(std::span<const std::byte> png, content::Rect) override {
    out_ += "<figure><img alt=\"\" src=\"data:image/png;base64,";
    out_.base64(png);
    out_ += "\"></figure>\n";
    return out_.status();
  }

  Result<void> end_page() override {
    out_ += "</section>\n";
    return out_.status();
  }

  Result<std::string> finish() && {
    out_ += "</body></html>\n";
    if (auto ok = out_.status(); !ok) {
      return ok.error();
    }
    return std::move(out_).take();
  }

private:
  detail::Markup out_;
};

}  // namespace

Result<std::string> export_pdf_to_html(const doc::Document& document) {
  HtmlWriter writer(document.limits().max_decompressed_bytes);
  if (auto ok = detail::write_pages(document, writer); !ok) {
    return ok.error();
  }
  return std::move(writer).finish();
}

}  // namespace vellum::convert
