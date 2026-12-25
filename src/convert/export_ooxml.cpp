#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <map>
#include <optional>
#include <utility>

#include "../doc/utf8.hpp"
#include "export_internal.hpp"
#include "vellum/convert/convert.hpp"
#include "zip_writer.hpp"

namespace vellum::convert {
namespace {

using Bytes = std::vector<std::byte>;
using detail::Markup;
using detail::ZipWriter;

constexpr std::string_view xml = R"(<?xml version="1.0" encoding="UTF-8" standalone="yes"?>)";
constexpr std::string_view relationships =
    R"(<Relationships xmlns="http://schemas.openxmlformats.org/package/2006/relationships">)";

void relationship(Markup& rels, std::string_view id, std::string_view type,
                  std::string_view target) {
  rels += R"(<Relationship Id=")";
  rels += id;
  rels += R"(" Type="http://schemas.openxmlformats.org/officeDocument/2006/relationships/)";
  rels += type;
  rels += R"(" Target=")";
  rels += target;
  rels += R"("/>)";
}

// Only fixed part names and generated identifiers enter attributes. Content
// derived from PDF text is always escaped separately as element text.
class Package {
public:
  Package(std::size_t budget, std::string folder, std::string main, std::string kind)
      : budget_(budget),
        folder_(std::move(folder)),
        main_(std::move(main)),
        kind_(std::move(kind)),
        zip_(budget),
        types_(budget),
        rels_(budget) {
    types_ += xml;
    types_ +=
        R"(<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types">)"
        R"(<Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/>)"
        R"(<Default Extension="xml" ContentType="application/xml"/>)";
    if (folder_ == "word/") {
      types_ += R"(<Default Extension="png" ContentType="image/png"/>)";
    }
    rels_ += xml;
    rels_ += relationships;
    Markup top(budget_);
    top += xml;
    top += relationships;
    relationship(top, "rId1", "officeDocument", folder_ + main_);
    top += "</Relationships>";
    add_xml("_rels/.rels", top);
  }

  void add_part(std::string_view id, std::string_view type, std::string_view target,
                const Markup& data) {
    relationship(rels_, id, type, target);
    const auto path = folder_ + std::string(target);
    content_type(path, type);
    add_xml(path, data);
  }

  Result<void> image(std::string_view id, std::string_view path, std::span<const std::byte> png) {
    relationship(rels_, id, "image", path);
    return zip_.add(folder_ + std::string(path), png, ZipWriter::Method::Store);
  }

  Result<void> status() const {
    if (error_) {
      return *error_;
    }
    if (auto ok = types_.status(); !ok) {
      return ok;
    }
    return rels_.status();
  }

  Result<Bytes> finish(const Markup& document) && {
    content_type(folder_ + main_, folder_ == "word/" ? "document.main" : "sheet.main");
    types_ += "</Types>";
    rels_ += "</Relationships>";
    add_xml("[Content_Types].xml", types_);
    add_xml(folder_ + "_rels/" + main_ + ".rels", rels_);
    add_xml(folder_ + main_, document);
    if (auto ok = status(); !ok) {
      return ok.error();
    }
    return std::move(zip_).finish();
  }

private:
  void content_type(std::string_view path, std::string_view type) {
    types_ += R"(<Override PartName="/)";
    types_ += path;
    types_ += R"(" ContentType="application/vnd.openxmlformats-officedocument.)";
    types_ += kind_;
    types_ += ".";
    types_ += type;
    types_ += R"(+xml"/>)";
  }

  void add_xml(const std::string& path, const Markup& data) {
    if (error_) {
      return;
    }
    if (auto ok = data.status(); !ok) {
      error_ = ok.error();
    } else if (auto result = zip_.add(path, data.str()); !result) {
      error_ = result.error();
    }
  }

  std::size_t budget_;
  std::string folder_, main_, kind_;
  ZipWriter zip_;
  Markup types_, rels_;
  std::optional<Error> error_;
};

