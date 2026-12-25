# C++20 API Reference {#api_reference}

@tableofcontents

All public C++20 headers reside under `include/vellum/`. Link against the CMake alias target for the highest layer your application uses (`vellum::cos_core`, `vellum::doc_model`, `vellum::content_engine`, `vellum::render`, or `vellum::convert`).

---

## 1. Core & COS Syntax (@ref vellum_core, @ref vellum_cos)

| Header | Namespace | Primary Symbols |
| --- | --- | --- |
| `vellum/core/result.hpp` | `vellum` | `ErrorCode`, `Error`, `Diagnostic`, `ParseMode`, `SecurityLimits`, `ParseOptions`, `Result<T>` |
| `vellum/core/byte_reader.hpp` | `vellum` | `ByteReader` |
| `vellum/core/json.hpp` | `vellum::core` | `JsonValue`, `parse_json`, `write_json` |
| `vellum/core/standard14.hpp` | `vellum::core` | `Standard14Metrics`, `standard14_metrics` |
| `vellum/cos/object.hpp` | `vellum::cos` | `CosNull`, `CosName`, `CosString`, `CosRef`, `CosArray`, `CosDict`, `CosStream`, `CosObject` |
| `vellum/cos/lexer.hpp` | `vellum::cos` | `TokenKind`, `Token`, `Lexer` |
| `vellum/cos/parser.hpp` | `vellum::cos` | `PdfHeader`, `Parser` |
| `vellum/cos/serializer.hpp` | `vellum::cos` | `SerializeOptions`, `format_pdf_real`, `serialize_object` |

---

## 2. Stream Codecs (@ref vellum_codec)

| Header | Namespace | Primary Symbols |
| --- | --- | --- |
| `vellum/codec/codec.hpp` | `vellum::codec` | `ImageInfo`, `ICodec`, `CodecRegistry`, `make_flate_codec`, `make_lzw_codec`, `make_dct_codec`, `make_ccitt_codec`, `make_jbig2_codec`, `make_jpx_codec` |
| `vellum/codec/predictor.hpp` | `vellum::codec` | `PredictorParams`, `parse_predictor_params`, `decode_predictor`, `encode_predictor` |

Built-in codecs cover every ISO 32000-1 §7.4 filter: `ASCIIHexDecode`, `ASCII85Decode`, `RunLengthDecode`, `FlateDecode` (encode + decode), `LZWDecode`, `DCTDecode` (sequential/progressive decode + baseline encode), `CCITTFaxDecode` (Group 3 & 4), `JBIG2Decode`, and `JPXDecode` (JP2 + J2K Part 1).

---

## 3. Cryptography & PKI (@ref vellum_crypto)

| Header | Namespace | Primary Symbols |
| --- | --- | --- |
| `vellum/crypto/primitives.hpp` | `vellum::crypto` | `md5`, `sha1`, `sha256`, `sha384`, `sha512`, `hmac_*`, `pbkdf2_*`, `rc4`, `aes_cbc_*`, `random_bytes`, `constant_time_equal`, `secure_zero` |
| `vellum/crypto/asn1.hpp` | `vellum::crypto` | `DerReader`, `DerWriter`, `DerElement` |
| `vellum/crypto/rsa.hpp` | `vellum::crypto` | `RsaPrivateKey`, `RsaPublicKey`, `rsa_sign_pkcs1v15`, `rsa_verify_pkcs1v15`, `rsa_sign_pss`, `rsa_verify_pss`, `X509Certificate` |
| `vellum/crypto/ecdsa.hpp` | `vellum::crypto` | `EcCurve` (`P256`, `P384`), `EcPrivateKey`, `EcPublicKey`, `ecdsa_sign`, `ecdsa_verify` |
| `vellum/crypto/pkcs12.hpp` | `vellum::crypto` | `Pkcs12Bundle`, `parse_pkcs12` |
| `vellum/crypto/store.hpp` | `vellum::crypto` | `StoreCertificate`, `list_os_signing_certificates`, `sign_with_os_certificate`, `verify_os_trust_chain` |

---

## 4. Document Model (@ref vellum_doc)

