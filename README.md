# Vellum

**Vellum v1.0.0** is an MIT-licensed, modern **C++20** PDF engine, command-line tool (`vellum`), multi-language binding suite (C99, Python 3, WebAssembly), and cross-platform desktop application (**Vellum Studio**).

The core engine has **zero third-party PDF, compression, image, font, color, cryptography, or ZIP library dependencies**. Every parser, stream codec, font subsetter, cryptographic primitive, color manager, software rasterizer, and OOXML archive writer is implemented natively in ISO C++20.

---

## Highlights

- **Complete PDF Structure & Stream Filters**: Strict/lenient COS parser, XRef/ObjStm lazy resolver, full rewrite, incremental updates, QDF, Fast Web View linearization, R2–R6 encryption (RC4-40/128, AES-128/256), and all ISO 32000-1 §7.4 codecs (`ASCIIHex`, `ASCII85`, `RunLength`, `Flate`, `LZW`, `DCT` decode/encode, `CCITTFax` G3/G4, `JBIG2`, `JPX` JPEG 2000 Part 1).
- **High-Fidelity Headless Rendering**: ICC v2/v4 and CIE color management, PDF functions (Types 0, 2, 3, 4), mesh and function shadings (Types 1–7), tiling patterns, all 16 blend modes, `ExtGState /SMask` transparency groups, OCG layer filtering, antialiased RGBA8/PNG software rasterizer, and SVG 1.1 backend.
- **Direct Editing & Review Toolkit**: Direct page text/image editing, paragraph-level reflow (Latin + CJK), copy-on-write Form XObject editing, built-in and system TrueType (`.ttf`/`.ttc`) & OpenType CFF (`.otf`) Unicode font subsetting, AcroForm filling/flattening, permanent geometric redaction, complete markup shapes (arrows, polygons, cloudy borders, callouts, vector & PNG/JPEG stamps), links with `/XYZ` targeting, and scaled Distance/Area measurement.
- **Document Engineering & Compliance**: OCG layers, text/image watermarks, templated headers/footers, Bates numbering, word & pixel PDF comparison, PDF optimizer (area-averaging downsample, Flate/JPEG recompression, stream deduplication), PDF/A-1b/2b checking & PDF/A-2b auto-repair, Tagged PDF `/StructTreeRoot` & auto-tagging, and invisible `3 Tr` OCR text-layer injection.
- **Enterprise Digital Signatures**: Pure C++20 RSA PKCS#1 v1.5, RSASSA-PSS, and NIST P-256/P-384 ECDSA (RFC 6979) CMS/PAdES signing and verification, PKCS#12 parser, Windows Certificate Store (`Crypt32`/`NCrypt`) integration, visible signatures with handwritten Signature Pad, X.509 trust chain validation, and RFC 3161 timestamp verification.
- **Bidirectional Conversions**: Pure C++20 Images/Markdown/HTML → PDF creation and PDF → standalone HTML, DOCX (`.docx`), and XLSX (`.xlsx`) export via a native ZIP/OOXML writer.
- **Vellum Studio**: Cross-platform desktop application (Windows, macOS, Linux) with multi-tab workspace, continuous/two-page/book layouts, native printing, dark/light themes, and English / 简体中文 / 日本語 UI.

---

## Documentation

Full Doxygen-structured documentation lives under [`docs/`](docs/index.md):

- [Documentation Index](docs/index.md)
- [Architecture & Security Model](docs/architecture.md)
- [C++20 API Reference](docs/api-reference.md)
- [CLI Reference (`vellum`)](docs/cli-reference.md)
- [Vellum Studio Guide](docs/studio-guide.md)
- [Language Bindings (C99, Python, WebAssembly)](docs/bindings.md)
- [Changelog](CHANGELOG.md)

Generate searchable HTML API documentation from the annotated headers in `include/vellum/` and `docs/` with [Doxygen](https://www.doxygen.nl/):

```sh
doxygen Doxyfile
```

---

## Building

Requirements: CMake 3.23+, Ninja, a C compiler, and a C++20 compiler (Clang, GCC, or MSVC). GUI builds fetch GLFW 3.4 and Dear ImGui v1.93.1 via CMake `FetchContent` (disable with `-DVELLUM_BUILD_GUI=OFF` for a completely dependency-free headless build).

```sh
# Standalone Release build (core libraries, vellum CLI, libvellum_c, vellum-studio, and Windows uninstall.exe)
cmake --preset release
cmake --build --preset release

# Build Windows standard .msi installer (requires WiX Toolset v5 + WixToolset.UI.wixext)
cmake --build --preset release --target vellum-msi

# Headless core + CLI only (zero external fetches)
cmake -B build/headless -G Ninja -DCMAKE_BUILD_TYPE=Release -DVELLUM_BUILD_GUI=OFF
cmake --build build/headless

# Optional Doxygen HTML documentation target
cmake --preset release -DVELLUM_BUILD_DOCS=ON
cmake --build --preset release --target vellum_docs
```

---

## Quick Start

```sh
# Launch desktop editor
vellum-studio document.pdf

# Inspect, render, convert, or optimize via CLI
vellum --check document.pdf
vellum --render-png=1 --dpi=150 document.pdf page1.png
vellum --from-markdown notes.md notes.pdf
vellum --export-docx document.pdf document.docx
vellum --optimize --max-image-dpi=150 document.pdf smaller.pdf
```

---

## License

Vellum is released under the [MIT License](LICENSE).
