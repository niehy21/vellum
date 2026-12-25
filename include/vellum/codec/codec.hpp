#pragma once

/**
 * @file vellum/codec/codec.hpp
 * @ingroup vellum_codec
 * @brief Pluggable PDF stream codec interface, ImageInfo metadata, and CodecRegistry.
 */

#include <cstddef>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "vellum/core/result.hpp"
#include "vellum/cos/object.hpp"

namespace vellum::codec {

/// Optional description of a self-describing final image filter. Samples
/// are interleaved, packed MSB first per row, with opacity (if any) last.
struct ImageInfo {
  std::uint32_t width = 0, height = 0;
  unsigned channels = 0, bits = 0;
  unsigned alpha = 0;  // 1 straight, 2 premultiplied
  unsigned color_channels = 0;  // 0 when unspecified by the container
  std::vector<std::byte> icc;
};

/// Pluggable stream filter interface.
/// Core PDF logic stays zero-PDF-dependency while general-purpose codecs (e.g. zlib, libjpeg)
/// can be registered cleanly through this boundary.
class ICodec {
 public:
  virtual ~ICodec() = default;

  [[nodiscard]] virtual std::string_view name() const noexcept = 0;

  [[nodiscard]] virtual Result<std::vector<std::byte>> decode(
      std::span<const std::byte> input,
      const cos::CosDict* decode_parms,
      const SecurityLimits& limits) const = 0;

  [[nodiscard]] virtual Result<std::vector<std::byte>> decode_image(
      std::span<const std::byte> input, const cos::CosDict* parms,
      const SecurityLimits& limits, ImageInfo&) const {
    return decode(input, parms, limits);
  }

  /// Optional for self-terminating filters. Return the byte count through the
  /// first end-of-data marker, excluding any following input (e.g. PDF syntax).
  [[nodiscard]] virtual Result<std::size_t> probe_encoded_size(std::span<const std::byte>,
                                                               const cos::CosDict*,
                                                               const SecurityLimits&) const {
    return Error{ErrorCode::NotImplemented, 0, "Codec does not report encoded size"};
  }

  [[nodiscard]] virtual Result<std::vector<std::byte>> encode(
      std::span<const std::byte> input, const cos::CosDict* encode_parms) const {
    (void)input;
    (void)encode_parms;
    return Error{ErrorCode::NotImplemented, 0, "Codec encode is not implemented"};
  }
};

/// Non-global codec registry instance (zero global mutable state).
class CodecRegistry {
 public:
  /// Creates a registry populated with Vellum's built-in zero-dependency codecs
  /// (and optional compile-time plugins such as ZLIB FlateDecode when enabled).
  [[nodiscard]] static CodecRegistry create_default();

  void register_codec(std::shared_ptr<const ICodec> codec);
  void register_alias(std::string alias, std::string canonical_name);

  [[nodiscard]] std::shared_ptr<const ICodec> find(std::string_view name) const;

  /// Applies a single `/Filter` name or an array of `/Filter` names sequentially.
  /// A parameter array must have one dictionary or null per filter. The byte and
  /// expansion limits apply to each stage and to the entire chain.
  [[nodiscard]] Result<std::vector<std::byte>> decode_pipeline(
      std::span<const std::byte> input,
      const cos::CosObject& filter_obj,
      const cos::CosObject* decode_parms_obj,
      const SecurityLimits& limits, ImageInfo* image = nullptr) const;

  /// Encodes in reverse /Filter order, keeping parameters paired with their original filters.
  /// Limit each intermediate buffer when the filter chain comes from untrusted input.
  [[nodiscard]] Result<std::vector<std::byte>> encode_pipeline(
      std::span<const std::byte> input,
      const cos::CosObject& filter_obj,
      const cos::CosObject* encode_parms_obj = nullptr,
      std::size_t max_output_bytes = std::numeric_limits<std::size_t>::max()) const;

 private:
  std::unordered_map<std::string, std::shared_ptr<const ICodec>> codecs_;
  std::unordered_map<std::string, std::string> aliases_;
};

// Built-in zero-dependency codecs (ISO 32000-2 §7.4)
[[nodiscard]] std::shared_ptr<const ICodec> make_ascii_hex_codec();
[[nodiscard]] std::shared_ptr<const ICodec> make_ascii85_codec();
[[nodiscard]] std::shared_ptr<const ICodec> make_run_length_codec();
/// Pure C++20 implementation. A complete final block may omit Adler-32 entirely.
/// A partial checksum or a mismatch is a codec error.
[[nodiscard]] std::shared_ptr<const ICodec> make_flate_codec();
/// The encoder emits an initial Clear. A decoder also accepts a leading literal.
[[nodiscard]] std::shared_ptr<const ICodec> make_lzw_codec();
/// Decodes sequential and progressive JPEG to interleaved 8-bit samples.
/// Baseline encoding takes /Columns, /Rows, /Colors (1, 3 or 4), optional /ColorTransform
/// and /Quality (50..95, default 95). DCTEncode is an alias for encoder lookup.
[[nodiscard]] std::shared_ptr<const ICodec> make_dct_codec();
/// Group 3 and Group 4 fax. Rows are MSB-first and start on byte boundaries.
[[nodiscard]] std::shared_ptr<const ICodec> make_ccitt_fax_codec();
/// Embedded sequential JBIG2. The resolver supplies decoded JBIG2Globals as
/// a byte string. Output is packed MSB-first PDF gray (zero is black).
[[nodiscard]] std::shared_ptr<const ICodec> make_jbig2_codec();
/// JPEG 2000 Part 1 codestream or JP2 file, with palette and channel mapping.
[[nodiscard]] std::shared_ptr<const ICodec> make_jpx_codec();

#ifdef VELLUM_HAS_ZLIB
[[nodiscard]] std::shared_ptr<const ICodec> make_zlib_flate_codec();
#endif

}  // namespace vellum::codec
