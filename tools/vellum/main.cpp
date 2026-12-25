#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <map>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

#include "inspect.hpp"
#include "options.hpp"
#include "vellum/content/layout.hpp"
#include "vellum/content/redactor.hpp"
#include "vellum/convert/convert.hpp"
#include "vellum/core/json.hpp"
#include "vellum/crypto/primitives.hpp"
#include "vellum/crypto/store.hpp"
#include "vellum/doc/acroform.hpp"
#include "vellum/doc/assembly.hpp"
#include "vellum/doc/attachments.hpp"
#include "vellum/doc/layers.hpp"
#include "vellum/doc/pages.hpp"
#include "vellum/doc/pdfa.hpp"
#include "vellum/doc/signature.hpp"
#include "vellum/doc/structure_tree.hpp"
#include "vellum/render/diff.hpp"
#include "vellum/render/rasterizer.hpp"
#include "vellum/render/svg_backend.hpp"

namespace vellum::cli {
namespace {

namespace fs = std::filesystem;
using doc::Document;
using files::save;

std::string help_text(const i18n::Translator& tr) {
  // Keep flag spellings and examples shared across languages.
  std::ostringstream out;
  const auto section = [&](std::string_view key) { out << '\n' << tr.tr(key) << '\n'; };
  const auto option = [&](std::string_view syntax, std::string_view key) {
    out << "  " << std::left << std::setw(32) << syntax << tr.tr(key) << '\n';
  };
  out << tr.tr("cli.help.usage") << '\n';
  option("--lang=en|zh|ja", "cli.help.language");
  section("cli.help.conversions");
  option("--from-images[=native]", "cli.help.images");
  option("--from-markdown", "cli.help.markdown");
  option("--from-html", "cli.help.from_html");
  option("--export-html", "cli.help.to_html");
  option("--export-docx", "cli.help.docx");
  option("--export-xlsx", "cli.help.xlsx");
  option("--convert-pdfa=2b", "cli.help.convert_pdfa");
  option("--auto-tag", "cli.help.auto_tag");

  section("cli.help.inspect");
  out << "  --help   --version   --check   --check-linearization   --show-xref\n"
         "  --show-object=N   --show-npages   --show-pages   --show-encryption\n"
         "  --json [--json-stream-data=none|inline|decoded]\n"
         "  --list-attachments   --show-attachment=KEY "
      << tr.tr("cli.help.binary") << '\n';
  option("--list-fields", "cli.help.fields");
  option("--list-layers", "cli.help.layers");
  option("--diff A.pdf B.pdf", "cli.help.diff");
  option("  [--diff-png=PATH]", "cli.help.diff_png");
  out << "    [--dpi=N] [--page-range=RANGE]\n";
  option("--verify-signatures", "cli.help.verify");
  out << "    [--trust-anchors=FILE] [--os-trust]\n  --list-signing-certificates\n";
  option("--check-pdfa=1b|2b", "cli.help.pdfa");

  section("cli.help.render");
  option("--dpi=N", "cli.help.dpi");
  option("--transparent", "cli.help.transparent");

  section("cli.help.extract");
  out << "  --extract-text   --extract-text-json   --extract-markdown\n";
  option("--page-range=RANGE", "cli.help.range");
  option("--include-invisible-text", "cli.help.invisible");

  section("cli.help.write");
  out << "  --password=PW   --object-streams=disable|preserve|generate\n"
         "  --compress-streams=y|n   --qdf   --linearize   --incremental\n"
         "  --decrypt\n"
         "  --encrypt USER OWNER 40|128|256 [--use-aes=y|n] [--encrypt-metadata=y|n] --\n"
         "  --update-from-json=FILE\n"
         "  --sign-pdf (--cert=FILE --key=FILE | --pfx=FILE [--pfx-password-file=FILE] | "
         "--store-id=ID)\n"
         "    [--rsa-pss] [--digest=sha256|sha384|sha512] [--signer=NAME] [--reason=TEXT] "
         "[--location=TEXT]\n"
         "    [--visible=PAGE,X0,Y0,X1,Y1 [--seal=FILE | --ink=X,Y;X,Y;... [--ink-color=R,G,B]]]\n";
  option("           [--subfilter=NAME] -- ", "cli.help.sign");

  section("cli.help.edit");
  option("--pages FILE [RANGE] ... --", "cli.help.pages");
  option("--split-pages[=N]", "cli.help.split");
  option("--rotate=[+|-]ANGLE[:RANGE]", "cli.help.rotate");
  out << "  --coalesce-contents\n"
         "  --overlay FILE [--from=RANGE] [--to=RANGE] [--repeat=RANGE] --\n"
         "  --underlay FILE [--from=RANGE] [--to=RANGE] [--repeat=RANGE] --\n"
         "  --add-attachment FILE [--key=K] [--filename=F] [--mimetype=M] [--description=D] --\n"
         "  --remove-attachment=KEY\n";
  option("--fill-form=FILE", "cli.help.fill");
  option("--flatten-forms", "cli.help.flatten");
  option("--apply-redactions", "cli.help.apply_redactions");
  out << "  --redact=\"PAGE:x0,y0,x1,y1[;PAGE:x0,y0,x1,y1...]\"\n";
  option("", "cli.help.redact");
  section("cli.help.stamping");
  option("--watermark=TEXT", "cli.help.watermark");
  out << "    [--angle=N] [--scale=N] [--opacity=0..1] [--tiled] [--order=underlay|overlay]\n";
  option("--header-footer", "cli.help.header_footer");
  out << "    [--top-left=TEXT] [--top-center=TEXT] [--top-right=TEXT]\n"
         "    [--bottom-left=TEXT] [--bottom-center=TEXT] [--bottom-right=TEXT]\n"
         "    [--date=TEXT] [--filename=TEXT]\n";
  option("--bates", "cli.help.bates");
  out << "    [--prefix=TEXT] [--start=N] [--digits=N] [--suffix=TEXT]\n";
  option("  --position=POSITION", "cli.help.position");
  out << "    top-left | top-right | bottom-left | bottom-right | center | top-center | "
         "bottom-center\n";
  option("  --color=R,G,B", "cli.help.stamp_style");
  out << "    [--font=NAME] [--font-size=N] [--margin-x=N] [--margin-y=N] [--page-range=RANGE]\n";
  section("cli.help.compression");
  option("--optimize", "cli.help.optimize");
  option("  --max-image-dpi=N", "cli.help.image_dpi");
  option("  --jpeg [--jpeg-quality=N]", "cli.help.jpeg");
  out << "    [--strip-metadata] [--strip-thumbnails] [--strip-piece-info]\n"
         "    [--no-deduplicate] [--no-gc] [--object-streams=disable]\n";
  out << '\n' << tr.tr("cli.help.ranges") << '\n' << tr.tr("cli.help.rewrite") << '\n';
  return std::move(out).str();
}

std::string_view field_type(doc::FieldType type) {
  switch (type) {
    case doc::FieldType::Text:
      return "Text";
    case doc::FieldType::Checkbox:
      return "Checkbox";
    case doc::FieldType::Radio:
      return "Radio";
    case doc::FieldType::Pushbutton:
      return "Pushbutton";
    case doc::FieldType::Choice:
      return "Choice";
    case doc::FieldType::Signature:
      return "Signature";
    case doc::FieldType::Unknown:
      return "Unknown";
  }
  return "Unknown";
}

core::JsonValue reference(cos::CosRef ref) {
  using core::JsonValue;
  if (!ref.obj_num) {
    return nullptr;
  }
  return JsonValue::Object{{"$ref", JsonValue::Array{std::int64_t{ref.obj_num}, ref.gen_num}}};
}

Result<std::string> fields_json(const Document& doc) {
  auto fields = doc::list_form_fields(doc);
  if (!fields) {
    return fields.error();
  }
  using core::JsonValue;
  auto optional = [](const std::optional<std::string>& value) {
    return value ? JsonValue(*value) : JsonValue(nullptr);
  };
  JsonValue::Array result;
  for (const auto& field : fields.value()) {
    JsonValue::Array widgets;
    for (auto ref : field.widget_refs) {
      widgets.push_back(reference(ref));
    }
    result.emplace_back(
        JsonValue::Object{{"qualified_name", field.qualified_name},
                          {"type", field_type(field.type)},
                          {"flags", std::int64_t{field.flags}},
                          {"value", optional(field.value)},
                          {"default_value", optional(field.default_value)},
                          {"options", JsonValue::Array(field.options.begin(), field.options.end())},
                          {"on_state", optional(field.on_state)},
                          {"widget_refs", std::move(widgets)},
                          {"field_ref", reference(field.field_ref)}});
  }
  return core::write_json(std::move(result), 2, doc.limits());
}

Result<std::string> layers_json(const Document& doc) {
  auto layers = doc::list_layers(doc);
  if (!layers) {
    return layers.error();
  }
  using core::JsonValue;
  JsonValue::Array rows;
  for (const auto& layer : layers.value()) {
    rows.emplace_back(JsonValue::Object{{"ref", reference(layer.ref)},
                                        {"name", layer.name},
                                        {"depth", static_cast<std::int64_t>(layer.depth)},
                                        {"is_label", layer.is_label},
                                        {"visible", layer.visible},
                                        {"locked", layer.locked}});
  }
  return core::write_json(std::move(rows), 2, doc.limits());
}

Result<std::string> compare_json(const Document& before, const Options& opts);

int check_pdfa(const Document& doc, doc::PdfALevel level, const i18n::Translator& tr) {
  const auto report = doc::PdfAChecker::check(doc, level);
  auto json = core::write_json(doc::report_json(report), 2, doc.limits());
  if (!json) {
    return report_error(json.error(), tr);
  }
  std::cout << json.value() << '\n';
  return report.compliant ? 0 : 1;
}

// This is qpdf's page/reference data format, including "page" and "content".
int show_pages(const Document& doc, const i18n::Translator& tr) {
  auto pages = doc::list_pages(doc);
  if (!pages) {
    return report_error(pages.error(), tr);
  }
  for (const auto& page : pages.value()) {
    std::cout << "page " << page.index + 1 << ": " << page.ref.obj_num << ' ' << page.ref.gen_num
              << " R\n  content:\n";
    auto contents = doc::page_content_refs(doc, page.ref);
    if (!contents) {
      return report_error(contents.error(), tr);
    }
    for (auto ref : contents.value()) {
      std::cout << "    " << ref.obj_num << ' ' << ref.gen_num << " R\n";
    }
  }
  return 0;
}

Result<std::vector<std::size_t>> selection(std::string_view range, const Document& source) {
  auto count = doc::page_count(source);
  if (!count) {
    return count.error();
  }
  if (range.empty() && !count.value()) {
    return std::vector<std::size_t>{};
  }
  return doc::parse_page_range(range.empty() ? "1-z" : range, count.value());
}

Result<std::string> extract(const Document& doc, const Options& opts) {
  std::vector<std::size_t> indices;
  if (!opts.extract_range.empty()) {
    auto pages = selection(opts.extract_range, doc);
    if (!pages) {
      return pages.error();
    }
    indices = std::move(pages.value());
  }
  if (opts.inspect == "--extract-text-json") {
    return content::extract_text_json(doc, indices, opts.extract);
  }
  if (opts.inspect == "--extract-markdown") {
    return content::extract_markdown(doc, indices, opts.extract);
  }
  return content::extract_text(doc, indices, opts.extract);
}

int inspect(const Document& doc, const Options& opts) {
  const auto& tr = opts.tr;
  if (is_text_inspection(opts.inspect)) {
    auto output = extract(doc, opts);
    if (!output) {
      return report_error(output.error(), tr);
    }
    std::cout << output.value();
    if (!output.value().empty() && !output.value().ends_with('\n')) {
      std::cout << '\n';
    }
  } else if (opts.inspect.starts_with("--check-pdfa=")) {
    return check_pdfa(
        doc, opts.inspect == "--check-pdfa=1b" ? doc::PdfALevel::PdfA_1b : doc::PdfALevel::PdfA_2b,
        tr);
  } else if (opts.inspect == "--json" || opts.inspect == "--list-fields" ||
             opts.inspect == "--list-layers" || opts.inspect == "--diff" ||
             opts.inspect == "--verify-signatures") {
    doc::VerifyOptions verify;
    verify.use_os_trust = opts.os_trust;
    if (!opts.trust_anchors.empty()) {
      auto anchors =
          read_file_bytes(std::string(opts.trust_anchors), doc.limits().max_string_bytes);
      if (!anchors)
        return report_error(anchors.error(), tr);
      if (anchors.value().empty())
        return report_error({ErrorCode::SyntaxError, 0, "Empty trust bundle"}, tr);
      verify.trust_anchors_pem.assign(reinterpret_cast<const char*>(anchors.value().data()),
                                      anchors.value().size());
    }
    auto json = opts.inspect == "--verify-signatures" ? doc::signatures_json(doc, verify)
                : opts.inspect == "--list-layers"     ? layers_json(doc)
                : opts.inspect == "--diff"            ? compare_json(doc, opts)
                : opts.inspect == "--list-fields"     ? fields_json(doc)
                                                      : doc::export_document_json(doc, opts.json);
    if (!json) {
      return report_error(json.error(), tr);
    }
    std::cout << json.value() << '\n';
  } else if (opts.inspect == "--show-npages") {
    auto count = doc::page_count(doc);
    if (!count) {
      return report_error(count.error(), tr);
    }
    std::cout << count.value() << '\n';
  } else if (opts.inspect == "--show-pages") {
    return show_pages(doc, tr);
  } else if (opts.inspect == "--list-attachments") {
    auto files = doc::list_attachments(doc);
    if (!files) {
      return report_error(files.error(), tr);
    }
    for (const auto& file : files.value()) {
      std::cout << file.key << " -> " << file.stream_ref.obj_num << ',' << file.stream_ref.gen_num
                << '\n';
    }
  } else if (opts.inspect == "--show-attachment") {
    auto data = doc::read_attachment(doc, opts.attachment_key);
    if (!data) {
      return report_error(data.error(), tr);
    }
#ifdef _WIN32
    // Prevent CRT newline translation in the extracted binary file.
    if (_setmode(_fileno(stdout), _O_BINARY) == -1) {
      return report_error({ErrorCode::IoError, 0, std::string(tr.tr("cli.binary_stdout"))}, tr);
    }
#endif
    if (!data.value().empty()) {
      std::cout.write(reinterpret_cast<const char*>(data.value().data()),
                      static_cast<std::streamsize>(data.value().size()));
    }
  } else {
    return inspect_document(doc, opts.inspect, opts.number, tr);
  }
  return 0;
}

std::string_view byte_view(const std::vector<std::byte>& bytes) {
  if (bytes.empty()) {
    return {};
  }
  return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

Result<Document> load(const Options& opts) {
  if (!opts.images.empty()) {
    std::vector<std::vector<std::byte>> images;
    auto remaining = opts.parse.limits.max_decompressed_bytes;
    for (auto path : opts.images) {
      auto data = read_file_bytes(std::string(path), remaining);
      if (!data)
        return data.error();
      remaining -= data.value().size();
      images.push_back(std::move(data.value()));
    }
    return convert::images_to_pdf(
        images, {.fit_to_page = !opts.native_images, .limits = opts.parse.limits});
  }
  if (opts.conversion == "--from-markdown" || opts.conversion == "--from-html") {
    auto input = read_file_bytes(std::string(opts.input), opts.parse.limits.max_decompressed_bytes);
    if (!input)
      return input.error();
    auto text = byte_view(input.value());
    convert::TextOptions options{.limits = opts.parse.limits};
    return opts.conversion == "--from-html" ? convert::html_to_pdf(text, options)
                                            : convert::markdown_to_pdf(text, options);
  }
  if (!opts.create_json.empty()) {
    auto bytes = read_file_bytes(std::string(opts.create_json));
    if (!bytes) {
      return bytes.error();
    }
    return doc::create_document_from_json(byte_view(bytes.value()), opts.parse);
  }
  if (!opts.empty) {
    return open_pdf(std::string(opts.input), opts.parse);
  }
  auto blank = Document::create_empty(opts.parse);
  auto status = doc::rebuild_page_tree(blank, {});
  if (!status) {
    return status.error();
  }
  return blank;
}

Result<Document> assemble(const Document& primary, const Options& opts) {
  // The source pointers must remain stable as more documents are opened.
  std::map<std::string_view, Document> others;
  std::vector<doc::PageSource> sources;
  std::size_t remaining = primary.limits().max_object_count;
  for (auto [path, range] : opts.selections) {
    const Document* source = &primary;
    if (path != "." && path != opts.input) {
      auto found = others.find(path);
      if (found == others.end()) {
        auto loaded = open_pdf(std::string(path), opts.parse);
        if (!loaded) {
          return loaded.error();
        }
        if (opts.flatten_forms) {
          auto flattened = doc::flatten_forms(loaded.value());
          if (!flattened) {
            return flattened.error();
          }
        }
        found = others.emplace(path, std::move(loaded.value())).first;
      }
      source = &found->second;
    }
    auto indices = selection(range, *source);
    if (!indices) {
      return indices.error();
    }
    if (indices.value().size() > remaining) {
      return Error{ErrorCode::ContainerLimitExceeded, 0,
                   std::string(opts.tr.tr("cli.large_range"))};
    }
    remaining -= indices.value().size();
    sources.push_back({source, std::move(indices.value())});
  }
  return doc::assemble_pages(sources, &primary);
}

Result<void> rotate(Document& doc, std::string_view spec, const Options& opts) {
  const auto colon = spec.find(':');
  auto degrees = spec.substr(0, colon);
  const auto range = colon == spec.npos ? "1-z" : spec.substr(colon + 1);
  const bool relative = degrees.starts_with('+') || degrees.starts_with('-');
  if (degrees.starts_with('+')) {
    degrees.remove_prefix(1);
    if (degrees.starts_with('-')) {
      return opts.usage_error("cli.error.rotation_sign");
    }
  }
  int angle = 0;
  if (!decimal(degrees, angle) || angle % 90 != 0 || range.empty()) {
    return opts.usage_error("cli.error.rotation");
  }
  auto indices = selection(range, doc);
  if (!indices) {
    return indices.error();
  }
  for (auto index : indices.value()) {
    auto status = doc::rotate_page(doc, index, angle, relative);
    if (!status) {
      return status.error();
    }
  }
  return {};
}

Result<void> stamp_pages(Document& dst, const Stamp& stamp, const ParseOptions& parse) {
  auto src = open_pdf(std::string(stamp.path), parse);
  if (!src) {
    return src.error();
  }
  auto to = selection(stamp.to, dst);
  if (!to) {
    return to.error();
  }
  doc::OverlayOptions options;
  options.underlay = stamp.underlay;
  options.repeat_last = false;
  options.to_pages = std::move(to.value());
  // The initial sequence is consumed once. An explicit --from= starts
  // directly with the repeat cycle. Otherwise it defaults to all stamp pages.
  if (!stamp.from || !stamp.from->empty()) {
    auto from = selection(stamp.from.value_or(""), src.value());
    if (!from) {
      return from.error();
    }
    options.from_pages = std::move(from.value());
  }
  if (!stamp.repeat.empty()) {
    auto repeat = selection(stamp.repeat, src.value());
    if (!repeat) {
      return repeat.error();
    }
    for (std::size_t i = 0; options.from_pages.size() < options.to_pages.size(); ++i) {
      options.from_pages.push_back(repeat.value()[i % repeat.value().size()]);
    }
  }
  return doc::apply_overlay(dst, src.value(), options);
}

Result<void> edit_pages(Document& doc, const Options& opts) {
  for (auto spec : opts.rotations) {
    auto status = rotate(doc, spec, opts);
    if (!status) {
      return status;
    }
  }
  for (const auto& stamp : opts.stamps) {
    auto status = stamp_pages(doc, stamp, opts.parse);
    if (!status) {
      return status;
    }
  }
  if (opts.coalesce) {
    auto count = doc::page_count(doc);
    if (!count) {
      return count.error();
    }
    for (std::size_t i = 0; i < count.value(); ++i) {
      auto status = doc::coalesce_page_contents(doc, i);
      if (!status) {
        return status;
      }
    }
  }
  // Consume Redact annotations first. An overlapping explicit region would
  // otherwise delete a pending annotation before its full area was handled.
  if (opts.apply_redactions) {
    auto result = content::Redactor::apply_redaction_annotations(doc);
    if (!result) {
      return result.error();
    }
  }
  if (!opts.redactions.empty()) {
    auto result = content::Redactor::redact(doc, opts.redactions);
    if (!result) {
      return result.error();
    }
  }
  for (const auto& edit : opts.stamp_edits) {
    Result<void> status;
    if (const auto* wm = std::get_if<doc::WatermarkOptions>(&edit.settings)) {
      auto mark = *wm;
      if (!edit.image_path.empty()) {
        auto image =
            read_file_bytes(std::string(edit.image_path), doc.limits().max_decompressed_bytes);
        if (!image) {
          return image.error();
        }
        mark.image = std::move(image.value());
      }
      status = doc::add_watermark(doc, mark);
    } else if (const auto* header = std::get_if<doc::HeaderFooterOptions>(&edit.settings)) {
      auto fields = *header;
      if (fields.filename.empty()) {
        fields.filename = utf8(native_path(opts.input).filename());
      }
      status = doc::add_header_footer(doc, fields);
    } else {
      status = doc::add_bates(doc, std::get<doc::BatesOptions>(edit.settings));
    }
    if (!status) {
      return status;
    }
  }
  return {};
}

Result<void> edit_attachments(Document& doc, const Options& opts) {
  for (const auto& file : opts.attachments) {
    if (file.path.empty()) {
      auto removed = doc::remove_attachment(doc, file.key);
      if (!removed) {
        return removed.error();
      }
      if (!removed.value()) {
        return Error{ErrorCode::NotFound, 0, opts.tr.tr_fmt("cli.no_attachment", {file.key})};
      }
    } else {
      auto bytes = read_file_bytes(std::string(file.path), doc.limits().max_decompressed_bytes);
      if (!bytes) {
        return bytes.error();
      }
      auto filename = file.filename.empty() ? utf8(native_path(file.path).filename())
                                            : std::string(file.filename);
      auto key = file.key.empty() ? filename : std::string(file.key);
      auto status = doc::add_attachment(doc, std::move(key), std::move(filename), bytes.value(),
                                        file.mimetype, file.description);
      if (!status) {
        return status;
      }
    }
  }
  return {};
}

fs::path split_name(std::string_view pattern, std::size_t group) {
  auto name = std::string(pattern);
  const auto number = std::to_string(group);
  if (const auto pos = name.find("%d"); pos != name.npos) {
    name.replace(pos, 2, number);
    return native_path(name);
  }
  auto path = native_path(name);
  path.replace_filename(native_path(utf8(path.stem()) + "-" + number + utf8(path.extension())));
  return path;
}

Result<void> check_output(const Options& opts, const fs::path& output) {
  // Also catch aliases through a relative path, symlink or hard link.
  const auto conflicts = [&](std::string_view input) {
    std::error_code ec;
    return !input.empty() && fs::equivalent(output, native_path(input), ec);
  };
  if (opts.signing && (conflicts(opts.signing->key) || conflicts(opts.signing->cert))) {
    return opts.usage_error("cli.error.sign_output");
  }
  if (std::ranges::any_of(opts.images, conflicts) || conflicts(opts.input) ||
      conflicts(opts.create_json) || conflicts(opts.update_json) || conflicts(opts.fill_form) ||
      conflicts(opts.comparison) ||
      std::ranges::any_of(opts.stamp_edits, [&](auto& s) { return conflicts(s.image_path); }) ||
      std::ranges::any_of(opts.selections,
                          [&](auto& s) { return s.path != "." && conflicts(s.path); }) ||
      std::ranges::any_of(opts.stamps, [&](auto& s) { return conflicts(s.path); }) ||
      std::ranges::any_of(opts.attachments, [&](auto& a) { return conflicts(a.path); })) {
    if (opts.render_page || !opts.comparison.empty()) {
      return opts.usage_error("cli.error.render_output");
    }
    return opts.usage_error("cli.error.same_file");
  }
  return {};
}

core::JsonValue bounds_json(const std::optional<render::Rect>& bounds) {
  if (!bounds) {
    return nullptr;
  }
  return core::JsonValue::Array{bounds->x0, bounds->y0, bounds->x1, bounds->y1};
}

Result<std::string> compare_json(const Document& before, const Options& opts) {
  auto after = open_pdf(std::string(opts.comparison), opts.parse);
  if (!after) {
    return after.error();
  }
  auto left = doc::page_count(before);
  auto right = doc::page_count(after.value());
  if (!left || !right) {
    return !left ? left.error() : right.error();
  }
  auto indices =
      selection(opts.extract_range, left.value() >= right.value() ? before : after.value());
  if (!indices) {
    return indices.error();
  }
  const auto output = [&](std::size_t index) {
    return indices.value().size() == 1 && opts.diff_png.find("%d") == opts.diff_png.npos
               ? native_path(opts.diff_png)
               : split_name(opts.diff_png, index + 1);
  };
  if (!opts.diff_png.empty()) {
    for (auto index : indices.value()) {
      if (auto status = check_output(opts, output(index)); !status) {
        return status.error();
      }
    }
  }
  // Retain only one page pair and its JSON tree. Stage the UTF-8 report until
  // the final page succeeds so a failed run never emits partial JSON.
  using core::JsonValue;
  const auto dpi = opts.dpi.value_or(144);
  std::string result = "{\"pages\":[";
  bool first = true;
  for (const auto index : indices.value()) {
    const auto page = [&](std::size_t count) -> std::optional<std::size_t> {
      return index < count ? std::optional{index} : std::nullopt;
    };
    auto pair =
        render::compare_pages(before, page(left.value()), after.value(), page(right.value()), dpi);
    if (!pair) {
      return pair.error();
    }
    const auto& visual = pair.value().visual;
    JsonValue::Array spans;
    for (auto& span : pair.value().spans) {
      const auto* kind = span.kind == render::DiffKind::Added     ? "added"
                         : span.kind == render::DiffKind::Removed ? "removed"
                                                                  : "unchanged";
      spans.emplace_back(JsonValue::Object{{"kind", kind},
                                           {"text", std::move(span.text)},
                                           {"before", bounds_json(span.before)},
                                           {"after", bounds_json(span.after)}});
    }
    JsonValue::Object record{{"page", static_cast<std::int64_t>(index + 1)},
                             {"dpi", dpi},
                             {"width", std::int64_t{visual.image.width}},
                             {"height", std::int64_t{visual.image.height}},
                             {"changed_pixels", static_cast<std::int64_t>(visual.changed_pixels)},
                             {"changed_percent", visual.changed_percent},
                             {"spans", std::move(spans)}};
    if (!opts.diff_png.empty()) {
      auto png = render::encode_png(visual.image);
      if (!png) {
        return png.error();
      }
      auto path = output(index);
      if (auto status = save(path, png.value(), false); !status) {
        return status.error();
      }
      record.emplace("png", utf8(path));
    }
    auto json = core::write_json(std::move(record), -1, before.limits());
    if (!json) {
      return json.error();
    }
    if (!first) {
      result += ',';
    }
    first = false;
    if (result.size() + json.value().size() + 2 > before.limits().max_decompressed_bytes) {
      return Error{ErrorCode::DecompressionLimitExceeded, 0,
                   std::string(opts.tr.tr("cli.large_range"))};
    }
    result += json.value();
  }
  result += "]}";
  return result;
}

Result<void> optimize_pdf(const Document& doc, const Options& opts, const fs::path& output) {
  auto optimized = doc::optimize_document(doc, opts.optimizer);
  if (!optimized) {
    return optimized.error();
  }
  const auto& stats = optimized.value().stats;
  const auto count = [](std::size_t n) { return static_cast<std::int64_t>(n); };
  auto json = core::write_json(
      core::JsonValue::Object{{"before_bytes", count(stats.before_bytes)},
                              {"after_bytes", count(stats.after_bytes)},
                              {"savings_percent", stats.savings_percent()},
                              {"images_downsampled", count(stats.images_downsampled)},
                              {"images_reencoded", count(stats.images_reencoded)},
                              {"streams_deduplicated", count(stats.streams_deduplicated)},
                              {"objects_removed", count(stats.objects_removed)}},
      2, doc.limits());
  if (!json) {
    return json.error();
  }
  if (auto status = save(output, optimized.value().bytes, opts.replace_input); !status) {
    return status;
  }
  if (!(std::cout << json.value() << '\n').flush()) {
    return Error{ErrorCode::IoError, 0, std::string(opts.tr.tr("cli.write_stdout"))};
  }
  return {};
}

Result<std::vector<std::byte>> sign_pdf(const Document& doc, const Signing& files) {
  doc::SignOptions sign;
  sign.signature_slot_bytes = 32768;
  for (auto [path, dest] : {std::pair{files.cert, &sign.cert_pem_or_der},
                            {files.key, &sign.key_pem_or_der},
                            {files.pfx, &sign.pkcs12},
                            {files.password_file, &sign.password}}) {
    if (path.empty())
      continue;
    auto input = read_file_bytes(std::string(path), doc.limits().max_string_bytes);
    if (!input)
      return input.error();
    *dest = byte_view(input.value());
    crypto::secure_zero(input.value());
  }
  if (sign.password.ends_with('\n')) {
    sign.password.pop_back();
    if (sign.password.ends_with('\r'))
      sign.password.pop_back();
  }
  if (files.visible) {
    sign.visible = files.appearance;
    if (!files.seal.empty()) {
      auto image = read_file_bytes(std::string(files.seal), doc.limits().max_decompressed_bytes);
      if (!image)
        return image.error();
      if (image.value().empty())
        return Error{ErrorCode::SyntaxError, 0, "Empty seal image"};
      sign.visible->image = std::move(image.value());
    }
  }
  sign.store_id = files.store_id;
  sign.digest = files.digest;
  sign.rsa_pss = files.rsa_pss;
  sign.signer_name = files.signer;
  sign.reason = files.reason;
  sign.location = files.location;
  sign.sub_filter = files.subfilter;
  return doc::SignatureSigner::sign_incremental(doc, sign);
}

Result<void> write_pdf(Document& doc, const Document& primary, const Options& opts,
                       const fs::path& output) {
  auto status = edit_attachments(doc, opts);
  if (!status) {
    return status;
  }
  // Assembly and splitting produce fresh documents. Keep the authenticated
  // security handler and original ID unless the caller requests a new policy.
  if (primary.is_encrypted() && !doc.is_encrypted() && !opts.write.decrypt && !opts.write.encrypt) {
    auto protected_doc = primary;
    doc::ForeignObjectCopier copier(doc, protected_doc);
    const auto* root = doc.trailer().get("Root");
    if (!root) {
      return Error{ErrorCode::SyntaxError, 0, std::string(opts.tr.tr("cli.no_catalog"))};
    }
    auto copied = copier.copy_object(*root);
    if (!copied) {
      return copied.error();
    }
    protected_doc.set_trailer_entry("Root", std::move(copied.value()));
    doc = std::move(protected_doc);
  }
  if (opts.optimize) {
    return optimize_pdf(doc, opts, output);
  }
  auto bytes = opts.signing       ? sign_pdf(doc, *opts.signing)
               : opts.incremental ? doc::Writer::write_incremental(doc, opts.write)
                                  : doc::Writer::write(doc, opts.write);
  if (!bytes) {
    return bytes.error();
  }
  return save(output, bytes.value(), opts.replace_input);
}

Result<void> transform(Document& primary, const Options& opts) {
  if (!opts.update_json.empty()) {
    auto bytes = read_file_bytes(std::string(opts.update_json));
    if (!bytes) {
      return bytes.error();
    }
    auto status = doc::update_document_from_json(primary, byte_view(bytes.value()));
    if (!status) {
      return status;
    }
  }
  // Assembly selects pages and omits document-level field trees.
  if (!opts.fill_form.empty()) {
    auto bytes =
        read_file_bytes(std::string(opts.fill_form), primary.limits().max_decompressed_bytes);
    if (!bytes) {
      return bytes.error();
    }
    auto filled = doc::fill_form_from_json(primary, byte_view(bytes.value()));
    if (!filled) {
      return filled.error();
    }
  }
  if (opts.flatten_forms) {
    auto flattened = doc::flatten_forms(primary);
    if (!flattened) {
      return flattened.error();
    }
  }
  std::optional<Document> merged;
  if (!opts.selections.empty()) {
    auto result = assemble(primary, opts);
    if (!result) {
      return result.error();
    }
    merged.emplace(std::move(result.value()));
  }
  auto& doc = merged ? *merged : primary;
  auto status = edit_pages(doc, opts);
  if (!status) {
    return status;
  }
  if (!opts.split) {
    if (opts.replace_input) {
      return write_pdf(doc, primary, opts, native_path(opts.input));
    }
    const auto output = native_path(opts.output);
    status = check_output(opts, output);
    if (!status) {
      return status;
    }
    return write_pdf(doc, primary, opts, output);
  }

  auto parts = doc::split_pages(doc, opts.split);
  if (!parts) {
    return parts.error();
  }
  // Check all generated paths before writing even the first group.
  for (std::size_t i = 0; i < parts.value().size(); ++i) {
    status = check_output(opts, split_name(opts.output, i + 1));
    if (!status) {
      return status;
    }
  }
  for (std::size_t i = 0; i < parts.value().size(); ++i) {
    status = write_pdf(parts.value()[i], primary, opts, split_name(opts.output, i + 1));
    if (!status) {
      return status;
    }
  }
  return {};
}

int run(Arguments all, i18n::Translator& tr) {
  const auto usage = [&](std::string_view detail) {
    print_message(std::cerr, tr.tr_fmt("cli.usage_error", {detail}) + '\n');
    return 2;
  };
  std::vector<std::string_view> args;
  if (!select_language(all, tr, args)) {
    return usage(tr.tr("cli.invalid_language"));
  }
  if (args.size() == 1 && (args.front() == "--help" || args.front() == "-h")) {
    print_message(std::cout, help_text(tr));
    return 0;
  }
  if (args.size() == 1 && args.front() == "--version") {
    std::cout << "vellum " << VELLUM_VERSION << '\n';
    return 0;
  }
  if (args.size() == 1 && args.front() == "--list-signing-certificates") {
    auto entries = crypto::list_signing_certificates();
    if (!entries)
      return report_error(entries.error(), tr);
    core::JsonValue::Array result;
    for (const auto& entry : entries.value())
      result.emplace_back(core::JsonValue::Object{{"id", entry.id},
                                                  {"subject_cn", entry.certificate.subject_cn},
                                                  {"issuer_cn", entry.certificate.issuer_cn},
                                                  {"not_after", entry.certificate.not_after}});
    auto encoded = core::write_json(result, 2, {});
    if (!encoded)
      return report_error(encoded.error(), tr);
    std::cout << encoded.value() << '\n';
    return 0;
  }
  auto parsed = parse_options(args, tr);
  if (!parsed) {
    return usage(parsed.error().message);
  }
  const auto& opts = parsed.value();
  auto doc = load(opts);
  if (!doc) {
    return report_error(doc.error(), tr);
  }
  if (opts.render_page || !opts.conversion.empty()) {
    const auto output = native_path(opts.output);
    auto status = check_output(opts, output);
    if (!status) {
      return report_error(status.error(), tr);
    }
    const auto write = [&](const auto& result) {
      if (!result) {
        return report_error(result.error(), tr);
      }
      auto saved = save(output, std::as_bytes(std::span(result.value())), false);
      return saved ? 0 : report_error(saved.error(), tr);
    };
    if (opts.conversion == "--export-html")
      return write(convert::export_pdf_to_html(doc.value()));
    if (opts.conversion == "--export-docx")
      return write(convert::export_pdf_to_docx(doc.value()));
    if (opts.conversion == "--export-xlsx")
      return write(convert::export_pdf_to_xlsx(doc.value()));
    if (opts.conversion == "--convert-pdfa") {
      auto report = doc::convert_to_pdfa2b(doc.value());
      if (!report)
        return report_error(report.error(), tr);
      if (!report.value().compliant) {
        auto json = core::write_json(doc::report_json(report.value()), 2, doc.value().limits());
        if (!json)
          return report_error(json.error(), tr);
        print_message(std::cerr, json.value() + '\n');
        return 2;
      }
      auto saved = save(output, doc.value().original_bytes(), false);
      return saved ? 0 : report_error(saved.error(), tr);
    }
    if (opts.conversion == "--auto-tag") {
      auto result = doc::auto_tag_document(doc.value());
      if (!result)
        return report_error(result.error(), tr);
    }
    if (!opts.conversion.empty())
      return write(doc::Writer::write(
          doc.value(), {.stream_compression = doc::StreamCompressionMode::Compress}));
    const auto page = opts.render_page - 1;
    if (opts.render_png) {
      render::RasterOptions raster;
      raster.dpi = opts.dpi.value_or(150);
      if (opts.transparent) {
        raster.background = {0, 0, 0, 0};
      }
      return write(render::render_page_png(doc.value(), page, raster));
    }
    return write(render::render_page_svg(doc.value(), page));
  }
  if (!opts.inspect.empty()) {
    const auto code = inspect(doc.value(), opts);
    if (!std::cout.flush()) {
      return report_error({ErrorCode::IoError, 0, std::string(tr.tr("cli.write_stdout"))}, tr);
    }
    return code;
  }
  auto status = transform(doc.value(), opts);
  return status ? 0 : report_error(status.error(), tr);
}

}  // namespace
}  // namespace vellum::cli

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
#else
int main(int argc, char** argv) {
#endif
  vellum::i18n::Translator tr{vellum::i18n::detect_system_locale()};
  return vellum::cli::run_cli(
      argc, argv, [&](const auto& args) { return vellum::cli::run(args, tr); }, tr);
}
