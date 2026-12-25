# Language Bindings {#bindings}

@tableofcontents

Vellum exposes a binary-stable **C99 ABI** (`include/vellum/c/vellum.h`) that powers the **Python 3** package and **WebAssembly** exports without exposing C++ STL ABI boundaries.

---

## 1. C99 ABI (@ref vellum_c_api)

Build targets:
- `vellum::c` — shared library (`libvellum_c.dll` / `libvellum_c.so` / `libvellum_c.dylib`)
- `vellum::c_static` — static library (define `VELLUM_C_STATIC` when consuming statically)

### Ownership & Threading Contract

1. Every API call returns a fixed-width `vellum_status_t` (`VELLUM_OK == 0` on success) and optionally populates `vellum_error_t* out_error`.
2. Release owned outputs with `vellum_buffer_free()`, `vellum_pixmap_free()`, `vellum_error_free()`, and `vellum_doc_close()`. All free functions tolerate `NULL` and zero-initialize the struct.
3. `vellum_version()` returns a statically borrowed string (`"1.0.0"`).
4. Page indices are **zero-based**. Text/Markdown/JSON extraction accepts `-1` for all pages.
5. Serialize concurrent calls on the same `vellum_doc_t*` handle; distinct handles are independent.

```c
#include <stdio.h>
#include "vellum/c/vellum.h"

int main(void) {
  vellum_doc_t* doc = NULL;
  vellum_error_t err = {0};
  if (vellum_doc_open_file("input.pdf", NULL, &doc, &err) != VELLUM_OK) {
    fprintf(stderr, "Open failed: %s\n", err.message ? err.message : "");
    vellum_error_free(&err);
    return 1;
  }

  vellum_buffer_t png = {0};
  if (vellum_doc_render_page_png(doc, 0, 150.0, &png, &err) == VELLUM_OK) {
    printf("Rendered %zu bytes (Vellum %s)\n", png.size, vellum_version());
    vellum_buffer_free(&png);
  } else {
    vellum_error_free(&err);
  }

  vellum_doc_close(doc);
  return 0;
}
```

---

## 2. Python 3 Package (`bindings/python`)

The pure-Python `ctypes` wrapper (`bindings/python/vellum/`) requires Python 3.9+ and a built `vellum_c` shared library.

```sh
pip install -e bindings/python
export VELLUM_LIB_PATH=/path/to/libvellum_c.so   # or .dll / .dylib
```

```python
import vellum

with vellum.Document.open("input.pdf") as doc:
    print("Pages:", doc.page_count, "Encrypted:", doc.is_encrypted)
    text = doc.extract_text()
    png_bytes = doc.render_png(page=0, dpi=150.0)
    svg_text = doc.render_svg(page=0)
    report = doc.check()
    pdfa = doc.check_pdfa("2b")
    sigs = doc.verify_signatures()
    doc.rotate_page(0, 90, relative=True)
    doc.save("output.pdf", objstm=True, compress=True)
```

`Document` handles are thread-safe (serialized per handle via `threading.Lock`) and release native memory deterministically via context management (`with`) or finalizers.

---

## 3. WebAssembly (`bindings/wasm`)

Build an ES6 module (`vellum_wasm.mjs` + `vellum_wasm.wasm`) for browsers and Node.js using the Emscripten SDK:

```sh
cmake --preset emscripten-wasm
cmake --build --preset emscripten-wasm
```

See [bindings/wasm/README.md](../bindings/wasm/README.md) and `bindings/wasm/vellum_wasm.hpp` for the synchronous buffer-based WASM entry points (`_vellum_wasm_extract_text`, `_vellum_wasm_extract_markdown`, `_vellum_wasm_check_json`, `_vellum_wasm_render_svg`, `_vellum_wasm_render_png`).
