# Changelog

## v1.0.0

Initial public release of **Vellum** — a zero-dependency modern C++20 PDF engine, command-line tool (`vellum`), C99/Python/WebAssembly bindings, and cross-platform desktop application (**Vellum Studio**).

### Core Engine & Codecs
- Strict and lenient COS lexer, parser, serializer, lazy XRef/ObjStm resolver, structural integrity checker, Fast Web View linearizer, and full/incremental/QDF writer.
- Complete built-in ISO 32000-1 §7.4 stream filter suite: `ASCIIHexDecode`, `ASCII85Decode`, `RunLengthDecode`, `FlateDecode` (encode/decode), `LZWDecode`, `DCTDecode` (sequential/progressive decode and baseline JPEG encode), `CCITTFaxDecode` (Group 3 & 4), `JBIG2Decode`, and `JPXDecode` (JPEG 2000 Part 1 JP2/J2K), plus TIFF and PNG predictors.
- Bounded resource protection (`SecurityLimits`) enforced prior to allocation across parsers, codecs, font interpreters, renderers, and archive writers.

### Rendering & Color Management
- Device-independent `DisplayList` IR with cross-page `ResourceCache`, antialiased headless software rasterizer (`RGBA8`/PNG), and vector SVG 1.1 backend.
- Pure C++20 ICC v2/v4 and CIE color management, PDF functions (Types 0, 2, 3, 4), mesh and function shadings (Types 1–7), tiling patterns, all 16 blend modes, `ExtGState /SMask` transparency groups, and ISO 32000-1 §8.11 Optional Content Group (OCG) layer visibility.
- System TrueType (`.ttf`/`.ttc`) and OpenType CFF (`.otf`) discovery, unembedded font fallback rendering, and compact Unicode `Type0` (`CIDFontType2` / `CIDFontType0`) subset embedding.

### Editing, Security, Conversions & Compliance
- Reading-order text extraction and layout analysis, direct page text/image editing, paragraph-level reflow (Latin & CJK), copy-on-write Form XObject editing, permanent geometric redaction, AcroForm filling/flattening, and full annotation/markup suite (links with `/XYZ` destinations, arrows, shapes, cloudy borders, callouts, localized vector & PNG/JPEG stamps, scaled Distance/Area measurement).
- Document tools: text/image watermarks, templated headers/footers, Bates numbering, visual & word-level PDF diff, PDF optimizer (area-averaging downsample, Flate/JPEG recompression, stream deduplication, object streams, GC), PDF/A-1b/2b checking, and PDF/A-2b automatic conversion/repair.
- Security & digital signatures: Standard Security Handler R2–R6 (RC4-40/128, AES-128/256), pure C++20 RSA PKCS#1 v1.5, RSASSA-PSS, and NIST P-256/P-384 ECDSA (RFC 6979) CMS/PAdES signing and verification, PKCS#12 parser, Windows Certificate Store (`Crypt32`/`NCrypt`) integration, visible signature appearances, X.509 trust chain verification, and RFC 3161 timestamp validation.
- Bidirectional conversions via a pure C++20 ZIP/OOXML writer: Images/Markdown/HTML → PDF and PDF → standalone HTML, DOCX, and XLSX; Tagged PDF `/StructTreeRoot` inspection, `/Lang` & `/Alt` editing, automatic tagging, and `3 Tr` invisible OCR text-layer injection.

### Desktop Application, CLI & Bindings
- **Vellum Studio**: Cross-platform desktop viewer/editor (GLFW, Dear ImGui, OpenGL) featuring multi-tab workspace, continuous/two-page/book layouts, native OS printing, unified undo/redo, interactive Signature Pad, Layers/Tags inspectors, optional local Tesseract OCR bridge, portable executable-directory `config.ini` settings, unified optical font sizing across English, Simplified Chinese, and Japanese, and a standard Windows `.msi` installer with `uninstall.exe`.
- **`vellum` CLI** and **C99 / Python 3 / WebAssembly** bindings, remaining 100% independent of GUI libraries.
