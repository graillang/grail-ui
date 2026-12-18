# Grail UI text

Optional package. Point a Grail path dependency at `text/` and `use ui_type;`.
Minimum supported: HarfBuzz 15.2 with its raster library. The linker needs
`harfbuzz` and `harfbuzz-raster`; neither is needed by the geometry package.
Checked on Linux x86-64 with the pinned compiler.

```grl
style := ui_type::Style { px: 13.0 * scale, weight: 500.0, tabular: true };
run := ui_type::raster(font_bytes, label_bytes, style);
```

For counters and timers, `tabular: true` requests OpenType `tnum` during
layout and rasterization, including fallback. Use `false` to
keep the font's default figures. No widths are synthesized for fonts without
`tnum`. Include `tabular` in cache keys when switching styles.

`Style.optical_pt` sets the `opsz` axis in points (0–256; omitted or zero
keeps the font default). HarfBuzz clamps to the font's axis range and ignores
unsupported axes. At 96 logical pixels/inch, a 20 px heading uses
`px: 20.0 * scale, optical_pt: 15.0` at every display scale. Use the same
style for layout and rasterization and include `optical_pt` in cache keys.

For labels sharing a style, `ui_type::raster_batch(&font, &names, style,
|index, result| { ... })` opens the font once. `names` is a `string[]`.
The callback receives a `Run?` for every entry in input order, including
`None` for each failed label. Consume or upload it before moving on to
avoid retaining the entire batch. Each run has the same bounds as `raster`.

Call on label, font, style or physical scale changes, not each frame. Both
inputs are borrowed byte views. Use a trusted outline font (face zero) and
one horizontal UTF-8 segment per raster call. HarfBuzz guesses segment
properties; no bidi layout. `wght` and `tnum` require font support.

`Some(run)` owns `w × h` pixels, top row first, pitch `4 * w`, byte order
R G B A (white with straight grayscale coverage in alpha). Place at
`(pen + left, baseline - top)` and move the pen by `advance`, not `w`.
All distances are physical pixels. `glyphs` counts shaped glyphs, not bytes.

`None` means no drawable run, including invalid input, unsupported glyphs,
blank text or excess size. Limits for labels: 64 MiB font, 1024 text bytes
and glyphs, 1–256 px/em, weight 1–1000, advance up to 8192 px and copied
mask up to 8192 bytes/row, 1024 rows and 2 MiB. These checks do not bound
HarfBuzz internal allocations or sandbox font parsing.

## Optional color fallback for labels

`ui_type::color_line(font, emoji, text, style, rgb) -> ColorLine?` uses a
trusted outline primary and a trusted color fallback (face zero). Pass
`rgb` as `0xRRGGBB`. The result's `line` has the same logical byte clusters
and advances as an unwrapped `layout_with_fallback` using these fonts.
Upload `image` as **straight RGBA** and draw at `(pen + left, baseline - top)`
with straight-alpha blending, no tint or additional premultiplication.
Cache by font set, text, style and ink color.

For wrapped text with a second outline face, pass the color font as the
last argument of `layout_with_fallback(font, fallback, text, style, width, emoji)`.
Paint each line with `line.color` set via
`color_line(font, emoji, text[line.start..line.end], style, rgb, fallback)`.
Use `raster_with_fallback` otherwise. If color painting fails, remeasure
without the color font. The two outline faces take precedence over color.

Only missing primary clusters switch faces. Symbols already covered by the
primary may stay monochrome even with an emoji variation selector. Use the
normal outline path on `None` (no color fallback selected, missing glyphs,
unsupported paint or invalid input). Tested on Linux with Noto Color Emoji
(CBDT/CBLC) and HarfBuzz raster 15.2 with PNG support. No font is bundled.

Set `NOTO_EMOJI_TTF` to a local Noto Color Emoji font when running `grail test`
to check the paint output and cluster metrics at four scales.

Use one short LTR segment, not mixed-direction text. Limits: 1024 UTF-8
bytes and glyphs, 64 color glyphs, output up to 4096 × 512 pixels and
524288 pixels total. The fallback layer paints over the outline layer.

## Transcript fragments

`ui_type::layout(font_bytes, text_bytes, style, width) -> Line[]` measures
up to 4096 UTF-8 bytes of LTR text without rendering. `width` is in physical
pixels. Lines and clusters have absolute half-open byte ranges `start..end`
and an `advance`. Each line's `clusters` are caret intervals: `x` through
`x + advance` relative to the line origin. Use their midpoints for hit tests.
A cluster can span several code points or glyphs.