Markup word_styles(std::size_t limit) {
  Markup styles(limit);
  styles += xml;
  styles += R"(<w:styles xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main">)"
            R"(<w:style w:type="paragraph" w:default="1" w:styleId="Normal">)"
            R"(<w:name w:val="Normal"/><w:qFormat/><w:pPr><w:spacing w:after="120"/></w:pPr>)"
            R"(<w:rPr><w:sz w:val="22"/></w:rPr></w:style>)";
  constexpr int half_points[]{40, 34, 30, 28, 26, 24};
  for (int level = 1; level <= 6; ++level) {
    const auto n = std::to_string(level);
    styles += "<w:style w:type=\"paragraph\" w:styleId=\"Heading" + n + "\">";
    styles += "<w:name w:val=\"heading " + n + "\"/>";
    styles += R"(<w:basedOn w:val="Normal"/><w:next w:val="Normal"/><w:qFormat/>)"
              R"(<w:pPr><w:keepNext/><w:spacing w:before="240" w:after="120"/>)";
    styles += "<w:outlineLvl w:val=\"" + std::to_string(level - 1) + "\"/></w:pPr>";
    styles += "<w:rPr><w:b/><w:sz w:val=\"" + std::to_string(half_points[level - 1]) + "\"/>";
    styles += "</w:rPr></w:style>";
  }
  styles += "</w:styles>";
  return styles;
}

class WordWriter final : public detail::LayoutWriter {
public:
  explicit WordWriter(std::size_t limit)
      : package_(limit, "word/", "document.xml", "wordprocessingml"), out_(limit) {
    package_.add_part("rStyles", "styles", "styles.xml", word_styles(limit));
    out_ += xml;
    out_ += R"(<w:document xmlns:w="http://schemas.openxmlformats.org/wordprocessingml/2006/main"
      xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships"
      xmlns:wp="http://schemas.openxmlformats.org/drawingml/2006/wordprocessingDrawing"
      xmlns:a="http://schemas.openxmlformats.org/drawingml/2006/main"
      xmlns:pic="http://schemas.openxmlformats.org/drawingml/2006/picture"><w:body>)";
  }

  void begin_page(std::size_t index) override {
    if (index) {
      out_ += R"(<w:p><w:r><w:br w:type="page"/></w:r></w:p>)";
    }
  }

  Result<void> block(const content::TextBlock& text) override {
    const auto run = [&](std::string_view value, bool bold, bool italic) {
      out_ += "<w:r>";
      if (bold || italic) {
        out_ += "<w:rPr>";
        if (bold) {
          out_ += "<w:b/>";
        }
        if (italic) {
          out_ += "<w:i/>";
        }
        out_ += "</w:rPr>";
      }
      out_ += R"(<w:t xml:space="preserve">)";
      out_.text(value, true);
      out_ += "</w:t></w:r>";
    };
    if (text.table) {
      // Word supports 63 columns per table. Split exceptionally broad grids
      // into consecutive bands, preserving every column and row.
      const auto columns = text.table->rows.front().size();
      for (std::size_t start = 0; start < columns; start += 63) {
        table(text, start, std::min<std::size_t>(columns - start, 63), run);
        out_ += "<w:p/>";
      }
    } else {
      out_ += "<w:p>";
      if (text.kind == content::BlockKind::Heading) {
        out_ += "<w:pPr><w:pStyle w:val=\"Heading" + std::to_string(text.heading_level) +
                "\"/></w:pPr>";
      }
      detail::write_runs(text.lines, run);
      out_ += "</w:p>";
    }
    return out_.status();
  }

  Result<void> figure(std::span<const std::byte> png, content::Rect box) override {
    const auto n = std::to_string(++images_);
    const auto id = "rImage" + n;
    const auto file = "image" + n + ".png";
    if (auto ok = package_.image(id, "media/" + file, png); !ok) {
      return ok;
    }
    // Word uses 914400 EMUs/inch, the source is measured in 72 points/inch.
    const auto scale = std::min({1., 468 / box.width(), 648 / box.height()});
    const auto extent = [](double pt) {
      return std::to_string(std::max(1LL, std::llround(pt * 12700)));
    };
    const auto size =
        " cx=\"" + extent(scale * box.width()) + "\" cy=\"" + extent(scale * box.height()) + "\"";
    out_ += "<w:p><w:r><w:drawing><wp:inline><wp:extent" + size + "/>";
    out_ += "<wp:docPr id=\"" + n + "\" name=\"" + file + "\"/>";
    out_ +=
        R"(<wp:cNvGraphicFramePr><a:graphicFrameLocks noChangeAspect="1"/></wp:cNvGraphicFramePr>)"
        R"(<a:graphic><a:graphicData uri="http://schemas.openxmlformats.org/drawingml/2006/picture">)"
        R"(<pic:pic><pic:nvPicPr>)";
    out_ += "<pic:cNvPr id=\"" + n + "\" name=\"" + file + "\"/>";
    out_ += "<pic:cNvPicPr/></pic:nvPicPr><pic:blipFill><a:blip r:embed=\"" + id + "\"/>";
    out_ += R"(<a:stretch><a:fillRect/></a:stretch></pic:blipFill><pic:spPr><a:xfrm>)";
    out_ += "<a:off x=\"0\" y=\"0\"/><a:ext" + size + "/></a:xfrm>";
    out_ += R"(<a:prstGeom prst="rect"><a:avLst/></a:prstGeom></pic:spPr></pic:pic>)"
            R"(</a:graphicData></a:graphic></wp:inline></w:drawing></w:r></w:p>)";
    return out_.status();
  }

  Result<void> end_page() override {
    if (auto ok = out_.status(); !ok) {
      return ok;
    }
    return package_.status();
  }

  Result<Bytes> finish() && {
    out_ += R"(<w:sectPr><w:pgSz w:w="12240" w:h="15840"/>)"
            R"(<w:pgMar w:top="1440" w:right="1440" w:bottom="1440" w:left="1440" )"
            R"(w:header="720" w:footer="720" w:gutter="0"/></w:sectPr></w:body></w:document>)";
    return std::move(package_).finish(out_);
  }