| Header | Namespace | Primary Symbols |
| --- | --- | --- |
| `vellum/doc/document.hpp` | `vellum::doc` | `Document`, `DocumentSummary`, `decode_text_string` |
| `vellum/doc/xref.hpp` | `vellum::doc` | `XRefEntryType`, `XRefEntry`, `XRefTable` |
| `vellum/doc/writer.hpp` | `vellum::doc` | `WriteOptions`, `ObjectStreamMode`, `StreamCompressionMode`, `Writer` |
| `vellum/doc/security.hpp` | `vellum::doc` | `CipherMethod`, `EncryptionInfo`, `EncryptOptions`, `StandardSecurityHandler` |
| `vellum/doc/pages.hpp` | `vellum::doc` | `PageBox`, `PageInfo`, `Destination`, `FitMode`, `ResolvedPage`, `resolve_page`, `rotate_page`, `set_page_box`, `insert_blank_page`, `coalesce_page_contents` |
| `vellum/doc/assembly.hpp` | `vellum::doc` | `parse_page_range`, `assemble_pages`, `split_pages`, `apply_overlay` |
| `vellum/doc/attachments.hpp` | `vellum::doc` | `DocumentMetadata`, `AttachmentInfo`, `OutlineItem`, `read_metadata`, `write_metadata`, `read_xmp_metadata`, `write_xmp_metadata`, `add_attachment`, `remove_attachment` |
| `vellum/doc/annotations.hpp` | `vellum::doc` | `AnnotationInfo`, `LineEnding`, `MeasureScale`, `Measurement`, `measure_geometry`, annotation CRUD & `/AP /N` appearance builders |
| `vellum/doc/acroform.hpp` | `vellum::doc` | `FormFieldInfo`, `list_form_fields`, `set_form_field_value`, `flatten_form_fields` |
| `vellum/doc/font_embed.hpp` | `vellum::doc` | `FontKind`, `FontSpec`, `SystemFontInfo`, `EmbeddedFont`, `discover_system_fonts`, `builtin_font`, `embed_font_for_text` |
| `vellum/doc/cmap.hpp`, `encoding.hpp` | `vellum::doc` | `CMap`, `SimpleEncoding`, `resolve_encoding`, `glyph_name_to_utf8` |
| `vellum/doc/layers.hpp` | `vellum::doc` | `LayerInfo`, `list_layers` |
| `vellum/doc/stamping.hpp` | `vellum::doc` | `WatermarkOptions`, `HeaderFooterOptions`, `BatesOptions`, `add_watermark`, `add_header_footer`, `add_bates` |
| `vellum/doc/optimizer.hpp` | `vellum::doc` | `OptimizeOptions`, `OptimizeStats`, `OptimizeResult`, `optimize_document` |
| `vellum/doc/checker.hpp` | `vellum::doc` | `CheckIssue`, `CheckReport`, `Checker` |
| `vellum/doc/linearize.hpp` | `vellum::doc` | `LinearizationInfo`, `LinearizationReport`, `Linearizer` |
| `vellum/doc/pdfa.hpp` | `vellum::doc` | `PdfALevel`, `PdfAProfile`, `PdfAReport`, `PdfAChecker`, `convert_to_pdfa2b` |
| `vellum/doc/signature.hpp` | `vellum::doc` | `CertificateInfo`, `VerifyOptions`, `SignatureInfo`, `SignatureVerifier`, `SignatureAppearance`, `SignOptions`, `SignatureSigner` |
| `vellum/doc/structure_tree.hpp` | `vellum::doc` | `StructureNode`, `StructureTree`, `read_structure_tree`, `set_document_language`, `set_structure_alt`, `auto_tag_document` |
| `vellum/doc/json_codec.hpp` | `vellum::doc` | `export_document_json`, `update_document_from_json`, `create_document_from_json`, `signatures_json` |

---

## 5. Content Engine (@ref vellum_content)

