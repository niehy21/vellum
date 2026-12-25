# Vellum Studio Guide {#studio_guide}

@tableofcontents

**Vellum Studio** (`vellum-studio`) is a cross-platform desktop PDF reader and editor powered by Vellum's native C++20 software renderer and an OpenGL/Dear ImGui interface. On Windows, Release builds link the C++ runtime statically into a single portable executable importing only Windows system DLLs.

## Launching

```sh
vellum-studio [file.pdf]
vellum-studio --lang=en|zh|ja [file.pdf]
vellum-studio --help
vellum-studio --version
```

Drag-and-drop one or more PDF files onto the window to open them in tabs.

---

## Workspace & Navigation

- **Multi-Tab Workspace**: Open multiple documents simultaneously; `+` creates or opens tabs, `Ctrl+Tab` / `Ctrl+Shift+Tab` switches tabs, `Ctrl+W` closes the active tab. Unsaved tabs display an `*` indicator.
- **Page Layouts**: Switch via the bottom status bar, **View → Page layout**, or **Settings**:
  - *Continuous scroll* (default virtualized viewport)
  - *Single page*
  - *Two-page facing*
  - *Two-page book* (cover page alone, then facing spreads)
- **Adaptive DPI Zoom**: Zoom from `25%` to `800%` (`Ctrl+Wheel`, `Ctrl++`, `Ctrl+-`, Fit width, Fit page). Auto DPI maintains fast base rendering and sharpens zoomed tiles asynchronously up to 960 DPI.
- **Left Sidebar**:
  - **Pages**: Drag-and-drop thumbnails to reorder, insert blank pages (matching size, A4, or US Letter), rotate, move, or delete pages.
  - **Outlines**: Navigate hierarchical bookmarks.
  - **Attachments**: Inspect, add, extract, or remove embedded files.
  - **Layers**: Toggle ISO 32000-1 Optional Content Groups (OCGs) live, respecting locked layers, with one-click reset to defaults.
- **Bottom-Left Settings (`Ctrl+,`)**: Configure theme (Dark/Light), UI language (`English`, `简体中文`, `日本語`), default layout, zoom mode, DPI, panel visibility, and recent files. Preferences persist in `config.ini` located in the same directory as the `vellum-studio` executable. All UI locales normalize Latin, Chinese, and Japanese font sources to a uniform optical cap height.

---

## Editing, Markup & Measurement

### Selection & Text Editing

- **Select ▾** (`Select text` / `Select object` / `Edit paragraph`):
  - *Select text*: Drag to select and copy UTF-8 text (`Ctrl+C`), or click internal/external links.
  - *Select object*: Move, resize, edit, or delete annotations, page text runs, and images (including objects inside Form XObjects via safe copy-on-write cloning). Replace images with PNG/JPEG files.
  - *Edit paragraph*: Click any detected paragraph block to reflow Latin and CJK text inside resizable bounds while updating font, size, or color.
- **Font Picker**: Choose PDF Standard 14 fonts or searchable installed system **TrueType (`.ttf`/`.ttc`)** and **OpenType CFF (`.otf`)** faces; Vellum automatically embeds compact Unicode subsets on save.

### Annotations, Shapes, Stamps & Links

- **Highlight ▾**: Text-snapping Highlight, Underline, and Strikeout.
- **Comment / Ink / Text Box**: Sticky notes, freehand ink paths, and Unicode FreeText boxes.
- **Shapes ▾**: Line, Arrow (configurable `/LE` endings), Rectangle, Ellipse, Polygon, PolyLine, and Callout (`/FreeTextCallout` leader lines), with interior fill, opacity, and scalloped Cloudy borders (`/BE`).
- **Stamp ▾**: Built-in localized vector stamps (`Approved`, `Confidential`, `Draft`, `Reviewed`, `Final`) and Custom Image Stamps (PNG/JPEG).
- **Measure ▾**: Interactive Distance (2-point) and Area/Perimeter (polygon) measurement with configurable units (`pt`, `mm`, `cm`, `in`, `m`), scale ratio, live HUD readout, and **Place as annotation** (`/Measure` metadata).
- **Insert Image & Crop Page**: Interactive placement and visual CropBox adjustment.
- **Link Editor**: Create/edit URI or Page destinations with exact `/XYZ` coordinates and interactive **Pick on page...** crosshair targeting.
- **Redaction Mode**: Stage redaction regions, undo/redo before saving (`Ctrl+Z` / `Ctrl+Y`), and permanently purge intersecting content via full garbage-collected rewrite on save.

---

## Document Tools, Signatures, Conversions & Accessibility

- **Tools → Watermark / Header and Footer / Bates Numbering**: Apply undoable underlay/overlay text or image watermarks, 6-slot headers/footers, and sequential Bates stamps across custom page ranges.
- **Tools → Compare PDFs...**: Interactive side-by-side and pixel-overlay visual/text diff viewer with changed-pixel percentages and word change list.
- **File → Optimize PDF...**: Preview exact before/after size savings with image downsampling (Flate or baseline JPEG), stream deduplication, object-stream packing, and optional metadata/thumbnail stripping.
- **Tools → Sign PDF...** & **Document Inspector**:
  - Sign using PKCS#12 (`.pfx`/`.p12`), PEM/DER (RSA, RSA-PSS, ECDSA P-256/P-384), or the Windows User Certificate Store (`MY`).
  - Place visible handwritten signatures (interactive Signature Pad), PNG/JPEG seals, or text seals directly on a page preview.
  - Verify cryptographic integrity, byte coverage, X.509 certificate chains (custom PEM trust anchors or Windows trust store), and RFC 3161 timestamps.
- **File → Create from Images / Markdown / HTML** & **File → Export (HTML / DOCX / XLSX / PNG / SVG / JSON)**: Full bidirectional format conversions.
- **Tools → Convert to PDF/A-2b...**: Checked archival conversion.
- **Tags Inspector**: Edit document `/Lang`, run **Auto-tag document**, browse `/StructTreeRoot`, and edit Figure `/Alt` descriptions.
- **Tools → OCR Scanned Pages...**: Inject invisible `3 Tr` searchable Unicode text layers onto image-only pages via an optional locally installed Tesseract executable.

---

## Keyboard Shortcuts

| Shortcut | Action |
| --- | --- |
| `Ctrl+O` / `Ctrl+S` / `Ctrl+Shift+S` | Open / Save / Save As |
| `Ctrl+P` / `Ctrl+W` / `Ctrl+Tab` | Print / Close tab / Next tab |
| `Ctrl+Z` / `Ctrl+Y` | Undo / Redo (up to 32 document snapshots / 128 history steps) |
| `Ctrl+F` / `Ctrl+C` | Search across all pages / Copy selected text |
| `Ctrl++` / `Ctrl+-` / `Ctrl+Wheel` | Zoom in / Zoom out |
| `Ctrl+,` | Open Settings |
| `Page Up` / `Page Down` / `Esc` | Previous/next page / Cancel active tool or dialog |