private:
  void table(const content::TextBlock& text, std::size_t start, std::size_t count,
             const detail::RunWriter& run) {
    const auto& rows = text.table->rows;
    std::vector<double> widths(count, 20.);
    for (const auto& row : rows) {
      for (std::size_t col = 0; col < count; ++col) {
        widths[col] = std::max(widths[col], row[start + col].bbox.width() + 12);
      }
    }
    double total = 0;
    for (auto width : widths) {
      total += width;
    }
    out_ += R"(<w:tbl><w:tblPr><w:tblW w:w="9360" w:type="dxa"/><w:tblBorders>)";
    for (const auto* edge : {"top", "left", "bottom", "right", "insideH", "insideV"}) {
      out_ += "<w:";
      out_ += edge;
      out_ += R"( w:val="single" w:sz="4" w:color="B8C4CE"/>)";
    }
    out_ += "</w:tblBorders></w:tblPr><w:tblGrid>";
    std::vector<std::string> twips;
    for (auto width : widths) {
      twips.push_back(std::to_string(std::max(1LL, std::llround(9360 * width / total))));
      out_ += "<w:gridCol w:w=\"" + twips.back() + "\"/>";
    }
    out_ += "</w:tblGrid>";
    for (std::size_t r = 0; r < rows.size(); ++r) {
      out_ += "<w:tr>";
      if (r == 0) {
        out_ += "<w:trPr><w:tblHeader/></w:trPr>";
      }
      for (std::size_t c = 0; c < count; ++c) {
        out_ += "<w:tc><w:tcPr><w:tcW w:w=\"" + twips[c] + "\" w:type=\"dxa\"/>";
        out_ += "</w:tcPr><w:p>";
        detail::write_cell(text.lines[r], rows[r][start + c], run);
        out_ += "</w:p></w:tc>";
      }
      out_ += "</w:tr>";
    }
    out_ += "</w:tbl>";
  }

  Package package_;
  Markup out_;
  std::size_t images_ = 0;
};

constexpr std::string_view spreadsheet_namespace =
    R"(xmlns="http://schemas.openxmlformats.org/spreadsheetml/2006/main")";

