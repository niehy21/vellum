# CLI Reference (`vellum`) {#cli_reference}

@tableofcontents

`vellum` is a headless, zero-GUI command-line tool built on `vellum::convert` and `vellum::i18n`. Localization is controlled via `--lang=en|zh|ja` (or `--lang TAG` / `VELLUM_LANG`); machine-readable JSON outputs remain byte-identical across locales.

## Usage Patterns

```sh
vellum [--password=PW] INSPECTION INPUT
vellum [--password=PW] --render-svg[=PAGE] INPUT OUTPUT.svg
vellum [--password=PW] --render-png[=PAGE] [--dpi=N] [--transparent] INPUT OUTPUT.png
vellum [options] INPUT OUTPUT
vellum [options] INPUT --replace-input
vellum [options] --empty OUTPUT
vellum [options] --create-from-json=FILE OUTPUT
```

Page ranges are **one-based** (`1-z`, `z-1`, `1,3-5`, `r2-z`, `1-z,x2`, `1-z:odd`).

---

## Inspection & Validation

| Option | Description |
| --- | --- |
| `--help`, `--version` | Print localized usage summary or version (`1.0.0`) |
| `--check` | Structural integrity verification (`Checker`) |
| `--check-linearization` | Validate Fast Web View hint tables and object ordering |
| `--show-xref`, `--show-object=N` | Inspect cross-reference entries or individual COS objects as JSON |
| `--show-npages`, `--show-pages` | Print page count or per-page boxes and rotations |
| `--show-encryption` | Report Standard Security Handler revision and permissions |
| `--json [--json-stream-data=none\|inline\|decoded]` | Export editable Vellum JSON v1 representation |
| `--list-attachments`, `--show-attachment=KEY` | List embedded files or write raw attachment bytes to stdout |
| `--list-fields` | Print AcroForm fields as a JSON array |
| `--list-layers` | List OCG layer names, hierarchy, visibility, and lock state as JSON |
| `--check-pdfa=1b\|2b` | Validate PDF/A-1b or PDF/A-2b compliance (returns non-zero if non-compliant) |
| `--verify-signatures [--trust-anchors=FILE] [--os-trust]` | Report cryptographic integrity, byte coverage, X.509 trust chains, and RFC 3161 timestamps as JSON |
| `--list-signing-certificates` | Enumerate available signing certificates from the OS certificate store |

---

## Rendering & Text Extraction

| Option | Description |
| --- | --- |
| `--render-png[=PAGE] [--dpi=N] [--transparent]` | Headlessly render page `PAGE` (default `1`) at `N` DPI (default `150`) to PNG |
| `--render-svg[=PAGE]` | Render page `PAGE` (default `1`) to vector SVG 1.1 |
| `--extract-text` | Extract UTF-8 plain text in reading order to stdout |
| `--extract-markdown` | Extract layout-aware UTF-8 Markdown to stdout |
| `--extract-text-json` | Extract pages, blocks, lines, words, and glyph bounding boxes as JSON |
| `--page-range=RANGE` | Limit extraction (aliases: `--extract-pages=RANGE`, `--pages=RANGE`) |
| `--include-invisible-text` | Include PDF `3 Tr` invisible text layers (e.g., OCR layers) |

---

## Comparison (`--diff`)

```sh
vellum --diff A.pdf B.pdf [--dpi=144] [--page-range=RANGE] [--diff-png=diff.png]
```

Compares matching pages at the word and pixel level, emitting structured JSON (`changed_pixels`, percentage, added/removed/unchanged word boxes) and optional highlighted diff PNGs.

---

## Writing, Encryption & Signing

