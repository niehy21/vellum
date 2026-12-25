#include "vellum_wasm.hpp"

#include <cstdlib>

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#define VELLUM_WASM_EXPORT EMSCRIPTEN_KEEPALIVE
// The JavaScript example reads these two structures from wasm32 linear memory.
static_assert(sizeof(vellum_buffer_t) == 8 && offsetof(vellum_buffer_t, size) == 4);
static_assert(sizeof(vellum_error_t) == 12 && offsetof(vellum_error_t, offset) == 4 &&
              offsetof(vellum_error_t, message) == 8);
#else
#define VELLUM_WASM_EXPORT
#endif

namespace {

template <typename Operation, typename... Args>
vellum_status_t run(const uint8_t* data, size_t size, const char* password, vellum_buffer_t* out,
                    vellum_error_t* error, Operation operation, Args... args) noexcept {
  vellum_doc_t* doc = nullptr;
  const auto status = vellum_doc_open_memory(data, size, password, &doc, error);
  if (status != VELLUM_OK) {
    if (out) {
      *out = {};
    }
    return status;
  }
  const auto result = operation(doc, args..., out, error);
  vellum_doc_close(doc);
  return result;
}

}  // namespace

extern "C" {

VELLUM_WASM_EXPORT void* vellum_wasm_alloc(size_t size) noexcept {
  return std::calloc(1, size);
}

VELLUM_WASM_EXPORT void vellum_wasm_free(void* ptr) noexcept {
  std::free(ptr);
}

VELLUM_WASM_EXPORT vellum_status_t vellum_wasm_extract_text(const uint8_t* data, size_t size,
                                                            const char* password, int32_t page,
                                                            vellum_buffer_t* out,
                                                            vellum_error_t* error) noexcept {
  return run(data, size, password, out, error, vellum_doc_extract_text, page);
}

VELLUM_WASM_EXPORT vellum_status_t vellum_wasm_extract_markdown(const uint8_t* data, size_t size,
                                                                const char* password, int32_t page,
                                                                vellum_buffer_t* out,
                                                                vellum_error_t* error) noexcept {
  return run(data, size, password, out, error, vellum_doc_extract_markdown, page);
}

VELLUM_WASM_EXPORT vellum_status_t vellum_wasm_render_svg(const uint8_t* data, size_t size,
                                                          const char* password, int32_t page,
                                                          vellum_buffer_t* out,
                                                          vellum_error_t* error) noexcept {
  return run(data, size, password, out, error, vellum_doc_render_page_svg, page);
}

VELLUM_WASM_EXPORT vellum_status_t vellum_wasm_render_png(const uint8_t* data, size_t size,
                                                          const char* password, int32_t page,
                                                          double dpi, vellum_buffer_t* out,
                                                          vellum_error_t* error) noexcept {
  return run(data, size, password, out, error, vellum_doc_render_page_png, page, dpi);
}

VELLUM_WASM_EXPORT vellum_status_t vellum_wasm_check_json(const uint8_t* data, size_t size,
                                                          const char* password,
                                                          vellum_buffer_t* out,
                                                          vellum_error_t* error) noexcept {
  return run(data, size, password, out, error, vellum_doc_check_json);
}

}  // extern "C"
