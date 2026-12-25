#include <string>
#include <vector>

#include "codec_limits.hpp"
#include "vellum/codec/codec.hpp"

namespace vellum::codec {

CodecRegistry CodecRegistry::create_default() {
  CodecRegistry reg;
  reg.register_codec(make_ascii_hex_codec());
  reg.register_codec(make_ascii85_codec());
  reg.register_codec(make_run_length_codec());
  reg.register_codec(make_lzw_codec());
  reg.register_codec(make_dct_codec());
  reg.register_codec(make_ccitt_fax_codec());
  reg.register_codec(make_jbig2_codec());
  reg.register_codec(make_jpx_codec());

#ifdef VELLUM_HAS_ZLIB
  reg.register_codec(make_zlib_flate_codec());
#else
  reg.register_codec(make_flate_codec());
#endif

  // Standard PDF inline-image filter abbreviations (ISO 32000-2 Table 92)
  reg.register_alias("AHx", "ASCIIHexDecode");
  reg.register_alias("A85", "ASCII85Decode");
  reg.register_alias("RL", "RunLengthDecode");
  reg.register_alias("Fl", "FlateDecode");
  reg.register_alias("LZW", "LZWDecode");
  // Encoder lookup name only. PDF streams always use /Filter /DCTDecode.
  reg.register_alias("DCTEncode", "DCTDecode");
  reg.register_alias("DCT", "DCTDecode");
  reg.register_alias("CCF", "CCITTFaxDecode");
  return reg;
}

void CodecRegistry::register_codec(std::shared_ptr<const ICodec> codec) {
  if (!codec) {
    return;
  }
  codecs_[std::string(codec->name())] = std::move(codec);
}

void CodecRegistry::register_alias(std::string alias, std::string canonical_name) {
  aliases_[std::move(alias)] = std::move(canonical_name);
}

std::shared_ptr<const ICodec> CodecRegistry::find(std::string_view name) const {
  if (const auto it = codecs_.find(std::string(name)); it != codecs_.end()) {
    return it->second;
  }
  if (const auto alias_it = aliases_.find(std::string(name)); alias_it != aliases_.end()) {
    if (const auto it = codecs_.find(alias_it->second); it != codecs_.end()) {
      return it->second;
    }
  }
  return nullptr;
}

namespace {

// A decoder supplies limits. Encoding walks the same PDF filter list backwards.
Result<std::vector<std::byte>> apply_pipeline(
    const CodecRegistry& registry, std::span<const std::byte> input, const cos::CosObject& filters,
    const cos::CosObject* parms, const SecurityLimits* limits, std::size_t max_output_bytes,
    ImageInfo* image = nullptr) {
  if (image) {
    *image = {};
  }
  const auto* names = filters.as_array();
  if (!names && !filters.is_name()) {
    return Error{ErrorCode::SyntaxError, 0, "/Filter must be a Name or Array of Names"};
  }
  const auto count = names ? names->elements.size() : 1U;
  const auto* params = parms ? parms->as_array() : nullptr;
  if (params && params->elements.size() != count) {
    return Error{ErrorCode::SyntaxError, 0, "Filter and parameter arrays must have equal length"};
  }
  if (parms && !params && !parms->is_null() && (count != 1 || !parms->as_dict())) {
    return Error{ErrorCode::SyntaxError, 0, "Expected a parameter dictionary or array"};
  }

  // Bound all intermediate buffers against the original input as well as each
  // stage's own input, so repeated filters cannot multiply the permitted ratio.
  SecurityLimits budget;
  if (limits) {
    budget = *limits;
    budget.max_decompressed_bytes = detail::output_limit(input.size(), *limits);
  }
  if (count == 0) {
    if (input.size() > (limits ? budget.max_decompressed_bytes : max_output_bytes)) {
      return Error{ErrorCode::DecompressionLimitExceeded, 0, "Stream exceeds output budget"};
    }
    return std::vector<std::byte>(input.begin(), input.end());
  }

  std::vector<std::byte> current;
  for (std::size_t stage = 0; stage < count; ++stage) {
    const auto index = limits ? stage : count - 1 - stage;
    const auto* name = (names ? names->elements[index] : filters).as_name();
    if (!name) {
      return Error{ErrorCode::SyntaxError, index, "/Filter array contains non-Name element"};
    }
    const auto codec = registry.find(name->value);
    if (!codec) {
      return Error{ErrorCode::UnsupportedCodec, index, "Codec not registered: " + name->value};
    }
    const auto* param = params ? &params->elements[index] : parms;
    if (param && !param->is_null() && !param->as_dict()) {
      return Error{ErrorCode::SyntaxError, index, "Expected filter dictionary or null"};
    }
    const auto* dict = param ? param->as_dict() : nullptr;
    auto result = !limits                       ? codec->encode(input, dict)
                  : image && stage + 1 == count ? codec->decode_image(input, dict, budget, *image)
                                                : codec->decode(input, dict, budget);
    if (!result) {
      return result.error();
    }
    const auto limit = limits ? detail::output_limit(input.size(), budget) : max_output_bytes;
    if (result.value().size() > limit) {
      return Error{ErrorCode::DecompressionLimitExceeded, index, "Filter exceeded output budget"};
    }
    current = std::move(result.value());
    input = current;
  }
  return current;
}

}  // namespace

Result<std::vector<std::byte>> CodecRegistry::decode_pipeline(
    std::span<const std::byte> input, const cos::CosObject& filter_obj,
    const cos::CosObject* decode_parms_obj, const SecurityLimits& limits, ImageInfo* image) const {
  return apply_pipeline(*this, input, filter_obj, decode_parms_obj, &limits,
                        limits.max_decompressed_bytes, image);
}

Result<std::vector<std::byte>> CodecRegistry::encode_pipeline(
    std::span<const std::byte> input, const cos::CosObject& filter_obj,
    const cos::CosObject* encode_parms_obj, std::size_t max_output_bytes) const {
  return apply_pipeline(*this, input, filter_obj, encode_parms_obj, nullptr, max_output_bytes);
}

}  // namespace vellum::codec