Markup workbook_styles(std::size_t limit) {
  Markup styles(limit);
  styles += xml;
  styles += "<styleSheet ";
  styles += spreadsheet_namespace;
  styles += R"(><fonts count="2"><font><sz val="11"/><name val="Calibri"/></font>
<font><b/><sz val="11"/><name val="Calibri"/></font></fonts>
<fills count="2"><fill><patternFill patternType="none"/></fill>
<fill><patternFill patternType="gray125"/></fill></fills>
<borders count="1"><border><left/><right/><top/><bottom/><diagonal/></border></borders>
<cellStyleXfs count="1"><xf numFmtId="0" fontId="0" fillId="0" borderId="0"/></cellStyleXfs>
<cellXfs count="2"><xf numFmtId="0" fontId="0" fillId="0" borderId="0" xfId="0"/>
<xf numFmtId="0" fontId="1" fillId="0" borderId="0" xfId="0" applyFont="1"/></cellXfs>
<cellStyles count="1"><cellStyle name="Normal" xfId="0" builtinId="0"/></cellStyles>
</styleSheet>)";
  return styles;
}

std::string column_name(std::size_t index) {
  std::string result;
  for (++index; index; index /= 26) {
    --index;
    result.push_back(static_cast<char>('A' + index % 26));
  }
  std::ranges::reverse(result);
  return result;
}

bool numeric(std::string_view text) {
  // Keep identifiers and integers beyond Excel's precision as shared strings.
  if (text.empty() || text.size() > 32) {
    return false;
  }
  if (text.starts_with('+')) {
    text.remove_prefix(1);
    if (text.starts_with('-')) {
      return false;
    }
  }
  const auto magnitude = text.starts_with('-') ? text.substr(1) : text;
  if (magnitude.size() > 1 && magnitude.front() == '0' && magnitude[1] >= '0' &&
      magnitude[1] <= '9') {
    return false;
  }
  std::size_t digits = 0;
  for (const char c : magnitude.substr(0, magnitude.find_first_of("eE"))) {
    if ((digits || c != '0') && c >= '0' && c <= '9') {
      ++digits;
    }
  }
  double value = 0;
  const auto* end = text.data() + text.size();
  const auto parsed = std::from_chars(text.data(), end, value);
  return parsed.ec == std::errc{} && parsed.ptr == end && std::isfinite(value) && digits <= 15;
}

class WorkbookWriter final : public detail::LayoutWriter {
public:
  explicit WorkbookWriter(std::size_t limit)
      : limit_(limit),
        package_(limit, "xl/", "workbook.xml", "spreadsheetml"),
        workbook_(limit),
        strings_(limit),
        rows_(limit) {
    package_.add_part("rStyles", "styles", "styles.xml", workbook_styles(limit));
    workbook_ += xml;
    workbook_ += "<workbook ";
    workbook_ += spreadsheet_namespace;
    workbook_ +=
        R"( xmlns:r="http://schemas.openxmlformats.org/officeDocument/2006/relationships"><sheets>)";
  }

  void begin_page(std::size_t index) override {
    page_ = index + 1;
    row_ = 0;
    widths_.clear();
    rows_ = Markup(limit_);
  }

  bool include_images() const override { return false; }
  Result<void> figure(std::span<const std::byte>, content::Rect) override { return {}; }

