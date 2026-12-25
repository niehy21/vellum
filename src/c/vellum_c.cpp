#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../common/files.hpp"
#include "vellum/c/vellum.h"
#include "vellum/content/layout.hpp"
#include "vellum/content/redactor.hpp"
#include "vellum/doc/acroform.hpp"
#include "vellum/doc/json_codec.hpp"
#include "vellum/doc/linearize.hpp"
#include "vellum/doc/pages.hpp"
#include "vellum/doc/pdfa.hpp"
#include "vellum/render/rasterizer.hpp"
#include "vellum/render/svg_backend.hpp"

struct vellum_doc {
  vellum::doc::Document document;
};

namespace {

using namespace vellum;
using Status = vellum_status_t;
using Bytes = std::vector<std::byte>;

// The ABI numbers are fixed even if the C++ enum changes in a future release.
static_assert(static_cast<Status>(ErrorCode::None) == VELLUM_OK);
static_assert(static_cast<Status>(ErrorCode::IoError) == VELLUM_ERR_IO);
static_assert(static_cast<Status>(ErrorCode::InvalidHeader) == VELLUM_ERR_INVALID_HEADER);
static_assert(static_cast<Status>(ErrorCode::UnexpectedEof) == VELLUM_ERR_UNEXPECTED_EOF);
static_assert(static_cast<Status>(ErrorCode::LexError) == VELLUM_ERR_LEX);
static_assert(static_cast<Status>(ErrorCode::SyntaxError) == VELLUM_ERR_SYNTAX);
static_assert(static_cast<Status>(ErrorCode::InvalidStreamLength) ==
              VELLUM_ERR_INVALID_STREAM_LENGTH);
static_assert(static_cast<Status>(ErrorCode::NestingDepthExceeded) ==
              VELLUM_ERR_NESTING_DEPTH_EXCEEDED);
static_assert(static_cast<Status>(ErrorCode::ContainerLimitExceeded) ==
              VELLUM_ERR_CONTAINER_LIMIT_EXCEEDED);
static_assert(static_cast<Status>(ErrorCode::StringLimitExceeded) ==
              VELLUM_ERR_STRING_LIMIT_EXCEEDED);
static_assert(static_cast<Status>(ErrorCode::DecompressionLimitExceeded) ==
              VELLUM_ERR_DECOMPRESSION_LIMIT_EXCEEDED);
static_assert(static_cast<Status>(ErrorCode::CycleDetected) == VELLUM_ERR_CYCLE_DETECTED);
static_assert(static_cast<Status>(ErrorCode::UnsupportedCodec) == VELLUM_ERR_UNSUPPORTED_CODEC);
static_assert(static_cast<Status>(ErrorCode::CodecError) == VELLUM_ERR_CODEC);
static_assert(static_cast<Status>(ErrorCode::NotFound) == VELLUM_ERR_NOT_FOUND);
static_assert(static_cast<Status>(ErrorCode::NotImplemented) == VELLUM_ERR_NOT_IMPLEMENTED);
static_assert(static_cast<Status>(ErrorCode::AuthenticationFailed) ==
              VELLUM_ERR_AUTHENTICATION_FAILED);
static_assert(static_cast<Status>(ErrorCode::UnsupportedEncryption) ==
              VELLUM_ERR_UNSUPPORTED_ENCRYPTION);

// Also used inside catch blocks: even failure to copy the diagnostic must be safe.
Status fail(vellum_error_t* error, Status code, std::string_view message,
            size_t offset = 0) noexcept {
  if (error) {
    auto* copy = static_cast<char*>(std::malloc(message.size() + 1));
    if (copy) {
      std::memcpy(copy, message.data(), message.size());
      copy[message.size()] = '\0';
    }
    *error = {code, offset, copy};
  }
  return code;
}

Status fail(vellum_error_t* error, const Error& reason) noexcept {
  return fail(error, static_cast<Status>(reason.code), reason.message, reason.offset);
}

template <typename Operation>
Status guarded(vellum_error_t* error, Operation operation) noexcept {
  if (error) {
    *error = {};
  }
  try {
    return operation();
  } catch (const std::bad_alloc&) {
    return fail(error, VELLUM_ERR_OOM, "Out of memory");
  } catch (const std::filesystem::filesystem_error&) {
    return fail(error, VELLUM_ERR_IO, "File system error");
  } catch (...) {
    return fail(error, VELLUM_ERR_INTERNAL, "Unexpected exception in Vellum");
  }
}

void transfer(vellum_doc_t*& out, doc::Document&& document) {
  out = new vellum_doc{std::move(document)};
}

void transfer(size_t& out, size_t count) {
  out = count;
}

template <typename Data>
void transfer(vellum_buffer_t& out, const Data& bytes) {
  static_assert(sizeof(typename Data::value_type) == 1);
  if (bytes.size() == std::numeric_limits<size_t>::max()) {
    throw std::bad_alloc{};
  }
  auto* data = new uint8_t[bytes.size() + 1];
  if (!bytes.empty()) {
    std::memcpy(data, bytes.data(), bytes.size());
  }
  data[bytes.size()] = 0;
  out = {data, bytes.size()};
}

void transfer(vellum_pixmap_t& out, const render::Pixmap& pixels) {
  auto* data = new uint8_t[pixels.rgba.size()];
  std::memcpy(data, pixels.rgba.data(), pixels.rgba.size());
  out = {pixels.width, pixels.height, data, pixels.rgba.size()};
}

// Only publish a result after both the engine operation and allocation succeeded.
template <typename T, typename Operation>
Status output(T* out, vellum_error_t* error, bool valid, const char* problem,
              Operation operation) noexcept {
  return guarded(error, [&]() -> Status {
    if (!out) {
      return fail(error, VELLUM_ERR_INVALID_ARG, "Missing output pointer");
    }
    *out = {};
    if (!valid) {
      return fail(error, VELLUM_ERR_INVALID_ARG, problem);
    }
    auto result = operation();
    if (!result) {
      return fail(error, result.error());
    }
    transfer(*out, std::move(result).value());
    return VELLUM_OK;
  });
}

Result<doc::Document> open_pdf(Bytes bytes, const char* password) {
  ParseOptions options;
  if (password) {
    options.password = password;
  }
  return doc::Document::open_copy(std::move(bytes), std::move(options));
}

template <typename Extract>
Status extract(const vellum_doc_t* handle, int32_t page, vellum_buffer_t* out,
               vellum_error_t* error, Extract operation) noexcept {
  return output(out, error, handle && page >= -1, "Expected document and page >= -1", [&] {
    size_t index = 0;
    std::span<const size_t> selection;
    if (page >= 0) {
      index = static_cast<size_t>(page);
      selection = {&index, 1};
    }
    return operation(handle->document, selection, content::ExtractOptions{});
  });
}

bool valid_raster(const vellum_doc_t* handle, int32_t page, double dpi) noexcept {
  return handle && page >= 0 && std::isfinite(dpi) && dpi > 0;
}

template <typename Report>
Result<std::string> json(const doc::Document& document, const Report& report) {
  return core::write_json(doc::report_json(report), -1, document.limits());
}

bool flag(int32_t value) noexcept {
  return value == 0 || value == 1;
}

bool encrypting(const vellum_write_options_t& o) noexcept {
  return o.encrypt_bits != 0 || o.user_password || o.owner_password;
}

bool valid_options(const vellum_write_options_t* opts) noexcept {
  if (!opts) {
    return true;
  }
  const auto& o = *opts;
  if (!flag(o.classic) || !flag(o.objstm) || !flag(o.compress) || !flag(o.uncompress) ||
      !flag(o.qdf) || !flag(o.linearize) || !flag(o.decrypt)) {
    return false;
  }
  if ((o.classic && o.objstm) || (o.compress && o.uncompress) ||
      (o.qdf && (o.objstm || o.compress)) || (o.decrypt && encrypting(o))) {
    return false;
  }
  return o.encrypt_bits == 0 || o.encrypt_bits == 40 || o.encrypt_bits == 128 ||
         o.encrypt_bits == 256;
}

Result<Bytes> write_pdf(const doc::Document& document, const vellum_write_options_t* opts) {
  doc::WriteOptions options;
  if (opts) {
    if (opts->classic) {
      options.object_streams = doc::ObjectStreamMode::Disable;
    } else if (opts->objstm) {
      options.object_streams = doc::ObjectStreamMode::Generate;
    }
    if (opts->compress) {
      options.stream_compression = doc::StreamCompressionMode::Compress;
    } else if (opts->uncompress) {
      options.stream_compression = doc::StreamCompressionMode::Uncompress;
    }
    options.qdf_mode = opts->qdf != 0;
    options.linearize = opts->linearize != 0;
    options.decrypt = opts->decrypt != 0;
    if (encrypting(*opts)) {
      auto& security = options.encrypt.emplace();
      security.key_bits = opts->encrypt_bits ? opts->encrypt_bits : 256;
      security.user_password = opts->user_password ? opts->user_password : "";
      security.owner_password = opts->owner_password ? opts->owner_password : "";
    }
  }
  return doc::Writer::write(document, options);
}

}  // namespace

