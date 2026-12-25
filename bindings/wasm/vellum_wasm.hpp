#pragma once

#include "vellum/c/vellum.h"

// One-shot calls borrow the PDF and password for the duration of the call.
// Release output and error contents with vellum_buffer_free and vellum_error_free.
extern "C" {

void* vellum_wasm_alloc(size_t size) noexcept;
void vellum_wasm_free(void* ptr) noexcept;

vellum_status_t vellum_wasm_extract_text(const uint8_t* data, size_t size, const char* password,
                                         int32_t page, vellum_buffer_t* out,
                                         vellum_error_t* error) noexcept;
vellum_status_t vellum_wasm_extract_markdown(const uint8_t* data, size_t size, const char* password,
                                             int32_t page, vellum_buffer_t* out,
                                             vellum_error_t* error) noexcept;
vellum_status_t vellum_wasm_render_svg(const uint8_t* data, size_t size, const char* password,
                                       int32_t page, vellum_buffer_t* out,
                                       vellum_error_t* error) noexcept;
vellum_status_t vellum_wasm_render_png(const uint8_t* data, size_t size, const char* password,
                                       int32_t page, double dpi, vellum_buffer_t* out,
                                       vellum_error_t* error) noexcept;
vellum_status_t vellum_wasm_check_json(const uint8_t* data, size_t size, const char* password,
                                       vellum_buffer_t* out, vellum_error_t* error) noexcept;
}