  Result<void> block(const content::TextBlock& text) override {
    if (!text.table) {
      return {};
    }
    if (row_) {
      ++row_;  // Blank separator between distinct grids on the same page.
    }
    bool header = true;
    for (const auto& row : text.table->rows) {
      if (++row_ > 1048576 || row.size() > 16384) {
        return Error{ErrorCode::ContainerLimitExceeded, page_,
                     "Grid exceeds XLSX row/column limits"};
      }
      const auto row_name = std::to_string(row_);
      rows_ += "<row r=\"" + row_name + "\">";
      widths_.resize(std::max(widths_.size(), row.size()), 10);
      for (std::size_t c = 0; c < row.size(); ++c) {
        const auto& value = row[c].text;
        if (value.empty()) {
          continue;
        }
        std::size_t units = 0;
        unsigned width = 2;
        auto rest = std::string_view(value);
        while (!rest.empty()) {
          const auto cp = doc::detail::next_scalar(rest).value_or(0xfffd);
          units += cp > 0xffff ? 2U : 1U;
          width += cp >= 0x2e80 ? 2U : 1U;
          if (units > 32767) {
            return Error{ErrorCode::StringLimitExceeded, page_, "Cell exceeds XLSX string limit"};
          }
        }
        widths_[c] = std::max(widths_[c], std::min(width, 80U));
        rows_ += "<c r=\"" + column_name(c) + row_name + "\"";
        if (header) {
          rows_ += " s=\"1\"";
        }
        if (numeric(value)) {
          rows_ += " t=\"n\"><v>";
          rows_ += value;
        } else {
          // Even user data beginning with '=' is a string, never a formula.
          auto [it, fresh] = indices_.try_emplace(value, indices_.size());
          if (fresh) {
            strings_ += "<si><t xml:space=\"preserve\">";
            strings_.text(value, true);
            strings_ += "</t></si>";
          }
          ++references_;
          rows_ += " t=\"s\"><v>" + std::to_string(it->second);
        }
        rows_ += "</v></c>";
      }
      rows_ += "</row>";
      header = false;
      if (auto ok = rows_.status(); !ok) {
        return ok;
      }
      if (auto ok = strings_.status(); !ok) {
        return ok;
      }
    }
    return {};
  }

  Result<void> end_page() override {
    if (row_) {
      add_sheet();
    }
    if (auto ok = workbook_.status(); !ok) {
      return ok;
    }
    return package_.status();
  }

  Result<Bytes> finish() && {
    // A valid Excel workbook must contain a visible worksheet even for an
    // image-only document with no detected cells.
    if (!sheets_) {
      begin_page(0);
      add_sheet();
    }
    workbook_ += "</sheets></workbook>";
    Markup shared(limit_);
    shared += xml;
    shared += "<sst ";
    shared += spreadsheet_namespace;
    shared += " count=\"" + std::to_string(references_) + "\" uniqueCount=\"" +
              std::to_string(indices_.size()) + "\">";
    shared += strings_.str();
    shared += "</sst>";
    package_.add_part("rStrings", "sharedStrings", "sharedStrings.xml", shared);
    return std::move(package_).finish(workbook_);
  }

private:
  void add_sheet() {
    const auto n = std::to_string(++sheets_);
    const auto id = "rSheet" + n;
    workbook_ += "<sheet name=\"Page " + std::to_string(page_) + "\" sheetId=\"" + n +
                 "\" r:id=\"" + id + "\"/>";
    Markup sheet(limit_);
    sheet += xml;
    sheet += "<worksheet ";
    sheet += spreadsheet_namespace;
    sheet += ">";
    if (!widths_.empty()) {
      sheet += "<cols>";
      for (std::size_t c = 0; c < widths_.size(); ++c) {
        const auto col = std::to_string(c + 1);
        sheet += "<col min=\"" + col + "\" max=\"" + col + "\" width=\"" +
                 std::to_string(widths_[c]) + "\" customWidth=\"1\"/>";
      }
      sheet += "</cols>";
    }
    sheet += "<sheetData>";
    sheet += rows_.str();
    sheet += "</sheetData></worksheet>";
    package_.add_part(id, "worksheet", "worksheets/sheet" + n + ".xml", sheet);
  }

  std::size_t limit_;
  Package package_;
  Markup workbook_, strings_, rows_;
  std::map<std::string, std::size_t> indices_;
  std::vector<unsigned> widths_;
  std::size_t references_ = 0, page_ = 0, sheets_ = 0, row_ = 0;
};

}  // namespace

Result<Bytes> export_pdf_to_docx(const doc::Document& document) {
  WordWriter writer(document.limits().max_decompressed_bytes);
  if (auto ok = detail::write_pages(document, writer); !ok) {
    return ok.error();
  }
  return std::move(writer).finish();
}

Result<Bytes> export_pdf_to_xlsx(const doc::Document& document) {
  WorkbookWriter writer(document.limits().max_decompressed_bytes);
  if (auto ok = detail::write_pages(document, writer); !ok) {
    return ok.error();
  }
  return std::move(writer).finish();
}

}  // namespace vellum::convert