| Header | Namespace | Primary Symbols |
| --- | --- | --- |
| `vellum/content/geometry.hpp` | `vellum::content` | `Point`, `Rect`, `Matrix3x2` |
| `vellum/content/content_stream.hpp` | `vellum::content` | `InlineImageData`, `ContentOp`, `parse_content_stream`, `serialize_content_ops` |
| `vellum/content/graphics_state.hpp` | `vellum::content` | `GraphicsState`, `TextState`, `ColorValue`, `MarkedContentFrame` |
| `vellum/content/interpreter.hpp` | `vellum::content` | `InterpretOptions`, `InterpreterState`, `IContentSink`, `ContentInterpreter` |
| `vellum/content/font.hpp`, `truetype.hpp`, `vector_font.hpp` | `vellum::content` | `PdfFont`, `FontCache`, `TrueTypeFont`, `VectorFont`, `VectorOutline` |
| `vellum/content/extractor.hpp` | `vellum::content` | `ExtractOptions`, `TextGlyph`, `TextSpan`, `PageText`, `TextExtractor` |
| `vellum/content/layout.hpp` | `vellum::content` | `TextWord`, `TextLine`, `TextTable`, `TextBlock`, `PageLayout`, `analyze_layout`, `extract_text`, `extract_markdown`, `extract_text_json` |
| `vellum/content/page_editor.hpp` | `vellum::content` | `EditablePageObject`, `EditableParagraph`, `list_page_objects`, `edit_page_text`, `move_page_object`, `insert_page_image`, `list_page_paragraphs`, `edit_page_paragraph` |
| `vellum/content/redactor.hpp` | `vellum::content` | `RedactionRegion`, `RedactionSummary`, `Redactor` |
| `vellum/content/ocr.hpp` | `vellum::content` | `OcrWord`, `OcrPageResult`, `parse_tesseract_tsv`, `inject_ocr_text_layer` |

---

## 6. Rendering, Comparison & Conversions (@ref vellum_render, @ref vellum_convert)

| Header | Namespace | Primary Symbols |
| --- | --- | --- |
| `vellum/render/color.hpp` | `vellum::render` | `RgbaColor`, `PdfFunction`, `PdfColorSpace` |
| `vellum/render/display_list.hpp` | `vellum::render` | `Path`, `BlendMode`, `StrokeStyle`, `DisplayList`, `DisplayListOptions`, `build_display_list` |
| `vellum/render/png_encoder.hpp` | `vellum::render` | `Pixmap`, `encode_png` |
| `vellum/render/rasterizer.hpp` | `vellum::render` | `RasterOptions`, `TileResult`, `SoftwareRasterizer`, `rasterize`, `rasterize_region`, `render_page_pixmap` |
| `vellum/render/svg_backend.hpp` | `vellum::render` | `SvgRenderOptions`, `render_svg`, `render_page_svg` |
| `vellum/render/diff.hpp` | `vellum::render` | `DiffKind`, `DiffSpan`, `VisualDiff`, `PageDiff`, `diff_pixels`, `compare_pages` |
| `vellum/convert/convert.hpp` | `vellum::convert` | `ImageOptions`, `TextOptions`, `images_to_pdf`, `markdown_to_pdf`, `html_to_pdf`, `export_pdf_to_html`, `export_pdf_to_docx`, `export_pdf_to_xlsx` |

---

## 7. Quick C++20 Example

```cpp
#include <filesystem>
#include <iostream>

#include "vellum/content/layout.hpp"
#include "vellum/doc/document.hpp"
#include "vellum/render/png_encoder.hpp"
#include "vellum/render/rasterizer.hpp"

int main() {
  auto opened = vellum::doc::Document::open_file("input.pdf");
  if (!opened) {
    std::cerr << opened.error().message << '\n';
    return 1;
  }
  const auto& doc = opened.value();

  // Extract reading-order UTF-8 text from page 0.
  if (auto text = vellum::content::extract_text(doc, 0)) {
    std::cout << text.value() << '\n';
  }

  // Headlessly rasterize page 0 at 150 DPI and encode as PNG.
  if (auto pixmap = vellum::render::render_page_pixmap(doc, 0, {.dpi = 150.0})) {
    if (auto png = vellum::render::encode_png(pixmap.value())) {
      std::cout << "Rendered PNG bytes: " << png.value().size() << '\n';
    }
  }
  return 0;
}
```
