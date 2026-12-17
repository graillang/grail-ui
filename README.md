# Grail UI text

Optional package. Point a Grail path dependency at `text/` and `use ui_type;`.
Minimum supported: HarfBuzz 15.2 with its raster library. The linker needs
`harfbuzz` and `harfbuzz-raster`; neither is needed by the geometry package.
Checked on Linux x86-64 with the pinned compiler.

```grl
style := ui_type::Style { px: 13.0 * scale, weight: 500.0, tabular: true };
run := ui_type::raster(font_bytes, label_bytes, style);
```

Call on label, font, style or physical scale changes, not each frame. Both
inputs are borrowed byte views. Use a trusted outline font (face zero) and
one horizontal UTF-8 segment. HarfBuzz guesses segment properties; no bidi
layout, fallback or line breaking. `wght` and `tnum` require font support.

`Some(run)` owns `w × h` pixels, top row first, pitch `4 * w`, byte order
R G B A (white with straight grayscale coverage in alpha). Place at
`(pen + left, baseline - top)` and move the pen by `advance`, not `w`.
All distances are physical pixels. `glyphs` counts shaped glyphs, not bytes.

`None` means no drawable run, including invalid input, unsupported glyphs,
blank text or excess size. Limits for labels: 64 MiB font, 1024 text bytes
and glyphs, 1–256 px/em, weight 1–1000, advance up to 8192 px and copied
mask up to 8192 bytes/row, 1024 rows and 2 MiB. These checks do not bound
HarfBuzz internal allocations or sandbox font parsing.

Run `grail check` and `grail test` here. Set `ADWAITA_SANS_TTF` to the path
of the variable AdwaitaSans-Regular.ttf if not installed under
`/usr/share/fonts/Adwaita/`. No font is distributed with the package.

## Changelog

- 0.1.0: Shape and rasterize a label into a single coverage bitmap with bearings and advance.
