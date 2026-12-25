# Vellum in the browser and Node.js

Activate the [Emscripten SDK](https://emscripten.org/docs/getting_started/downloads.html)
in your shell and run these commands from the repository root with Ninja installed.

```sh
cmake --preset emscripten-wasm
cmake --build --preset emscripten-wasm
```

Keep `build/emscripten-wasm/vellum_wasm.mjs` and `vellum_wasm.wasm` together.
Save the following example beside them as `demo.mjs`.

* In Node.js run `node demo.mjs input.pdf`. The example writes `page.png`.
* In a browser serve the directory over HTTP with `input.pdf` and an HTML page
  containing `<script type="module" src="./demo.mjs"></script>`. The script
  displays the first page and prints the extracted text and report to the console.

```js
import createVellum from "./vellum_wasm.mjs";

const v = await createVellum();
const node = typeof window === "undefined";
const pdf = node
  ? await (await import("node:fs/promises")).readFile(process.argv[2])
  : new Uint8Array(await (await fetch("./input.pdf")).arrayBuffer());

function run(operation, ...args) {
  // One zeroed allocation for vellum_buffer_t, vellum_error_t and the PDF.
  if (pdf.byteLength > 0xffffffff - 20) throw new RangeError("PDF exceeds wasm32");
  const out = v._vellum_wasm_alloc(20 + pdf.byteLength);
  if (!out) throw new Error("Out of memory");
  const error = out + 8, input = out + 20;
  try {
    v.HEAPU8.set(pdf, input);
    const status = operation(input, pdf.byteLength, 0, ...args, out, error);
    // Memory can grow during the call. Read the new heap view.
    const view = new DataView(v.HEAPU8.buffer);
    const u32 = p => view.getUint32(p, true);
    if (status) {
      const message = u32(error + 8);
      const detail = message ? v.UTF8ToString(message) : "No message";
      throw new Error(`Vellum ${status} at byte ${u32(error + 4)}: ${detail}`);
    }
    const data = u32(out), size = u32(out + 4);
    return v.HEAPU8.slice(data, data + size); // Copy binary or UTF-8 output.
  } finally {
    v._vellum_buffer_free(out);
    v._vellum_error_free(error);
    v._vellum_wasm_free(out);
  }
}

const decoder = new TextDecoder();
console.log(decoder.decode(run(v._vellum_wasm_extract_text, -1)));
console.log(decoder.decode(run(v._vellum_wasm_extract_markdown, 0)));
console.log(JSON.parse(decoder.decode(run(v._vellum_wasm_check_json))));
const svg = decoder.decode(run(v._vellum_wasm_render_svg, 0));
const png = run(v._vellum_wasm_render_png, 0, 150);
if (node) {
  await (await import("node:fs/promises")).writeFile("page.png", png);
} else {
  const image = new Image();
  image.onload = image.onerror = () => URL.revokeObjectURL(image.src);
  image.src = URL.createObjectURL(new Blob([png], {type: "image/png"}));
  document.body.append(image);
}
```

Each [export](vellum_wasm.hpp) opens the supplied PDF, performs one synchronous
operation and closes the document. The third argument is a pointer to a
NUL-terminated password in module memory, or zero for the empty password.
Pages start at zero. Text and Markdown accept `-1` for all pages. PNG takes a
positive DPI after the page index.

On wasm32 the [C ABI](../../include/vellum/c/vellum.h) uses two 32-bit words
for the output pointer and byte count, and three for the error code, offset
and message pointer. Use the two C release functions for the contents of these
structures. Use `_vellum_wasm_free` for allocations from `_vellum_wasm_alloc`.
