#pragma once

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "vellum/content/extractor.hpp"
#include "vellum/content/redactor.hpp"
#include "vellum/doc/json_codec.hpp"
#include "vellum/doc/optimizer.hpp"
#include "vellum/doc/signature.hpp"
#include "vellum/doc/stamping.hpp"
#include "vellum/doc/writer.hpp"
#include "vellum/i18n/i18n.hpp"

namespace vellum::cli {

// Views borrow argv throughout the command. Group options are local to their
// own terminating "--", so e.g. a stamp's page ranges can't leak into a merge.
struct Selection {
  std::string_view path, range;
};

struct Stamp {
  bool underlay = false;
  std::string_view path, to, repeat;
  std::optional<std::string_view> from;
};

struct Attachment {
  std::string_view path, key, filename, mimetype, description;  // Empty path removes the key.
};

struct Signing {
  std::string_view cert, key, reason, location, signer, pfx, password_file, store_id, seal;
  bool rsa_pss = false;
  std::optional<crypto::DigestAlgorithm> digest;
  doc::SignatureAppearance appearance;
  bool visible = false;
  std::string_view subfilter = "adbe.pkcs7.detached";
};

struct StampEdit {
  std::variant<doc::WatermarkOptions, doc::HeaderFooterOptions, doc::BatesOptions> settings;
  std::string_view image_path;
};

struct Options {
  ParseOptions parse;
  doc::WriteOptions write;
  doc::JsonExportOptions json;
  content::ExtractOptions extract;
  std::size_t render_page = 0;  // One-based for both SVG and PNG.
  bool render_png = false;
  std::optional<double> dpi;
  bool transparent = false;
  std::string_view extract_range;
  std::string_view inspect, attachment_key;
  std::uint32_t number = 0;
  std::string_view input, output, create_json, update_json;
  std::string_view conversion;
  std::vector<std::string_view> images;
  bool native_images = false;
  std::string_view fill_form;
  bool flatten_forms = false;
  bool apply_redactions = false;
  std::vector<content::RedactionRegion> redactions;
  bool empty = false;
  bool incremental = false;
  bool replace_input = false;
  bool coalesce = false;
  std::size_t split = 0;
  std::vector<Selection> selections;
  std::vector<std::string_view> rotations;
  std::vector<Stamp> stamps;
  std::vector<Attachment> attachments;
  std::optional<Signing> signing;
  std::string_view trust_anchors;
  bool os_trust = false;
  std::vector<StampEdit> stamp_edits;
  std::string_view comparison, diff_png;
  bool optimize = false;
  bool optimizer_options = false;
  bool object_stream_mode_specified = false;
  doc::OptimizeOptions optimizer;
  i18n::Translator tr;