| Option | Description |
| --- | --- |
| `--object-streams=disable\|preserve\|generate` | Control PDF 1.5 compressed `/ObjStm` generation |
| `--compress-streams=y\|n`, `--qdf`, `--linearize`, `--incremental` | Output formatting, Fast Web View linearization, or incremental update |
| `--decrypt` | Remove Standard Security encryption during full rewrite |
| `--encrypt USER OWNER 40\|128\|256 [--use-aes=y\|n] [--encrypt-metadata=y\|n] --` | Encrypt with R2–R6 (RC4-40/128 or AES-128/256) |
| `--update-from-json=FILE`, `--create-from-json=FILE` | Patch an existing PDF or create a new PDF from Vellum JSON v1 |
| `--sign-pdf (--cert=FILE --key=FILE \| --pfx=FILE [--pfx-password-file=FILE] \| --store-id=ID) [options] --` | Append an incremental CMS/PAdES signature (`--rsa-pss`, `--digest=sha256\|sha384\|sha512`, `--signer`, `--reason`, `--location`, `--subfilter`, `--visible=PAGE,X0,Y0,X1,Y1`, `--seal=FILE`, `--ink=...`, `--ink-color=R,G,B`) |

---

## Page Assembly, Forms & Redaction

| Option | Description |
| --- | --- |
| `--pages FILE [RANGE] ... --` | Assemble pages across documents (`.` references the primary input) |
| `--split-pages[=N]` | Split output into `N`-page files (`%d` placeholder or `-1`, `-2` suffix) |
| `--rotate=[+\|-]ANGLE[:RANGE]` | Set absolute or relative clockwise rotation in 90° increments |
| `--coalesce-contents` | Merge multi-stream page `/Contents` arrays into one stream |
| `--overlay` / `--underlay FILE [--from=R] [--to=R] [--repeat=R] --` | Composite Form XObject layers over or beneath target pages |
| `--add-attachment FILE [--key=K] [--filename=F] [--mimetype=M] [--description=D] --` | Embed an attachment (`--remove-attachment=KEY` removes one) |
| `--fill-form=FILE`, `--flatten-forms` | Fill AcroForm fields from a JSON object and optionally flatten appearances |
| `--apply-redactions`, `--redact="PAGE:x0,y0,x1,y1[;...]"` | Permanently purge content within visual bounds (requires full rewrite) |

---

## Stamping, Optimization & Conversions

### Watermarks, Headers/Footers & Bates Numbering

- `--watermark=TEXT` or `--watermark --image=FILE` (`--angle`, `--scale`, `--opacity`, `--tiled`, `--order=underlay|overlay`, `--position`, `--color=R,G,B`, `--font`, `--font-size`, `--page-range`)
- `--header-footer` (`--top-left`, `--top-center`, `--top-right`, `--bottom-left`, `--bottom-center`, `--bottom-right`, `--date`, `--filename`; tokens `{page}`, `{total}`, `{date}`, `{filename}`)
- `--bates` (`--prefix`, `--start`, `--digits`, `--suffix`, `--position` corner, `--margin-x`, `--margin-y`, `--page-range`)

### Optimization

```sh
vellum --optimize [--max-image-dpi=150] [--jpeg [--jpeg-quality=85]] \
       [--strip-metadata] [--strip-thumbnails] [--strip-piece-info] \
       [--no-deduplicate] [--no-gc] [--object-streams=disable] INPUT OUTPUT
```

### Bidirectional Conversions, PDF/A-2b & Auto-Tagging

| Option | Description |
| --- | --- |
| `--from-images[=native] IMG1 [IMG2 ...] OUTPUT.pdf` | Combine PNG/JPEG images into a multi-page PDF (A4 fit or native dimensions) |
| `--from-markdown INPUT.md OUTPUT.pdf` | Render UTF-8 Markdown (headings, emphasis, lists, code, links, tables) to PDF |
| `--from-html INPUT.html OUTPUT.pdf` | Render semantic UTF-8 HTML to PDF |
| `--export-html INPUT.pdf OUTPUT.html` | Export layout-ordered standalone HTML5 with embedded base64 PNG figures |
| `--export-docx INPUT.pdf OUTPUT.docx` | Export editable OOXML Word document (`.docx`) |
| `--export-xlsx INPUT.pdf OUTPUT.xlsx` | Detect tables and export multi-sheet OOXML Excel workbook (`.xlsx`) |
| `--convert-pdfa=2b INPUT.pdf OUTPUT.pdf` | Auto-repair and convert to checked PDF/A-2b (sRGB OutputIntent, XMP, Flate, font embedding) |
| `--auto-tag INPUT.pdf OUTPUT.pdf` | Generate Tagged PDF `/StructTreeRoot`, `/ParentTree`, and `BDC /MCID` tags |
