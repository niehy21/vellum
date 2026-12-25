#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <span>
#include <string>
#include <utility>

#include "content_parser.hpp"

namespace vellum::content::detail {
namespace {

using Expansion = std::pair<std::string_view, std::string_view>;
constexpr Expansion kKeys[] = {{"BPC", "BitsPerComponent"},
                               {"CS", "ColorSpace"},
                               {"D", "Decode"},
                               {"DP", "DecodeParms"},
                               {"F", "Filter"},
                               {"H", "Height"},
                               {"I", "Interpolate"},
                               {"IM", "ImageMask"},
                               {"W", "Width"},
                               {"L", "Length"}};
constexpr Expansion kColors[] = {
    {"G", "DeviceGray"}, {"RGB", "DeviceRGB"}, {"CMYK", "DeviceCMYK"}, {"I", "Indexed"}};
constexpr Expansion kFilters[] = {{"AHx", "ASCIIHexDecode"}, {"A85", "ASCII85Decode"},
                                  {"LZW", "LZWDecode"},      {"Fl", "FlateDecode"},
                                  {"RL", "RunLengthDecode"}, {"CCF", "CCITTFaxDecode"},
                                  {"DCT", "DCTDecode"}};

std::string_view expand(std::string_view name, std::span<const Expansion> table) {
  for (const auto& [abbreviation, full] : table) {
    if (name == abbreviation) {
      return full;
    }
  }
  return name;
}

// Abbreviations are contextual. For example /I can be the Interpolate key
// or an Indexed color space, and a custom dictionary entry may contain /I.
void expand_value(std::string_view key, cos::CosObject& value) {
  if (key != "Filter" && key != "ColorSpace") {
    return;
  }
  const auto expand_name = [key](cos::CosObject& item) {
    if (const auto* name = item.as_name()) {
      auto full = key == "Filter" ? expand(name->value, kFilters) : expand(name->value, kColors);
      if (full != name->value) {
        item = cos::CosObject::make_name(std::string(full));
      }
    }
  };
  if (const auto* array = value.as_array()) {
    auto copy = *array;
    if (key == "Filter") {
      for (auto& item : copy.elements) {
        expand_name(item);
      }
    } else if (!copy.elements.empty()) {
      expand_name(copy.elements.front());
      // Only expand the base/alternate space. Colorant names are literal.
      if (const auto* family = copy.elements.front().as_name()) {
        if (family->value == "Indexed" && copy.elements.size() > 1) {
          expand_name(copy.elements[1]);
        } else if ((family->value == "Separation" || family->value == "DeviceN") &&
                   copy.elements.size() > 2) {
          expand_name(copy.elements[2]);
        }
      }
    }
    value = cos::CosObject::make_array(std::move(copy));
  } else {
    expand_name(value);
  }
}

Result<cos::CosDict> image_dict(cos::Parser& parser) {
  auto& lexer = parser.lexer();
  cos::CosDict dict;
  std::map<std::string, std::size_t> indices;
  for (std::size_t pairs = 0;; ++pairs) {
    auto key = lexer.next_token();
    if (!key) {
      return key.error();
    }
    const auto& token = key.value();
    if (token.kind == cos::TokenKind::Keyword && token.text == "ID") {
      return dict;
    }
    if (token.kind != cos::TokenKind::Name) {
      return Error{ErrorCode::SyntaxError, token.offset, "Expected inline image key or ID"};
    }
    if (pairs >= lexer.options().limits.max_container_elements) {
      return Error{ErrorCode::ContainerLimitExceeded, token.offset, "Too many inline image keys"};
    }
    auto first = lexer.next_token();
    if (!first) {
      return first.error();
    }
    auto value = parser.parse_direct_object(std::move(first.value()));
    if (!value) {
      return value.error();
    }
    std::string name(expand(token.text, kKeys));
    expand_value(name, value.value());
    const auto [it, added] = indices.emplace(name, dict.entries.size());
    if (added) {
      dict.entries.push_back({std::move(name), std::move(value.value())});
    } else {
      if (lexer.options().mode == ParseMode::Strict) {
        return Error{ErrorCode::SyntaxError, token.offset, "Duplicate inline image key"};
      }
      lexer.emit_diagnostic(token.offset, "Using the last value of a duplicate inline image key");
      dict.entries[it->second].value = std::move(value.value());
    }
  }
}

bool at_ei(ByteReader reader) {
  if (!reader.starts_with("EI") || reader.position() == 0) {
    return false;
  }
  const auto before = std::to_integer<std::uint8_t>(reader.data()[reader.position() - 1]);
  const auto after = reader.peek_at(2);
  return !cos::is_pdf_regular(before) && (!after || !cos::is_pdf_regular(*after));
}

// Only needed for ambiguous boundaries. Look ahead through a few instructions
// in case a plausible keyword precedes more binary data. Stop at BI to avoid
// recursion on crafted image payloads.
bool content_follows(ByteReader reader, const ParseOptions& options) {
  reader.skip(2);
  cos::Parser probe(reader, options);
  std::size_t operands = 0;
  std::size_t operators = 0;
  while (operators < 3) {
    auto next = probe.lexer().next_token();
    if (!next) {
      return false;
    }
    auto& token = next.value();
    if (token.kind == cos::TokenKind::Eof) {
      return operands == 0;
    }
    if (token.kind == cos::TokenKind::Keyword && token.text != "true" && token.text != "false" &&
        token.text != "null") {
      if (token.text == "BI") {
        return operands == 0;
      }
      if (!is_valid_operator(token.text)) {
        return false;
      }
      ++operators;
      operands = 0;
      continue;
    }
    if (operands >= options.limits.max_container_elements ||
        !probe.parse_direct_object(std::move(token))) {
      return false;
    }
    ++operands;
  }
  return true;
}

// A resource-named space has no component count here. Third-party codecs may
// also lack prefix support. Bound repeated work on forged marker candidates.
Result<std::size_t> scan_size(ByteReader reader, const ParseOptions& options,
                              const codec::ICodec* filter = nullptr,
                              const cos::CosDict* parms = nullptr) {
  const auto start = reader.position();
  constexpr std::size_t kMaxProbes = 32;
  std::size_t probes = 0;
  for (; reader.remaining() >= 2; reader.skip(1)) {
    if (!at_ei(reader)) {
      continue;
    }
    if (++probes > kMaxProbes) {
      return Error{ErrorCode::ContainerLimitExceeded, start, "Too many ambiguous EI markers"};
    }
    if (!content_follows(reader, options)) {
      continue;
    }
    auto size = reader.position() - start;
    if (size && cos::is_pdf_whitespace(
                    std::to_integer<std::uint8_t>(reader.data()[reader.position() - 1]))) {
      --size;
    }
    if (filter) {
      auto result = filter->decode(reader.data().subspan(start, size), parms, options.limits);
      if (!result) {
        if (result.error().code == ErrorCode::CodecError) {
          continue;
        }
        auto error = std::move(result).error();
        error.offset = start + std::min(size, error.offset);
        return error;
      }
      const auto max_bytes = options.limits.max_decompressed_bytes;
      const auto ratio = options.limits.max_expansion_ratio;
      const auto decoded = result.value().size();
      if (decoded > max_bytes || (ratio && size <= max_bytes / ratio && decoded > size * ratio)) {
        return Error{ErrorCode::DecompressionLimitExceeded, start, "Inline filter exceeded budget"};
      }
    }
    return size;
  }
  return Error{ErrorCode::SyntaxError, start, "Missing inline image EI"};
}

Result<std::size_t> raster_size(const cos::CosDict& dict, const cos::Lexer& lexer) {
  const auto offset = lexer.reader().position();
  const auto width = dict.get_int("Width").value_or(0);
  const auto height = dict.get_int("Height").value_or(0);
  const auto* mask = dict.get("ImageMask");
  const bool stencil = mask && mask->as_bool().value_or(false);
  const auto bits = dict.get_int("BitsPerComponent")
                        .value_or(stencil && !dict.contains("BitsPerComponent") ? 1 : 0);
  if ((mask && !mask->is_bool()) || width <= 0 || height <= 0 ||
      !std::in_range<std::size_t>(width) || !std::in_range<std::size_t>(height) ||
      (bits != 1 && bits != 2 && bits != 4 && bits != 8 && bits != 16) || (stencil && bits != 1)) {
    return Error{ErrorCode::SyntaxError, offset, "Invalid inline image dimensions or sample size"};
  }
  std::size_t channels = 1;
  if (!stencil) {
    const auto* space = dict.get("ColorSpace");
    const auto* array = space ? space->as_array() : nullptr;
    if (array && !array->elements.empty()) {
      space = &array->elements.front();
    }
    if (!space || !space->is_name()) {
      return Error{ErrorCode::SyntaxError, offset, "Expected inline image ColorSpace"};
    }
    const auto& name = space->as_name()->value;
    if (name == "DeviceRGB" || name == "CalRGB" || name == "Lab") {
      channels = 3;
    } else if (name == "DeviceCMYK") {
      channels = 4;
    } else if (name == "DeviceN" && array) {
      const auto* colors = array->elements.size() > 1 ? array->elements[1].as_array() : nullptr;
      if (!colors || colors->elements.empty() ||
          colors->elements.size() > std::numeric_limits<std::size_t>::max() / 16) {
        return Error{ErrorCode::SyntaxError, offset, "Invalid inline DeviceN colorants"};
      }
      channels = colors->elements.size();
    } else if (name != "DeviceGray" && name != "CalGray" && name != "Indexed" &&
               name != "Separation") {
      return scan_size(lexer.reader(), lexer.options());
    }
  }

  // Each scanline starts at a byte boundary, even for one-bit samples.
  const auto pixel_bits = channels * static_cast<std::size_t>(bits);
  const auto columns = static_cast<std::size_t>(width);
  const auto rows = static_cast<std::size_t>(height);
  if (columns > (std::numeric_limits<std::size_t>::max() - 7) / pixel_bits) {
    return Error{ErrorCode::InvalidStreamLength, offset, "Overflowing inline image row size"};
  }
  const auto stride = (columns * pixel_bits + 7) / 8;
  if (rows > lexer.options().limits.max_decompressed_bytes / stride) {
    return Error{ErrorCode::DecompressionLimitExceeded, offset, "Inline image exceeds byte limit"};
  }
  return rows * stride;
}

Result<std::size_t> image_size(const cos::CosDict& dict, const cos::Lexer& lexer,
                               const codec::CodecRegistry& codecs) {
  const auto& reader = lexer.reader();
  const auto start = reader.position();
  if (const auto* length = dict.get("Length")) {
    const auto count = length->as_int();
    if (!count || !std::in_range<std::size_t>(*count)) {
      return Error{ErrorCode::InvalidStreamLength, start, "Invalid inline image Length"};
    }
    return static_cast<std::size_t>(*count);
  }
  // Only the outermost filter determines the encoded extent. In particular
  // ASCII85 followed by DCT needs no JPEG decoder to locate the image.
  const auto* filter = dict.get("Filter");
  const auto* params = dict.get("DecodeParms");
  if (filter && filter->as_array()) {
    const auto& list = filter->as_array()->elements;
    if (!std::ranges::all_of(list, &cos::CosObject::is_name)) {
      return Error{ErrorCode::SyntaxError, start, "Expected inline image filter names"};
    }
    filter = list.empty() ? nullptr : &list.front();
  }
  if (!filter) {
    return raster_size(dict, lexer);
  }
  if (params && params->as_array()) {
    const auto& list = params->as_array()->elements;
    params = list.empty() ? nullptr : &list.front();
  }
  if (!filter->is_name() || (params && !params->is_null() && !params->is_dict())) {
    return Error{ErrorCode::SyntaxError, start, "Invalid inline image Filter or DecodeParms"};
  }
  const auto* parms = params ? params->as_dict() : nullptr;
  auto codec = codecs.find(filter->as_name()->value);
  if (codec) {
    // A fax stream without an end marker has no EOF inside a content stream.
    // Bound the probe by the image height when /Rows is absent or zero,
    // leaving the original dictionary unchanged for round-trip serialization.
    cos::CosDict fax;
    if (codec->name() == "CCITTFaxDecode" && parms) {
      const auto* eob = parms->get("EndOfBlock");
      const auto height = dict.get_int("Height").value_or(0);
      if (eob && eob->as_bool() == false && height > 0 &&
          (!parms->contains("Rows") || parms->get_int("Rows") == 0)) {
        fax = *parms;
        fax.set("Rows", cos::CosObject::make_int(height));
        parms = &fax;
      }
    }
    auto size =
        codec->probe_encoded_size(reader.data().subspan(start), parms, lexer.options().limits);
    if (size) {
      return size;
    }
    if (size.error().code != ErrorCode::NotImplemented) {
      auto error = std::move(size).error();
      error.offset = start + std::min(reader.remaining(), error.offset);
      return error;
    }
  }
  return scan_size(reader, lexer.options(), codec.get(), parms);
}

}  // namespace

Result<InlineImageData> parse_inline_image(cos::Parser& parser,
                                           const codec::CodecRegistry& codecs) {
  auto dict = image_dict(parser);
  if (!dict) {
    return dict.error();
  }
  auto& lexer = parser.lexer();
  auto& reader = lexer.reader();
  // Consume one separator (including CRLF as a single line ending).
  // Subsequent whitespace can be pixel data.
  const auto separator = reader.peek();
  if (!separator || !cos::is_pdf_whitespace(*separator)) {
    return Error{ErrorCode::SyntaxError, reader.position(), "Expected whitespace after ID"};
  }
  reader.skip(reader.starts_with("\r\n") ? 2 : 1);
  const auto size = image_size(dict.value(), lexer, codecs);
  if (!size) {
    return size.error();
  }
  const auto raw = reader.read_slice(size.value());
  if (!raw) {
    return Error{ErrorCode::InvalidStreamLength, reader.position(), "Truncated inline image"};
  }
  if (raw->size() > lexer.options().limits.max_decompressed_bytes) {
    return Error{ErrorCode::DecompressionLimitExceeded, reader.position(),
                 "Inline image too large"};
  }
  while (reader.peek() && cos::is_pdf_whitespace(*reader.peek())) {
    reader.skip(1);
  }
  if (!at_ei(reader)) {
    return Error{ErrorCode::SyntaxError, reader.position(), "Expected EI after inline image data"};
  }
  reader.skip(2);
  return InlineImageData{std::move(dict.value()), {raw->begin(), raw->end()}};
}

}  // namespace vellum::content::detail