LF, CRLF and CR separate lines and are excluded from ranges. Empty lines,
including after a trailing break, are retained. Soft wrapping prefers breaks
after ASCII spaces or tabs, preserving them; otherwise it breaks at shaped
clusters. Even at zero width one cluster advances. Tabs use font metrics,
not tab stops. Missing glyphs retain the font's `.notdef` advance. Raster
still returns `None` for missing glyphs or no ink. For text that should
remain readable when only some characters are supported, use
`raster_with_boxes` to keep the font’s `.notdef` glyph instead.

For a second outline font, call `layout_with_fallback(primary, alternate,
text, style, width)` and `raster_with_fallback(primary, alternate, text,
style)` with the same two borrowed byte slices. For LTR text only, missing
clusters switch to the alternate face where both fonts agree on the outer
cluster boundaries and the alternate covers the whole span. Otherwise keep
the primary missing-glyph box. The alternate opens only on a miss; an empty
or unreadable face disables substitution. This is not script itemization,
locale selection or color emoji support. Both fonts use face zero.

Lines are reshaped as standalone slices and limited to 1024 bytes and glyphs.
Very wide requests are capped to leave room for overhang and a two-em mask;
actual ink bounds are checked by raster. Invalid inputs, unsupported cluster
order or an indivisible cluster exceeding slice limits return `[]`.

## Fractional outlines

`raster_with_fallback(font, fallback, bytes, style, phase)` accepts a final
optional integer from 0 (default) to 3. It shifts the outline right by
`phase / 4` physical pixels without changing the advance. Other values
return `None`. For a nonnegative physical x, round `4*x` to an integer q,
include `q % 4` in the cache key, then place the mask at `q / 4 + run.left`
using integer division. Do not shift the texture a second time.

## Optional bidirectional runs (Linux and Windows)

`ui_bidi::resolve(text, breaks) -> Paragraph?` maps logical UTF-8 bytes to
visual runs, **not pixels or caret positions**. This separate module loads
`libfribidi.so.0` on Linux or `libfribidi-0.dll` on Windows at runtime.
On Windows the optional loader searches the application directory and
System32, **not** the working directory or PATH. Place the library beside
the executable. The main text imports are `harfbuzz.dll` and
`harfbuzz-raster.dll`; link the raster library against that same core DLL.

Verified with FriBidi 1.0.18 on x86-64 Linux and the Windows x86-64 build
under Wine 11.23 (MinGW HarfBuzz 15.2, Adwaita Sans and Noto Sans CJK;
no PNG support in this Windows build). This does not test native Windows
input, DirectWrite, macOS or a display driver.

Existing LTR APIs are unchanged. Set `TEST_FRIBIDI=1` to require
the optional library when running the package tests.

Pass one nonempty paragraph of up to 4096 bytes, without paragraph
separators. `breaks` contains strictly increasing interior byte offsets of
soft wraps; use `&u64[]` for one line. Choose breaks at shaping-cluster
boundaries. The resolver checks UTF-8 boundaries only. Invalid input,
missing libraries or symbols and resolution errors return `None`.

`rtl` is the paragraph direction (first strong, otherwise LTR). `lines`
contains one array per line, in reading sequence from top to bottom. Each
array lists runs from left to right. Every `Run` covers `[start, end)` in
the original paragraph, including controls. Odd `level` means RTL.

For a wrapped message, resolve the whole paragraph with the chosen break
(here after `Status: `), then give `visual_line` the **same** paragraph
and one line of runs. Use a trusted face covering the text or provide a
second outline face as the fallback (`b""` disables it).

```grl
message := "Status: שלום 42";
p := ui_bidi::resolve(message.bytes(), &u64[8]).expect("bidi resolution");
for runs in &p.lines {
    line := ui_type::visual_line(font, fallback, message.bytes(), style, runs)
        .expect("display line");
    // Place line.image at (origin + left, baseline - top), advancing
    // the baseline per line. Skip texture creation when image.w == 0.
}
```

