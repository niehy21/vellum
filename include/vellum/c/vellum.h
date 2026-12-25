/**
 * @file vellum/c/vellum.h
 * @ingroup vellum_c_api
 * @brief C99 binary-stable ABI for opening, inspecting, editing, rendering, and saving PDFs.
 */

#ifndef VELLUM_C_VELLUM_H
#define VELLUM_C_VELLUM_H

#include <stddef.h>
#include <stdint.h>

#if defined(VELLUM_C_STATIC)
#define VELLUM_C_API
#elif defined(_WIN32)
#if defined(VELLUM_C_BUILD)
#define VELLUM_C_API __declspec(dllexport)
#else
#define VELLUM_C_API __declspec(dllimport)
#endif
#elif defined(__GNUC__) || defined(__clang__)
#define VELLUM_C_API __attribute__((visibility("default")))
#else
#define VELLUM_C_API
#endif

#ifdef __cplusplus
#define VELLUM_C_NOEXCEPT noexcept
extern "C" {
#else
#define VELLUM_C_NOEXCEPT
#endif

/* Fixed-width status, independent of the compiler's enum representation. */
typedef int32_t vellum_status_t;
enum {
  VELLUM_OK = 0,
  VELLUM_ERR_IO = 1,
  VELLUM_ERR_INVALID_HEADER = 2,
  VELLUM_ERR_UNEXPECTED_EOF = 3,
  VELLUM_ERR_LEX = 4,
  VELLUM_ERR_SYNTAX = 5,
  VELLUM_ERR_INVALID_STREAM_LENGTH = 6,
  VELLUM_ERR_NESTING_DEPTH_EXCEEDED = 7,
  VELLUM_ERR_CONTAINER_LIMIT_EXCEEDED = 8,
  VELLUM_ERR_STRING_LIMIT_EXCEEDED = 9,
  VELLUM_ERR_DECOMPRESSION_LIMIT_EXCEEDED = 10,
  VELLUM_ERR_CYCLE_DETECTED = 11,
  VELLUM_ERR_UNSUPPORTED_CODEC = 12,
  VELLUM_ERR_CODEC = 13,
  VELLUM_ERR_NOT_FOUND = 14,
  VELLUM_ERR_NOT_IMPLEMENTED = 15,
  VELLUM_ERR_AUTHENTICATION_FAILED = 16,
  VELLUM_ERR_UNSUPPORTED_ENCRYPTION = 17,
  VELLUM_ERR_OOM = 100,
  VELLUM_ERR_INVALID_ARG = 101,
  VELLUM_ERR_INTERNAL = 102
};

typedef struct vellum_doc vellum_doc_t;

typedef struct {
  vellum_status_t code;
  size_t offset;
  char* message; /* NUL-terminated, may be NULL on allocation failure. */
} vellum_error_t;

typedef struct {
  uint8_t* data; /* Extra trailing NUL excluded from size. May contain embedded NULs. */
  size_t size;
} vellum_buffer_t;

typedef struct {
  uint32_t width;
  uint32_t height;
  uint8_t* rgba; /* Top row first, straight RGBA8, no row padding. */
  size_t rgba_size;
} vellum_pixmap_t;

/* All flags are 0 or 1. Defaults preserve packing, compression and encryption.
 * Passwords are borrowed during save. A non-NULL password enables encryption
 * (256 bits by default). An empty owner password uses the user password. */
typedef struct {
  int32_t classic;
  int32_t objstm;
  int32_t compress;
  int32_t uncompress;
  int32_t qdf;
  int32_t linearize;
  int32_t decrypt;
  int32_t encrypt_bits; /* 0 (default), 40, 128 or 256 */
  const char* user_password;
  const char* owner_password;
} vellum_write_options_t;

/* out_error is always optional. Outputs are overwritten, including on failure.
 * Free owned results before reusing their slots. Free functions accept NULL
 * and clear the supplied struct. The version string is borrowed for life. */
VELLUM_C_API const char* vellum_version(void) VELLUM_C_NOEXCEPT;
VELLUM_C_API void vellum_error_free(vellum_error_t* error) VELLUM_C_NOEXCEPT;
VELLUM_C_API void vellum_buffer_free(vellum_buffer_t* buffer) VELLUM_C_NOEXCEPT;
VELLUM_C_API void vellum_pixmap_free(vellum_pixmap_t* pixmap) VELLUM_C_NOEXCEPT;

/* Paths are UTF-8. NULL password tries the empty password. Memory input is
 * copied. Serialize calls on the same document, including close. */
VELLUM_C_API vellum_status_t vellum_doc_open_file(
    const char* path, const char* password, vellum_doc_t** out_doc,
    vellum_error_t* out_error) VELLUM_C_NOEXCEPT;
VELLUM_C_API vellum_status_t vellum_doc_open_memory(
    const uint8_t* data, size_t size, const char* password, vellum_doc_t** out_doc,
    vellum_error_t* out_error) VELLUM_C_NOEXCEPT;
VELLUM_C_API void vellum_doc_close(vellum_doc_t* doc) VELLUM_C_NOEXCEPT;
VELLUM_C_API vellum_status_t vellum_doc_page_count(
    const vellum_doc_t* doc, size_t* out_count, vellum_error_t* out_error) VELLUM_C_NOEXCEPT;
VELLUM_C_API int vellum_doc_is_encrypted(const vellum_doc_t* doc) VELLUM_C_NOEXCEPT;

/* Page indices are zero-based. Only extraction accepts -1 for all pages.
 * Text, Markdown, SVG and JSON buffers contain UTF-8. */
VELLUM_C_API vellum_status_t vellum_doc_extract_text(
    const vellum_doc_t* doc, int32_t page, vellum_buffer_t* out_buf,
    vellum_error_t* out_error) VELLUM_C_NOEXCEPT;
VELLUM_C_API vellum_status_t vellum_doc_extract_markdown(
    const vellum_doc_t* doc, int32_t page, vellum_buffer_t* out_buf,
    vellum_error_t* out_error) VELLUM_C_NOEXCEPT;
VELLUM_C_API vellum_status_t vellum_doc_extract_text_json(
    const vellum_doc_t* doc, int32_t page, vellum_buffer_t* out_buf,
    vellum_error_t* out_error) VELLUM_C_NOEXCEPT;
VELLUM_C_API vellum_status_t vellum_doc_render_page_pixmap(
    const vellum_doc_t* doc, int32_t page, double dpi, vellum_pixmap_t* out_pixmap,
    vellum_error_t* out_error) VELLUM_C_NOEXCEPT;
VELLUM_C_API vellum_status_t vellum_doc_render_page_png(
    const vellum_doc_t* doc, int32_t page, double dpi, vellum_buffer_t* out_buf,
    vellum_error_t* out_error) VELLUM_C_NOEXCEPT;
VELLUM_C_API vellum_status_t vellum_doc_render_page_svg(
    const vellum_doc_t* doc, int32_t page, vellum_buffer_t* out_buf,
    vellum_error_t* out_error) VELLUM_C_NOEXCEPT;

/* A successful call returns the report even when the checks fail. */
enum { VELLUM_PDFA_1B = 1, VELLUM_PDFA_2B = 2 };
VELLUM_C_API vellum_status_t vellum_doc_check_json(
    const vellum_doc_t* doc, vellum_buffer_t* out_buf, vellum_error_t* out_error) VELLUM_C_NOEXCEPT;
VELLUM_C_API vellum_status_t vellum_doc_check_linearization_json(
    const vellum_doc_t* doc, vellum_buffer_t* out_buf, vellum_error_t* out_error) VELLUM_C_NOEXCEPT;
VELLUM_C_API vellum_status_t vellum_doc_check_pdfa_json(
    const vellum_doc_t* doc, int32_t level, vellum_buffer_t* out_buf,
    vellum_error_t* out_error) VELLUM_C_NOEXCEPT;
VELLUM_C_API vellum_status_t vellum_doc_verify_signatures_json(
    const vellum_doc_t* doc, vellum_buffer_t* out_buf, vellum_error_t* out_error) VELLUM_C_NOEXCEPT;

/* Redaction uses visual points from the rotated crop box's top left, Y down.
 * Rotation is clockwise in degrees, in multiples of 90. */
VELLUM_C_API vellum_status_t vellum_doc_redact(
    vellum_doc_t* doc, int32_t page, double x0, double y0, double x1, double y1,
    vellum_error_t* out_error) VELLUM_C_NOEXCEPT;
VELLUM_C_API vellum_status_t vellum_doc_rotate_page(
    vellum_doc_t* doc, int32_t page, int32_t angle, int32_t relative,
    vellum_error_t* out_error) VELLUM_C_NOEXCEPT;
VELLUM_C_API vellum_status_t vellum_doc_flatten_forms(
    vellum_doc_t* doc, size_t* out_count, vellum_error_t* out_error) VELLUM_C_NOEXCEPT;

/* Full rewrites with garbage collection. NULL options use the defaults. */
VELLUM_C_API vellum_write_options_t vellum_write_options_default(void) VELLUM_C_NOEXCEPT;
VELLUM_C_API vellum_status_t vellum_doc_save_file(
    const vellum_doc_t* doc, const char* path, const vellum_write_options_t* opts,
    vellum_error_t* out_error) VELLUM_C_NOEXCEPT;
VELLUM_C_API vellum_status_t vellum_doc_save_memory(
    const vellum_doc_t* doc, const vellum_write_options_t* opts, vellum_buffer_t* out_buf,
    vellum_error_t* out_error) VELLUM_C_NOEXCEPT;

#ifdef __cplusplus
}
#endif
#undef VELLUM_C_NOEXCEPT
#endif /* VELLUM_C_VELLUM_H */