extern "C" {

const char* vellum_version(void) noexcept {
  return VELLUM_VERSION;
}

void vellum_error_free(vellum_error_t* error) noexcept {
  if (error) {
    std::free(error->message);
    *error = {};
  }
}

void vellum_buffer_free(vellum_buffer_t* buffer) noexcept {
  if (buffer) {
    delete[] buffer->data;
    *buffer = {};
  }
}

void vellum_pixmap_free(vellum_pixmap_t* pixmap) noexcept {
  if (pixmap) {
    delete[] pixmap->rgba;
    *pixmap = {};
  }
}

vellum_write_options_t vellum_write_options_default(void) noexcept {
  return {};
}

Status vellum_doc_open_file(const char* path, const char* password, vellum_doc_t** out,
                            vellum_error_t* error) noexcept {
  return output(out, error, path && *path, "Expected a nonempty file path",
                [&]() -> Result<doc::Document> {
                  auto bytes = files::read_file_bytes(path);
                  if (!bytes) {
                    return bytes.error();
                  }
                  return open_pdf(std::move(bytes).value(), password);
                });
}

Status vellum_doc_open_memory(const uint8_t* data, size_t size, const char* password,
                              vellum_doc_t** out, vellum_error_t* error) noexcept {
  return output(out, error, data && size && size <= Bytes{}.max_size(), "Invalid input buffer",
                [&] {
                  Bytes bytes(size);
                  std::memcpy(bytes.data(), data, size);
                  return open_pdf(std::move(bytes), password);
                });
}

void vellum_doc_close(vellum_doc_t* handle) noexcept {
  delete handle;
}

Status vellum_doc_page_count(const vellum_doc_t* handle, size_t* out,
                             vellum_error_t* error) noexcept {
  return output(out, error, handle, "Missing document",
                [&] { return doc::page_count(handle->document); });
}

int vellum_doc_is_encrypted(const vellum_doc_t* handle) noexcept {
  return handle && handle->document.is_encrypted();
}

Status vellum_doc_extract_text(const vellum_doc_t* handle, int32_t page, vellum_buffer_t* out,
                               vellum_error_t* error) noexcept {
  return extract(handle, page, out, error, content::extract_text);
}

Status vellum_doc_extract_markdown(const vellum_doc_t* handle, int32_t page, vellum_buffer_t* out,
                                   vellum_error_t* error) noexcept {
  return extract(handle, page, out, error, content::extract_markdown);
}

Status vellum_doc_extract_text_json(const vellum_doc_t* handle, int32_t page, vellum_buffer_t* out,
                                    vellum_error_t* error) noexcept {
  return extract(handle, page, out, error, [](const auto& document, auto selection, auto options) {
    return content::extract_text_json(document, selection, options, -1);
  });
}

Status vellum_doc_render_page_pixmap(const vellum_doc_t* handle, int32_t page, double dpi,
                                     vellum_pixmap_t* out, vellum_error_t* error) noexcept {
  return output(out, error, valid_raster(handle, page, dpi),
                "Expected document, nonnegative page and positive finite DPI", [&] {
                  return render::render_page_pixmap(handle->document, static_cast<size_t>(page),
                                                    {.dpi = dpi});
                });
}

Status vellum_doc_render_page_png(const vellum_doc_t* handle, int32_t page, double dpi,
                                  vellum_buffer_t* out, vellum_error_t* error) noexcept {
  return output(out, error, valid_raster(handle, page, dpi),
                "Expected document, nonnegative page and positive finite DPI", [&] {
                  return render::render_page_png(handle->document, static_cast<size_t>(page),
                                                 {.dpi = dpi});
                });
}

Status vellum_doc_render_page_svg(const vellum_doc_t* handle, int32_t page, vellum_buffer_t* out,
                                  vellum_error_t* error) noexcept {
  return output(out, error, handle && page >= 0, "Expected document and nonnegative page", [&] {
    return render::render_page_svg(handle->document, static_cast<size_t>(page));
  });
}

Status vellum_doc_check_json(const vellum_doc_t* handle, vellum_buffer_t* out,
                             vellum_error_t* error) noexcept {
  return output(out, error, handle, "Missing document",
                [&] { return json(handle->document, doc::Checker::check(handle->document)); });
}

Status vellum_doc_check_linearization_json(const vellum_doc_t* handle, vellum_buffer_t* out,
                                           vellum_error_t* error) noexcept {
  return output(out, error, handle, "Missing document",
                [&] { return json(handle->document, doc::Linearizer::inspect(handle->document)); });
}

Status vellum_doc_check_pdfa_json(const vellum_doc_t* handle, int32_t level, vellum_buffer_t* out,
                                  vellum_error_t* error) noexcept {
  return output(out, error, handle && (level == VELLUM_PDFA_1B || level == VELLUM_PDFA_2B),
                "Expected document and PDF/A level 1b or 2b", [&] {
                  const auto target =
                      level == VELLUM_PDFA_1B ? doc::PdfALevel::PdfA_1b : doc::PdfALevel::PdfA_2b;
                  return json(handle->document, doc::PdfAChecker::check(handle->document, target));
                });
}

Status vellum_doc_verify_signatures_json(const vellum_doc_t* handle, vellum_buffer_t* out,
                                         vellum_error_t* error) noexcept {
  return output(out, error, handle, "Missing document",
                [&] { return doc::signatures_json(handle->document); });
}

Status vellum_doc_redact(vellum_doc_t* handle, int32_t page, double x0, double y0, double x1,
                         double y1, vellum_error_t* error) noexcept {
  return guarded(error, [&]() -> Status {
    if (!handle || page < 0 || !std::isfinite(x0) || !std::isfinite(y0) || !std::isfinite(x1) ||
        !std::isfinite(y1) || x0 >= x1 || y0 >= y1) {
      return fail(error, VELLUM_ERR_INVALID_ARG, "Invalid document, page or redaction bounds");
    }
    const content::RedactionRegion region{static_cast<size_t>(page), {x0, y0, x1, y1}};
    auto result = content::Redactor::redact(handle->document, {&region, 1});
    return result ? Status{VELLUM_OK} : fail(error, result.error());
  });
}

Status vellum_doc_rotate_page(vellum_doc_t* handle, int32_t page, int32_t angle, int32_t relative,
                              vellum_error_t* error) noexcept {
  return guarded(error, [&]() -> Status {
    if (!handle || page < 0 || angle % 90 != 0 || !flag(relative)) {
      return fail(error, VELLUM_ERR_INVALID_ARG, "Invalid document, page or rotation");
    }
    auto result =
        doc::rotate_page(handle->document, static_cast<size_t>(page), angle, relative != 0);
    return result ? Status{VELLUM_OK} : fail(error, result.error());
  });
}

Status vellum_doc_flatten_forms(vellum_doc_t* handle, size_t* out, vellum_error_t* error) noexcept {
  return output(out, error, handle, "Missing document",
                [&] { return doc::flatten_forms(handle->document); });
}

Status vellum_doc_save_file(const vellum_doc_t* handle, const char* path,
                            const vellum_write_options_t* opts, vellum_error_t* error) noexcept {
  return guarded(error, [&]() -> Status {
    if (!handle || !path || !*path || !valid_options(opts)) {
      return fail(error, VELLUM_ERR_INVALID_ARG, "Invalid document, path or write options");
    }
    auto pdf = write_pdf(handle->document, opts);
    if (!pdf) {
      return fail(error, pdf.error());
    }
    auto result = files::save(files::native_path(path), pdf.value(), true);
    return result ? Status{VELLUM_OK} : fail(error, result.error());
  });
}

Status vellum_doc_save_memory(const vellum_doc_t* handle, const vellum_write_options_t* opts,
                              vellum_buffer_t* out, vellum_error_t* error) noexcept {
  return output(out, error, handle && valid_options(opts), "Invalid document or write options",
                [&] { return write_pdf(handle->document, opts); });
}

}  // extern "C"
