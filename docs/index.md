# Vellum v1.0.0 Documentation {#mainpage}

**Vellum** is an MIT-licensed, modern C++20 PDF infrastructure engine, command-line tool (`vellum`), language-binding suite (C99, Python 3, WebAssembly), and cross-platform desktop application (**Vellum Studio**).

The core engine has **zero third-party PDF, compression, image, font, color, cryptography, or ZIP library dependencies**. Every parser, codec, subsetter, cryptographic primitive, color converter, software rasterizer, and OOXML archive writer is implemented natively in ISO C++20.

---

## Documentation Map

| Guide | Scope |
| --- | --- |
| [Architecture & Security Model](architecture.md) | Layered library DAG, resource budgets (`SecurityLimits`), transaction semantics, and Studio threading model |
| [C++20 API Reference](api-reference.md) | Complete module-by-module header index, namespaces, core types, and C++20 usage examples |
| [CLI Reference (`vellum`)](cli-reference.md) | Command-line inspection, rendering, extraction, assembly, encryption, stamping, optimization, diff, signing, and conversion options |
| [Vellum Studio Guide](studio-guide.md) | Desktop viewer/editor workflows, shortcuts, markup tools, layers, signatures, conversions, tags, and settings |
| [Language Bindings](bindings.md) | Binary-stable C99 ABI, Python 3 `vellum` package, and Emscripten WebAssembly module |

---

## Module Architecture

| CMake Target | Doxygen Group | Responsibility |
| --- | --- | --- |
| `vellum::cos_core` | @ref vellum_core, @ref vellum_cos, @ref vellum_codec | Binary reader, `Result<T>`, `SecurityLimits`, JSON, COS lexer/parser/serializer, and all ISO 32000 stream filters (`Flate`, `LZW`, `RunLength`, `ASCIIHex`, `ASCII85`, `DCT`, `CCITTFax`, `JBIG2`, `JPX`) |
| `vellum::doc_model` | @ref vellum_crypto, @ref vellum_doc | Document graph, XRef/ObjStm, writer/linearizer, R2–R6 encryption, page assembly, annotations, AcroForm, TrueType/CFF subsetting, OCG layers, stamping, optimizer, CMS/PAdES signatures, PDF/A-2b repair, and `/StructTreeRoot` |
| `vellum::content_engine` | @ref vellum_content | Content stream VM, font/CMap/SFNT/Type 1/CFF parsers, text extraction, layout analysis, direct object & paragraph reflow editing, redaction, auto-tagging, and `3 Tr` OCR layer injection |
| `vellum::render` | @ref vellum_render | ICC v2/v4 & CIE color management, PDF functions (Types 0, 2, 3, 4), mesh/function shadings (Types 1–7), 16 blend modes, `/SMask`, DisplayList IR, antialiased software rasterizer, PNG encoder, SVG backend, and visual/text diff |
| `vellum::convert` | @ref vellum_convert | Pure C++20 ZIP/OOXML writer, Images/Markdown/HTML → PDF creation, and PDF → HTML/DOCX/XLSX export |
| `vellum::c` / `vellum::c_static` | @ref vellum_c_api | C99 ABI (`include/vellum/c/vellum.h`) used by Python (`ctypes`) and WebAssembly |
| `vellum::i18n` | @ref vellum_i18n | `en-US`, `zh-CN`, and `ja-JP` catalogs isolated strictly to CLI and Studio UI |

---

## Generating HTML Reference Docs

With [Doxygen](https://www.doxygen.nl/) installed, generate the searchable HTML reference manual under `docs/api/html/`:

```sh
doxygen Doxyfile
```

Or via CMake:

```sh
cmake --preset release -DVELLUM_BUILD_DOCS=ON
cmake --build --preset release --target vellum_docs
```