  Error usage_error(std::string_view key, std::initializer_list<std::string_view> args = {}) const {
    return {ErrorCode::SyntaxError, 0, tr.tr_fmt(key, args)};
  }
};

template <class T>
bool decimal(std::string_view text, T& result) {
  if (text.empty()) {
    return false;
  }
  const auto* end = text.data() + text.size();
  const auto [ptr, error] = std::from_chars(text.data(), end, result);
  return error == std::errc{} && ptr == end;
}

using Arguments = std::span<const std::string_view>;

inline std::string_view take(Arguments& args) {
  auto value = args.front();
  args = args.subspan(1);
  return value;
}

// Grouped options require '='. Keep any additional '=' characters verbatim.
inline std::pair<std::string_view, std::string_view> assignment(std::string_view arg) {
  const auto equal = arg.find('=');
  if (equal == arg.npos) {
    return {};
  }
  return {arg.substr(0, equal), arg.substr(equal + 1)};
}

inline bool looks_like_range(std::string_view token) {
  if (token.ends_with(":odd") || token.ends_with(":even")) {
    token = token.substr(0, token.find(':'));
  }
  return !token.empty() && token.find_first_not_of("0123456789rzx,-") == token.npos;
}

inline bool parse_rgb(std::string_view value, std::array<double, 3>& rgb) {
  for (std::size_t i = 0; i < rgb.size(); ++i) {
    const auto comma = value.find(',');
    if ((comma == value.npos) != (i == 2) || !decimal(value.substr(0, comma), rgb[i]) ||
        !std::isfinite(rgb[i]) || rgb[i] < 0 || rgb[i] > 1) {
      return false;
    }
    if (comma != value.npos) {
      value.remove_prefix(comma + 1);
    }
  }
  return true;
}

inline constexpr std::array<std::string_view, 7> positions{
    "top-left",      "top-center",   "top-right", "bottom-left",
    "bottom-center", "bottom-right", "center"};

template <class T>
bool stamp_setting(T& settings, std::string_view key, std::string_view value) {
  const auto number = [&](double& field) { return decimal(value, field) && std::isfinite(field); };
  if (key == "--font") {
    const auto builtin = doc::builtin_font_names();
    settings.font.kind = std::ranges::find(builtin, value) == builtin.end()
                             ? doc::FontKind::System
                             : doc::FontKind::Builtin;
    settings.font.name = value;
    return !value.empty();
  }
  if (key == "--font-size") {
    return number(settings.font_size) && settings.font_size > 0;
  }
  if (key == "--margin-x") {
    return number(settings.margin_x) && settings.margin_x >= 0;
  }
  if (key == "--margin-y") {
    return number(settings.margin_y) && settings.margin_y >= 0;
  }
  if (key == "--color") {
    return parse_rgb(value, settings.color_rgb);
  }
  if (key == "--page-range") {
    if (value.empty() || !settings.page_range.empty()) {
      return false;
    }
    settings.page_range = value;
    return true;
  }
  if constexpr (std::is_same_v<T, doc::HeaderFooterOptions>) {
    if (key == "--date" || key == "--filename") {
      (key == "--date" ? settings.date : settings.filename) = value;
      return true;
    }
    const auto found = std::ranges::find(positions, key.substr(2));
    if (found != positions.end() && *found != "center") {
      settings.slots[static_cast<std::size_t>(found - positions.begin())] = value;
      return true;
    }
  } else {
    if (key == "--position") {
      auto found = std::ranges::find(positions, value);
      if (found == positions.end() ||
          (std::is_same_v<T, doc::BatesOptions> && value.ends_with("center"))) {
        return false;
      }
      settings.position = static_cast<doc::StampPosition>(found - positions.begin());
      return true;
    }
  }
  if constexpr (std::is_same_v<T, doc::WatermarkOptions>) {
    if (key == "--text") {
      if (!settings.text.empty()) {
        return false;
      }
      settings.text = value;
      return !value.empty();
    }
    if (key == "--opacity") {
      return number(settings.opacity) && settings.opacity >= 0 && settings.opacity <= 1;
    }
    if (key == "--angle") {
      return number(settings.angle);
    }
    if (key == "--scale") {
      return number(settings.scale) && settings.scale > 0;
    }
    if (key == "--order" && (value == "underlay" || value == "overlay")) {
      settings.order = value == "underlay" ? doc::StampOrder::Underlay : doc::StampOrder::Overlay;
      return true;
    }
  }
  if constexpr (std::is_same_v<T, doc::BatesOptions>) {
    if (key == "--start" || key == "--start-number") {
      return decimal(value, settings.start_number);
    }
    if (key == "--digits") {
      return decimal(value, settings.digits) && settings.digits > 0;
    }
    if (key == "--prefix" || key == "--suffix") {
      (key == "--prefix" ? settings.prefix : settings.suffix) = value;
      return true;
    }
  }
  return false;
}

// The following options belong to just one stamp, allowing several independent
// ranges and styles in one invocation. A terminating "--" is optional.
inline Result<void> parse_stamp_edit(Options& opts, std::string_view arg, Arguments& args) {
  const auto equal = arg.find('=');
  const auto action = arg.substr(0, equal);
  const auto initial = assignment(arg).second;
  auto& edit = opts.stamp_edits.emplace_back();
  if (action == "--bates") {
    edit.settings.emplace<doc::BatesOptions>().prefix = initial;
  } else if (action == "--header-footer") {
    edit.settings.emplace<doc::HeaderFooterOptions>();
  } else if (action == "--watermark-image") {
    edit.image_path = initial;
  } else {
    std::get<doc::WatermarkOptions>(edit.settings).text =
        equal == arg.npos && !args.empty() && !args.front().starts_with("--") ? take(args)
                                                                              : initial;
  }
  while (!args.empty()) {
    const auto next = args.front();
    if (next == "--") {
      take(args);
      break;
    }
    auto* watermark = std::get_if<doc::WatermarkOptions>(&edit.settings);
    if (watermark && (next == "--tiled" || next == "--tile")) {
      watermark->tiled = true;
      take(args);
      continue;
    }
    const auto key = next.substr(0, next.find('='));
    constexpr std::array fields{"--font",     "--font-size", "--color",        "--margin-x",
                                "--margin-y", "--position",  "--page-range",   "--text",
                                "--image",    "--scale",     "--opacity",      "--order",
                                "--angle",    "--start",     "--start-number", "--prefix",
                                "--suffix",   "--digits",    "--date",         "--filename"};
    if (std::ranges::find(fields, key) == fields.end() &&
        !(key.starts_with("--") &&
          std::ranges::find(positions, key.substr(2)) != positions.end())) {
      break;
    }
    take(args);
    std::string_view value;
    if (next.find('=') != next.npos) {
      value = assignment(next).second;
    } else if (!args.empty() && !args.front().starts_with("--")) {
      value = take(args);
    } else {
      return opts.usage_error("cli.error.missing_value", {key});
    }
    if (watermark && key == "--image" && !value.empty() && edit.image_path.empty()) {
      edit.image_path = value;
    } else if (!std::visit([&](auto& settings) { return stamp_setting(settings, key, value); },
                           edit.settings)) {
      return opts.usage_error("cli.error.stamp_option", {next});
    }
  }
  if (auto* wm = std::get_if<doc::WatermarkOptions>(&edit.settings);
      wm && wm->text.empty() == edit.image_path.empty()) {
    return opts.usage_error("cli.error.watermark");
  }
  if (auto* header = std::get_if<doc::HeaderFooterOptions>(&edit.settings);
      header && std::ranges::all_of(header->slots, &std::string::empty)) {
    return opts.usage_error("cli.error.header_footer");
  }
  return {};
}

inline Result<void> parse_redactions(Options& opts, std::string_view value) {
  for (;;) {
    const auto separator = value.find(';');
    auto spec = value.substr(0, separator);
    auto number = [&](auto& target, char delimiter) {
      const auto pos = spec.find(delimiter);
      if (pos == spec.npos || !decimal(spec.substr(0, pos), target)) {
        return false;
      }
      spec.remove_prefix(pos + 1);
      return true;
    };
    content::RedactionRegion region;
    auto& box = region.area;
    if (!number(region.page_index, ':') || !region.page_index || !number(box.x0, ',') ||
        !number(box.y0, ',') || !number(box.x1, ',') || !decimal(spec, box.y1) ||
        !std::isfinite(box.width()) || !std::isfinite(box.height()) || box.empty()) {
      return opts.usage_error("cli.error.redaction");
    }
    --region.page_index;
    if (opts.redactions.size() >= opts.parse.limits.max_container_elements) {
      return opts.usage_error("cli.error.many_regions");
    }
    opts.redactions.push_back(std::move(region));
    if (separator == value.npos) {
      return {};
    }
    value.remove_prefix(separator + 1);
  }
}

inline bool signature_rect(std::string_view value, doc::SignatureAppearance& seal) {
  auto comma = value.find(',');
  if (comma == value.npos || !decimal(value.substr(0, comma), seal.page_index) || !seal.page_index)
    return false;
  --seal.page_index;
  value.remove_prefix(comma + 1);
  for (std::size_t i = 0; i < seal.rect.size(); ++i) {
    comma = value.find(',');
    if ((comma == value.npos) != (i == 3) || !decimal(value.substr(0, comma), seal.rect[i]) ||
        !std::isfinite(seal.rect[i]))
      return false;
    if (comma != value.npos)
      value.remove_prefix(comma + 1);
  }
  return seal.rect[0] < seal.rect[2] && seal.rect[1] < seal.rect[3];
}

inline bool ink_stroke(std::string_view value, doc::SignatureAppearance& seal) {
  auto& stroke = seal.strokes.emplace_back();
  for (;;) {
    const auto end = value.find(';');
    const auto point = value.substr(0, end);
    const auto comma = point.find(',');
    auto& xy = stroke.emplace_back();
    if (comma == point.npos || !decimal(point.substr(0, comma), xy[0]) ||
        !decimal(point.substr(comma + 1), xy[1]) ||
        !std::ranges::all_of(xy, [](double v) { return v >= 0 && v <= 1; }))
      return false;
    if (end == value.npos)
      return true;
    value.remove_prefix(end + 1);
  }
}

inline Result<void> parse_group(Options& opts, std::string_view name, Arguments& args) {
  const auto end = std::ranges::find(args, "--");
  if (end == args.end()) {
    return opts.usage_error("cli.error.terminator", {name});
  }
  Arguments group(args.begin(), end);
  args = args.subspan(group.size() + 1);
  if (name == "--sign-pdf") {
    if (opts.signing) {
      return opts.usage_error("cli.error.one_sign");
    }
    auto& sign = opts.signing.emplace();
    for (auto arg : group) {
      const auto [field, value] = assignment(arg);
      if (field == "--cert" && !value.empty() && sign.cert.empty()) {
        sign.cert = value;
      } else if (field == "--key" && !value.empty() && sign.key.empty()) {
        sign.key = value;
      } else if ((field == "--pfx" || field == "--pkcs12") && sign.pfx.empty() && !value.empty()) {
        sign.pfx = value;
      } else if (field == "--pfx-password-file" && !value.empty()) {
        sign.password_file = value;
      } else if (field == "--store-id" && !value.empty()) {
        sign.store_id = value;
      } else if (arg == "--rsa-pss") {
        sign.rsa_pss = true;
      } else if (field == "--digest" && !sign.digest) {
        if (value == "sha256")
          sign.digest = crypto::DigestAlgorithm::Sha256;
        else if (value == "sha384")
          sign.digest = crypto::DigestAlgorithm::Sha384;
        else if (value == "sha512")
          sign.digest = crypto::DigestAlgorithm::Sha512;
        else
          return opts.usage_error("cli.error.sign_option", {arg});
      } else if (field == "--visible" && !sign.visible && signature_rect(value, sign.appearance)) {
        sign.visible = true;
      } else if (field == "--seal" && !value.empty()) {
        sign.seal = value;
      } else if (field == "--ink" && ink_stroke(value, sign.appearance)) {
        continue;
      } else if (field == "--ink-color" && parse_rgb(value, sign.appearance.ink_color)) {
        continue;
      } else if (field == "--reason") {
        sign.reason = value;
      } else if (field == "--location") {
        sign.location = value;
      } else if (field == "--signer") {
        sign.signer = value;
      } else if (field == "--subfilter" && !value.empty()) {
        sign.subfilter = value;
      } else {
        return opts.usage_error("cli.error.sign_option", {arg});
      }
    }
    if (sign.cert.empty() != sign.key.empty() ||
        int(!sign.key.empty()) + int(!sign.pfx.empty()) + int(!sign.store_id.empty()) != 1 ||
        (!sign.password_file.empty() && sign.pfx.empty()) ||
        ((!sign.seal.empty() || !sign.appearance.strokes.empty()) && !sign.visible) ||
        (!sign.seal.empty() && !sign.appearance.strokes.empty())) {
      return opts.usage_error("cli.error.sign_syntax");
    }
    return {};
  }
  if (name == "--encrypt") {
    if (group.size() < 3 || opts.write.encrypt) {
      return opts.usage_error("cli.error.encrypt_syntax");
    }
    auto& enc = opts.write.encrypt.emplace();
    enc.user_password = take(group);
    enc.owner_password = take(group);
    if (!decimal(take(group), enc.key_bits) ||
        (enc.key_bits != 40 && enc.key_bits != 128 && enc.key_bits != 256)) {
      return opts.usage_error("cli.error.key_length");
    }
    enc.use_aes = enc.key_bits != 40;
    for (auto arg : group) {
      if (arg == "--use-aes=y" || arg == "--use-aes=n") {
        enc.use_aes = arg.ends_with('y');
      } else if (arg == "--encrypt-metadata=y" || arg == "--encrypt-metadata=n") {
        enc.encrypt_metadata = arg.ends_with('y');
      } else {
        return opts.usage_error("cli.error.encrypt_option");
      }
    }
    if ((enc.key_bits == 40 && enc.use_aes) || (enc.key_bits == 256 && !enc.use_aes)) {
      return opts.usage_error("cli.error.cipher");
    }
    return {};
  }
  if (group.empty() || group.front().empty() || group.front().starts_with("--")) {
    return opts.usage_error("cli.error.missing_file", {name});
  }
  if (name == "--pages") {
    while (!group.empty()) {
      auto& selection = opts.selections.emplace_back();
      selection.path = take(group);
      if (selection.path.empty() || selection.path.starts_with("--")) {
        return opts.usage_error("cli.error.pages");
      }
      if (!group.empty() && looks_like_range(group.front())) {
        selection.range = take(group);
      }
    }
  } else if (name == "--add-attachment") {
    auto& file = opts.attachments.emplace_back();
    file.path = take(group);
    for (auto arg : group) {
      const auto [field, value] = assignment(arg);
      if (field == "--key" && !value.empty()) {
        file.key = value;
      } else if (field == "--filename" && !value.empty()) {
        file.filename = value;
      } else if (field == "--mimetype") {
        file.mimetype = value;
      } else if (field == "--description") {
        file.description = value;
      } else {
        return opts.usage_error("cli.error.attachment_option", {arg});
      }
    }
  } else {
    auto& stamp = opts.stamps.emplace_back();
    stamp.path = take(group);
    stamp.underlay = name == "--underlay";
    for (auto arg : group) {
      const auto [field, value] = assignment(arg);
      if (field == "--from") {
        stamp.from = value;
      } else if (field == "--to" && !value.empty()) {
        stamp.to = value;
      } else if (field == "--repeat" && !value.empty()) {
        stamp.repeat = value;
      } else {
        return opts.usage_error("cli.error.stamp_option", {arg});
      }
    }
    if (stamp.from && stamp.from->empty() && stamp.repeat.empty()) {
      return opts.usage_error("cli.error.repeat");
    }
  }
  return {};
}

inline bool starts_group(std::string_view arg) {
  return arg == "--pages" || arg == "--encrypt" || arg == "--overlay" || arg == "--underlay" ||
         arg == "--add-attachment" || arg == "--sign-pdf";
}

// Resolve top-level language flags before diagnostics and help. A group may
// contain arbitrary values (including a password spelled "--lang=ja").
inline bool select_language(Arguments args, i18n::Translator& tr,
                            std::vector<std::string_view>& remaining) {
  bool grouped = false;
  while (!args.empty()) {
    const auto arg = take(args);
    if (!grouped && (arg == "--lang" || arg.starts_with("--lang="))) {
      if (arg == "--lang" && args.empty()) {
        return false;
      }
      const auto locale = i18n::parse_locale(arg == "--lang" ? take(args) : assignment(arg).second);
      if (!locale) {
        return false;
      }
      tr.set_locale(*locale);
    } else {
      grouped = grouped ? arg != "--" : starts_group(arg);
      remaining.push_back(arg);
    }
  }
  return true;
}

inline Result<void> parse_transform(Options& opts, std::string_view arg, Arguments& args) {
  if (starts_group(arg)) {
    return parse_group(opts, arg, args);
  }
  const auto [field, value] = assignment(arg);
  if (arg == "--watermark" || field == "--watermark" || field == "--watermark-image" ||
      arg == "--header-footer" || arg == "--bates" || field == "--bates") {
    return parse_stamp_edit(opts, arg, args);
  } else if (arg == "--optimize") {
    opts.optimize = true;
  } else if (arg == "--strip-metadata") {
    opts.optimizer_options = opts.optimizer.strip_metadata = true;
  } else if (arg == "--strip-thumbnails") {
    opts.optimizer_options = opts.optimizer.strip_thumbnails = true;
  } else if (arg == "--strip-piece-info") {
    opts.optimizer_options = opts.optimizer.strip_piece_info = true;
  } else if (arg == "--no-deduplicate") {
    opts.optimizer_options = true;
    opts.optimizer.deduplicate = false;
  } else if (arg == "--no-gc") {
    opts.optimizer_options = true;
    opts.optimizer.garbage_collect = false;
  } else if (arg == "--jpeg") {
    opts.optimizer_options = opts.optimizer.jpeg = true;
  } else if (field == "--object-streams" &&
             (value == "preserve" || value == "generate" || value == "disable")) {
    opts.object_stream_mode_specified = true;
    opts.write.object_streams = value == "preserve"   ? doc::ObjectStreamMode::Preserve
                                : value == "generate" ? doc::ObjectStreamMode::Generate
                                                      : doc::ObjectStreamMode::Disable;
  } else if (arg == "--compress-streams=y") {
    opts.write.stream_compression = doc::StreamCompressionMode::Compress;
  } else if (arg == "--compress-streams=n") {
    opts.write.stream_compression = doc::StreamCompressionMode::Uncompress;
  } else if (arg == "--qdf") {
    opts.write.qdf_mode = true;
  } else if (arg == "--linearize") {
    opts.write.linearize = true;
  } else if (arg == "--decrypt") {
    opts.write.decrypt = true;
  } else if (arg == "--incremental") {
    opts.incremental = true;
  } else if (arg == "--replace-input") {
    opts.replace_input = true;
  } else if (arg == "--coalesce-contents") {
    opts.coalesce = true;
  } else if (arg == "--flatten-forms") {
    opts.flatten_forms = true;
  } else if (arg == "--apply-redactions") {
    opts.apply_redactions = true;
  } else if (arg == "--split-pages") {
    opts.split = 1;
  } else if (field == "--split-pages") {
    if (!decimal(value, opts.split) || !opts.split) {
      return opts.usage_error("cli.error.split_size");
    }
  } else if (field == "--rotate") {
    opts.rotations.push_back(value);
  } else {
    return opts.usage_error("cli.error.unknown", {arg});
  }
  return {};
}

inline bool is_text_inspection(std::string_view mode) {
  return mode == "--extract-text" || mode == "--extract-text-json" || mode == "--extract-markdown";
}

inline Result<Options> parse_options(Arguments args, i18n::Translator tr) {
  Options opts;
  opts.tr = tr;
  std::vector<std::string_view> files;
  bool transform = false;
  bool edit = false;
  bool json_stream_data = false;
  bool separate_page = false;
  while (!args.empty()) {
    const auto arg = take(args);
    const auto equal = arg.find('=');
    const auto name = arg.substr(0, equal);
    // Bare --pages still opens an assembly group terminated by "--".
    const bool extract_range = name == "--page-range" || name == "--extract-pages" ||
                               (name == "--pages" && equal != arg.npos);
    std::string_view value;
    if (name == "--password" || name == "--trust-anchors" || name == "--create-from-json" ||
        name == "--update-from-json" || name == "--show-attachment" || name == "--show-object" ||
        name == "--remove-attachment" || name == "--json-stream-data" || name == "--fill-form" ||
        name == "--redact" || name == "--dpi" || name == "--diff-png" ||
        name == "--max-image-dpi" || name == "--jpeg-quality" || extract_range) {
      if (equal != arg.npos) {
        value = arg.substr(equal + 1);
      } else if (!args.empty() && !args.front().starts_with("--")) {
        value = take(args);
      } else {
        return opts.usage_error("cli.error.missing_value", {name});
      }
      if (value.empty() && name != "--password") {
        return opts.usage_error("cli.error.empty_value", {name});
      }
    }
    if (!arg.starts_with("--")) {
      if (arg.empty()) {
        return opts.usage_error("cli.error.empty_file");
      }
      files.push_back(arg);
    } else if (arg == "--from-images" || arg == "--from-images=native" ||
               arg == "--from-markdown" || arg == "--from-html" || arg == "--export-html" ||
               arg == "--export-docx" || arg == "--export-xlsx" || arg == "--convert-pdfa=2b" ||
               arg == "--auto-tag") {
      if (!opts.conversion.empty())
        return opts.usage_error("cli.error.conversion");
      opts.conversion = name;
      opts.native_images = arg == "--from-images=native";
    } else if (arg == "--empty") {
      opts.empty = true;
    } else if (name == "--trust-anchors") {
      opts.trust_anchors = value;
    } else if (arg == "--os-trust") {
      opts.os_trust = true;
    } else if (name == "--password") {
      opts.parse.password = value;
    } else if (name == "--render-svg" || name == "--render-png") {
      if (opts.render_page) {
        return opts.usage_error("cli.error.one_render");
      }
      opts.render_png = name == "--render-png";
      opts.render_page = 1;
      separate_page = equal == arg.npos && files.empty();
      if (equal != arg.npos &&
          (!decimal(arg.substr(equal + 1), opts.render_page) || !opts.render_page)) {
        return opts.usage_error("cli.error.page_number", {name});
      }
    } else if (name == "--dpi") {
      double dpi = 0;
      if (opts.dpi || !decimal(value, dpi) || !std::isfinite(dpi) || dpi <= 0) {
        return opts.usage_error("cli.error.dpi");
      }
      opts.dpi = dpi;
    } else if (name == "--diff-png") {
      if (!opts.diff_png.empty()) {
        return opts.usage_error("cli.error.diff");
      }
      opts.diff_png = value;
    } else if (arg == "--transparent") {
      opts.transparent = true;
    } else if (name == "--create-from-json") {
      opts.create_json = value;
    } else if (extract_range) {
      if (!opts.extract_range.empty()) {
        return opts.usage_error("cli.error.one_range");
      }
      opts.extract_range = value;
    } else if (arg == "--include-invisible-text") {
      opts.extract.include_invisible_text = true;
    } else if (name == "--json-stream-data") {
      json_stream_data = true;
      if (value == "inline") {
        opts.json.stream_data = doc::StreamDataMode::Inline;
      } else if (value == "decoded") {
        opts.json.stream_data = doc::StreamDataMode::Decoded;
      } else if (value == "none") {
        opts.json.stream_data = doc::StreamDataMode::None;
      } else {
        return opts.usage_error("cli.error.stream_mode");
      }
    } else if (arg == "--check" || arg == "--check-linearization" || arg == "--show-xref" ||
               arg == "--show-encryption" || arg == "--show-npages" || arg == "--show-pages" ||
               arg == "--json" || arg == "--list-attachments" || name == "--show-object" ||
               name == "--show-attachment" || arg == "--list-fields" || is_text_inspection(arg) ||
               arg == "--verify-signatures" || name == "--check-pdfa" || arg == "--diff" ||
               arg == "--list-layers") {
      if (!opts.inspect.empty()) {
        return opts.usage_error("cli.error.one_inspection");
      }
      opts.inspect = name;
      if (name == "--check-pdfa") {
        if (arg != "--check-pdfa=1b" && arg != "--check-pdfa=2b") {
          return opts.usage_error("cli.error.pdfa");
        }
        opts.inspect = arg;
      }
      if (name == "--show-object" && (!decimal(value, opts.number) || !opts.number)) {
        return opts.usage_error("cli.error.object_number");
      }
      if (name == "--show-attachment") {
        opts.attachment_key = value;
      }
    } else {
      transform = true;
      if (arg != "--sign-pdf" && arg != "--replace-input" && arg != "--incremental") {
        edit = true;
      }
      if (name == "--max-image-dpi") {
        opts.optimizer_options = true;
        if (!decimal(value, opts.optimizer.max_image_dpi) || opts.optimizer.max_image_dpi < 0) {
          return opts.usage_error("cli.error.image_dpi");
        }
      } else if (name == "--jpeg-quality") {
        opts.optimizer_options = true;
        opts.optimizer.jpeg = true;
        auto& quality = opts.optimizer.jpeg_quality;
        if (!decimal(value, quality) || quality < 50 || quality > 95) {
          return opts.usage_error("cli.error.jpeg_quality");
        }
      } else if (name == "--update-from-json") {
        opts.update_json = value;
      } else if (name == "--fill-form") {
        if (!opts.fill_form.empty()) {
          return opts.usage_error("cli.error.one_form");
        }
        opts.fill_form = value;
      } else if (name == "--redact") {
        auto status = parse_redactions(opts, value);
        if (!status) {
          return status.error();
        }
      } else if (name == "--remove-attachment") {
        opts.attachments.emplace_back().key = value;
      } else {
        auto status = parse_transform(opts, arg, args);
        if (!status) {
          return status.error();
        }
      }
    }
  }

  if ((opts.os_trust || !opts.trust_anchors.empty()) && opts.inspect != "--verify-signatures")
    return opts.usage_error("cli.error.sign_option", {"--verify-signatures"});
  if (json_stream_data) {
    if (!opts.inspect.empty() && opts.inspect != "--json") {
      return opts.usage_error("cli.error.requires_json");
    }
    opts.inspect = "--json";
  }
  const bool diff = opts.inspect == "--diff";
  if (!opts.extract_range.empty() && !opts.stamp_edits.empty()) {
    for (auto& edit_request : opts.stamp_edits) {
      std::visit(
          [&](auto& settings) {
            if (settings.page_range.empty()) {
              settings.page_range = opts.extract_range;
            }
          },
          edit_request.settings);
    }
  }
  if ((!opts.extract_range.empty() && !diff && opts.stamp_edits.empty() &&
       !is_text_inspection(opts.inspect)) ||
      (opts.extract.include_invisible_text && !is_text_inspection(opts.inspect))) {
    return opts.usage_error("cli.error.requires_extract");
  }
  const bool new_document = opts.empty || !opts.create_json.empty();
  if (!opts.conversion.empty()) {
    if (transform || new_document || opts.render_page || !opts.inspect.empty())
      return opts.usage_error("cli.error.conversion");
    if (opts.conversion == "--from-images" && files.size() >= 2) {
      opts.images.assign(files.begin(), files.end() - 1);
      files.erase(files.begin() + 1, files.end() - 1);
    }
  }
  if (((opts.dpi && !diff) || opts.transparent) && !opts.render_png) {
    return opts.usage_error("cli.error.requires_png");
  }
  if (diff) {
    if (!new_document && files.size() == 3 && opts.diff_png.empty()) {
      opts.diff_png = files.back();
      files.pop_back();
    }
    if (new_document || files.size() != 2) {
      return opts.usage_error("cli.error.diff");
    }
    opts.comparison = files.back();
    files.pop_back();
  } else if (!opts.diff_png.empty()) {
    return opts.usage_error("cli.error.diff");
  }
  if (!opts.optimize && opts.optimizer_options) {
    return opts.usage_error("cli.error.requires_optimize");
  }
  if (opts.optimize) {
    if (opts.object_stream_mode_specified &&
        opts.write.object_streams == doc::ObjectStreamMode::Preserve) {
      return opts.usage_error("cli.error.optimize_streams");
    }
    if (opts.incremental || opts.write.linearize || opts.write.qdf_mode || opts.write.encrypt ||
        opts.write.decrypt ||
        opts.write.stream_compression == doc::StreamCompressionMode::Uncompress || opts.split) {
      return opts.usage_error("cli.error.optimize_write");
    }
    opts.optimizer.object_streams = opts.write.object_streams != doc::ObjectStreamMode::Disable;
  }
  if (opts.render_page && (new_document || transform || !opts.inspect.empty())) {
    return opts.usage_error("cli.error.requires_render_files");
  }
  // Also accept PAGE INPUT OUTPUT with options interspersed. Leave two
  // positional arguments alone, even for numeric filenames.
  if (separate_page && files.size() == 3) {
    if (!decimal(files.front(), opts.render_page) || !opts.render_page) {
      return opts.usage_error("cli.error.render_page");
    }
    files.erase(files.begin());
  }
  if (!opts.inspect.empty() && transform) {
    return opts.usage_error("cli.error.inspect_write");
  }
  if (opts.signing && (edit || new_document)) {
    return opts.usage_error("cli.error.requires_sign_file");
  }
  if (opts.replace_input && (new_document || opts.split)) {
    return opts.usage_error("cli.error.requires_replace_files");
  }
  if (opts.incremental && (opts.apply_redactions || !opts.redactions.empty())) {
    return opts.usage_error("cli.error.rewrite");
  }
  if (opts.incremental &&
      (new_document || opts.split || !opts.selections.empty() || opts.write.linearize ||
       opts.write.qdf_mode || opts.write.encrypt || opts.write.decrypt ||
       opts.write.object_streams != doc::ObjectStreamMode::Preserve)) {
    return opts.usage_error("cli.error.incremental");
  }
  if (opts.write.encrypt && opts.write.decrypt) {
    return opts.usage_error("cli.error.conflict");
  }
  const bool output = opts.inspect.empty() && !opts.replace_input;
  if (files.size() != std::size_t(!new_document) + std::size_t(output)) {
    return opts.usage_error("cli.error.file_count");
  }
  if (!new_document) {
    opts.input = files.front();
  }
  if (output) {
    opts.output = files.back();
  }
  return opts;
}

}  // namespace vellum::cli
