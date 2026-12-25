#pragma once

/**
 * @file vellum/core/result.hpp
 * @ingroup vellum_core
 * @brief ErrorCode, Diagnostic, SecurityLimits, ParseOptions, and Result<T> error-handling primitives.
 */

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

namespace vellum {

enum class ErrorCode {
  None = 0,
  IoError,
  InvalidHeader,
  UnexpectedEof,
  LexError,
  SyntaxError,
  InvalidStreamLength,
  NestingDepthExceeded,
  ContainerLimitExceeded,
  StringLimitExceeded,
  DecompressionLimitExceeded,
  CycleDetected,
  UnsupportedCodec,
  CodecError,
  NotFound,
  NotImplemented,
  AuthenticationFailed,
  UnsupportedEncryption,
};

constexpr std::string_view error_code_name(ErrorCode code) noexcept {
  switch (code) {
    case ErrorCode::None:
      return "None";
    case ErrorCode::IoError:
      return "IoError";
    case ErrorCode::InvalidHeader:
      return "InvalidHeader";
    case ErrorCode::UnexpectedEof:
      return "UnexpectedEof";
    case ErrorCode::LexError:
      return "LexError";
    case ErrorCode::SyntaxError:
      return "SyntaxError";
    case ErrorCode::InvalidStreamLength:
      return "InvalidStreamLength";
    case ErrorCode::NestingDepthExceeded:
      return "NestingDepthExceeded";
    case ErrorCode::ContainerLimitExceeded:
      return "ContainerLimitExceeded";
    case ErrorCode::StringLimitExceeded:
      return "StringLimitExceeded";
    case ErrorCode::DecompressionLimitExceeded:
      return "DecompressionLimitExceeded";
    case ErrorCode::CycleDetected:
      return "CycleDetected";
    case ErrorCode::UnsupportedCodec:
      return "UnsupportedCodec";
    case ErrorCode::CodecError:
      return "CodecError";
    case ErrorCode::NotFound:
      return "NotFound";
    case ErrorCode::NotImplemented:
      return "NotImplemented";
    case ErrorCode::AuthenticationFailed:
      return "AuthenticationFailed";
    case ErrorCode::UnsupportedEncryption:
      return "UnsupportedEncryption";
  }
  return "Unknown";
}

struct Error {
  ErrorCode code = ErrorCode::None;
  std::size_t offset = 0;
  std::string message;
};

struct Diagnostic {
  std::size_t offset = 0;
  std::string message;
};

enum class ParseMode {
  Strict,
  Lenient,
};

struct SecurityLimits {
  std::size_t max_nesting_depth = 64;
  std::size_t max_indirect_hops = 32;
  std::size_t max_decompressed_bytes = 256ULL * 1024ULL * 1024ULL;
  // Allow even uniform Deflate streams (~1032:1). The byte cap still applies.
  std::size_t max_expansion_ratio = 2048;
  std::size_t max_object_count = 10'000'000;
  std::size_t max_string_bytes = 64ULL * 1024ULL * 1024ULL;
  std::size_t max_container_elements = 1'000'000;
  std::size_t max_content_ops = 5'000'000;
  std::size_t max_pattern_tiles = 100'000;  // Aggregate across all pattern paints on one page.
  std::size_t max_mesh_triangles = 1'000'000;  // Includes subdivided Coons and tensor patches.
  std::size_t max_jpx_dimension = 1'048'576;
  std::size_t max_jpx_tiles = 65'535;
  std::size_t max_jpx_components = 4;
  std::size_t max_jpx_levels = 32;
  std::size_t max_jpx_codeblock_samples = 4096;
  // Peak live storage for packet metadata, entropy data and tile synthesis.
  std::size_t max_jpx_work_bytes = 512ULL * 1024 * 1024;
};

struct ParseOptions {
  ParseMode mode = ParseMode::Lenient;
  SecurityLimits limits{};
  // Consumed at document open. Empty attempts the empty password.
  std::string password{};
};

template <typename T>
class Result {
  static_assert(!std::is_same_v<std::remove_cvref_t<T>, Error>,
                "Result<Error> is invalid; use Result<void> or a distinct value type.");

 public:
  Result(T value) : storage_(std::move(value)) {}
  Result(Error error) : storage_(std::move(error)) {}

  [[nodiscard]] static Result ok(T value) { return Result(std::move(value)); }
  [[nodiscard]] static Result err(Error error) { return Result(std::move(error)); }

  [[nodiscard]] bool has_value() const noexcept { return std::holds_alternative<T>(storage_); }
  [[nodiscard]] explicit operator bool() const noexcept { return has_value(); }

  [[nodiscard]] T& value() & { return std::get<T>(storage_); }
  [[nodiscard]] const T& value() const& { return std::get<T>(storage_); }
  [[nodiscard]] T&& value() && { return std::get<T>(std::move(storage_)); }

  [[nodiscard]] const Error& error() const& { return std::get<Error>(storage_); }
  [[nodiscard]] Error&& error() && { return std::get<Error>(std::move(storage_)); }

  [[nodiscard]] T value_or(T fallback) const& {
    return has_value() ? std::get<T>(storage_) : std::move(fallback);
  }

 private:
  std::variant<T, Error> storage_;
};

template <>
class Result<void> {
 public:
  Result() = default;
  Result(Error error) : error_(std::move(error)) {}

  [[nodiscard]] static Result ok() { return Result(); }
  [[nodiscard]] static Result err(Error error) { return Result(std::move(error)); }

  [[nodiscard]] bool has_value() const noexcept { return !error_.has_value(); }
  [[nodiscard]] explicit operator bool() const noexcept { return has_value(); }

  [[nodiscard]] const Error& error() const& { return *error_; }
  [[nodiscard]] Error&& error() && { return std::move(*error_); }

 private:
  std::optional<Error> error_;
};

}  // namespace vellum
