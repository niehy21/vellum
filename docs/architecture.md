# Architecture & Security Model {#architecture}

@tableofcontents

## 1. Layered Dependency Graph

Vellum enforces a strict acyclic library hierarchy so headless server, CLI, C ABI, Python, and WebAssembly consumers never link windowing, OpenGL, or localization dependencies.

```
                   +--------------------+
                   |   vellum-studio    |   (GLFW + Dear ImGui + OpenGL)
                   +---------+----------+
                             |
                             v
+----------+       +--------------------+       +------------------+
|  vellum  |------>|  vellum::convert   |       |   vellum::i18n   |
|  (CLI)   |---+   +---------+----------+       +--------+---------+
+----------+   |             |                           ^
               +-------------|---------------------------+
                             v
                   +--------------------+       +------------------+
                   |   vellum::render   |<------| vellum::c / wasm |
                   +---------+----------+       +------------------+
                             |
                             v
                   +--------------------+
                   | vellum::content_   |
                   |      engine        |
                   +---------+----------+
                             |
                             v
                   +--------------------+
                   |  vellum::doc_model |   (COS graph, Crypto/PKI, PKCS#12, X.509)
                   +---------+----------+
                             |
                             v
                   +--------------------+
                   |  vellum::cos_core  |   (Core, COS syntax, Stream Codecs)
                   +--------------------+
```

### Zero External Core Dependencies

The five core libraries (`vellum_cos_core`, `vellum_doc_model`, `vellum_content_engine`, `vellum_render`, `vellum_convert`) and the `vellum` CLI depend exclusively on the C++20 standard library and minimal OS platform APIs (e.g., `bcrypt`, `crypt32`, `ncrypt`, `advapi32` on Windows for CSPRNG and optional Windows Certificate Store access).

GUI dependencies (**GLFW 3.4** and **Dear ImGui v1.93.1**) are isolated strictly to `vellum-studio` when `-DVELLUM_BUILD_GUI=ON`.

---

## 2. Error & Diagnostic Model

Core APIs never rely on uncaught exceptions for expected I/O, syntax, security, or format failures. Fallible operations return `vellum::Result<T>` (`include/vellum/core/result.hpp`):

- **`Result<T>::has_value()` / `operator bool()`**: Checks success.
- **`Result<T>::error()`**: Returns a `vellum::Error` containing `ErrorCode`, byte `offset`, and diagnostic `message`.
- **Transactional document edits**: Mutating helpers (`embed_font_for_text`, `inject_ocr_text_layer`, `auto_tag_document`, `convert_to_pdfa2b`, `optimize_document`, etc.) validate inputs and commit changes atomically so failed operations leave the caller's `Document` intact.
- **Strict vs. Lenient parsing (`ParseMode`)**: `ParseMode::Lenient` (default) recovers common real-world PDF quirks (broken XRef offsets, minor syntax deviations) while recording structured `Diagnostic` warnings; `ParseMode::Strict` enforces strict ISO 32000 syntax compliance.

---

## 3. Bounded Resource Security (`SecurityLimits`)

Every parser, codec, font interpreter, renderer, and archive writer enforces `vellum::SecurityLimits` **prior to memory allocation**:

| Limit Field | Protects Against |
| --- | --- |
| `max_nesting_depth` | Stack overflow from deeply nested COS arrays/dicts, Form XObjects, or `/StructTreeRoot` trees |
| `max_container_elements` | Unbounded array, dictionary, XRef, vertex, glyph, or structure-node expansion |
| `max_string_bytes` | Oversized literal/hex strings and text arguments |
| `max_decompressed_bytes` & `max_decompression_ratio` | Highly compressed stream expansion across Flate, LZW, RunLength, CCITT, JBIG2, and JPX |
| `max_jpx_dimension`, `max_jpx_tiles`, `max_jpx_work_bytes` | JPEG 2000 tile/component/workspace exhaustion (enforced via a custom `std::pmr::memory_resource`) |
| `max_content_ops` | Pathological content streams, Type 2 CFF charstrings, and PostScript Type 4 functions |

### Cryptographic Hygiene

- Constant-time byte comparison (`vellum::crypto::constant_time_equal`) for MACs and verification digests.
- Explicit memory scrubbing (`vellum::crypto::secure_zero`) via RAII destructors on password buffers, symmetric keys, and private scalar limbs.
- Complete projective Montgomery curve addition (Renes–Costello–Batina) and fixed-width scalar multiplication for NIST P-256 and P-384 ECDSA with RFC 6979 deterministic nonces.

---

## 4. Rendering Pipeline & Studio Threading

1. **Cross-Page `ResourceCache`**: Caches decoded fonts, ICC color spaces, images, and CMap tables across pages of an open `Document`.
2. **Device-Independent `DisplayList`**: `build_display_list()` interprets a page's content stream, OCG layer visibility, annotations (`/AP /N`), and Form XObjects once into immutable vector/image commands (`vellum::render::DisplayList`).
3. **Dual Backends**: The same `DisplayList` drives both `SoftwareRasterizer` (RGBA8 / PNG / zoomed tiles / Win32 GDI print bands) and `SvgRenderer` (vector SVG 1.1).
4. **Vellum Studio Background Worker**: `StudioRenderWorker` renders visible pages, zoom tiles, and sidebar thumbnails asynchronously with generation-tagged request cancellation, keeping the ImGui/OpenGL UI responsive across large multi-hundred-page documents and multi-tab workspaces.