Each `VisualLine` has a physical-pixel `advance`, one RGBA `image` and
left-to-right `clusters` from the same glyphs. For each `VisualCluster`,
`x` is relative to the line origin, not the image. Its logical UTF-8 range
is `[start, end)`; when `rtl`, the left edge maps to `end`, otherwise to
`start`. Highlight intersecting visual intervals separately and copy the
logical bytes. Zero-width controls need no highlight. To edit, pass each
`VisualLine` and its paragraph-relative byte bounds to `ui_type::edit_line`.
It preserves each physical position and direction but orders `Line.clusters`
by source byte. Offset these ranges into the document before passing them
to the editor. `click` and `vertical` use visual positions. `step` and
`delete` use logical order. `ui_edit::caret_x` uses the leading edge of
the next cluster when two positions share a logical byte offset.

The renderer sets HarfBuzz direction explicitly and splits on script
changes. Common and Inherited characters follow the previous script or,
at the start, the first strong script. This is not full Script_Extensions
itemization. Missing glyphs use the existing fallback/box policy. Supply
unmodified resolver output; byte coverage and bounds are checked, not
whether levels match the paragraph. Wrapping, hit testing and selection
are caller policies. Lines exceeding 1024 bytes or glyphs, invalid ranges
and raster failures return `None`. Blank lines with advances have a
zero-sized image.

## Editing a prompt

`use ui_edit;` and create `mut e := ui_edit::empty();`. `e.text()` is a
borrowed view of committed text. `e.anchor()` and `e.caret()` are UTF-8
byte offsets; `e.selected()` borrows the ordered selection for copying.

- Pass a fresh `ui_type::layout` of `e.text()` after each committed change.
  `e.step(&lines, forward, extend)` moves or extends by one cluster;
  `e.click(&lines[i], x, extend)` uses physical x relative to the line.
  `e.select_all()` selects everything. `e.delete(&lines, forward)` removes
  the selection or one cluster (`false` for backspace). When a splice joins
  two sides into a cluster (e.g. by adding an emoji joiner), the caret snaps
  to its end. This uses HarfBuzz without font-specific ligatures; navigation
  uses the actual layout and may treat a ligature as one edit unit. Neither
  promises full Unicode grapheme segmentation.
- `e.mark(bytes)` replaces only the IME preview. `e.marked()` borrows it;
  `e.display()` returns an owned copy with the preview over the selection.
  Navigation, selection and deletion are ignored during composition.
  `e.cancel()` or `e.mark("")` drops the preview, preserving the selection.
- `e.insert(bytes)` commits typing, paste or final IME text over the selection
  and clears the preview. Empty inserts are rejected. Insert and mark return
  `false` without mutation for invalid UTF-8, NUL, CR, LF or results exceeding
  4096 bytes. `ui_edit::multiline()` also permits CR, LF and CRLF; the last
  is a single edit stop. `e.vertical(&lines, down, extend)` moves to the
  nearest horizontal position on the next or previous visual line. Supply
  the layout of the complete committed text. The host owns input and clipboard APIs.

- After loading a document, call `e.history(true)` to start a fresh undo
  history. It is off by default. Each insert or deletion is one edit. Up
  to 32 previous texts and selections are kept in memory. `e.undo()` and
  `e.redo()` return false on an empty stack or during preedit. Set `e.first`
  to the first visible row if it should follow undo; clamp it after reflow.
  A new edit clears redo. `e.history(false)` drops both stacks.

Run `grail check` and `grail test` here. Set `ADWAITA_SANS_TTF` to the path
of the variable AdwaitaSans-Regular.ttf if not installed under
`/usr/share/fonts/Adwaita/`. Set `NOTO_SANS_CJK_TTC` to `NotoSansCJK-Regular.ttc` to
also test Japanese fallback, wrapping and caret positions. No font is
distributed with the package.

## Changelog

- 0.13.0: `edit_line` and `caret_x` for mixed-direction editing.
- 0.12.0: Quarter-pixel horizontal phases for outline masks.

- 0.11.1: Load optional FriBidi on Windows without importing `dl.dll`.

- 0.11.0: Wrap LTR lines using both outline and bitmap color fallback.
- 0.10.0: Opt into bounded undo and redo for text, selection and viewport.
- 0.7.0: Use the same optional fallback face in LTR layout and rasterization.
- 0.6.0: Opt into scale-independent optical sizing with `Style.optical_pt`.
- 0.4.0: Add multiline editing, hard-break navigation and vertical movement.
- 0.3.0: Add `ui_edit` for cluster-based prompt editing and IME preview.
- 0.2.0: Measure and wrap bounded LTR fragments with UTF-8 caret ranges.
- 0.1.0: Shape and rasterize a label into a single coverage bitmap with bearings and advance.
