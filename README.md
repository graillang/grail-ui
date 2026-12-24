# Grail UI

Shared native UI for Grail applications, released under the [MIT License](LICENSE).
The core has no window system dependency. Mothership and the optional
Borg desktop client use it without adding one to terminal clients, daemons
or headless tests.

Build each capability in a real product. Keep musical state, sessions and
commands in the applications. Share the mechanics of drawing and interacting,
not a single look or a mandatory application shell.

## Available now

[Optional Linux accessibility](access/) publishes a read-only window tree
through AccessKit and AT-SPI. No access library is linked into the core.

### Design rules and tokens

See [DESIGN_RULES.md](DESIGN_RULES.md) for the mathematical industrial-design
rules (concentric corner radii, 1:1 aspect and integer edge snapping, 4 px
spatial rhythm, control height tiers, contrast floors, compass icon/dial
geometry, and tabular numeric alignment).

`ui_tokens` provides the integer radius ladder (`RADIUS_NONE`..`RADIUS_SHEET`),
4 px grid and spacing constants, control height tiers, stroke/icon weights,
compass dial/power angles, and concentric radius helpers (`concentric_radius`,
`concentric_radius_min`, `grid_snap`, `pill_radius`, `clamp_radius`,
`icon_stroke`, `dial_angle`).

`ui_geometry` adds concentric `RoundedRect`, per-corner `Corners`, paired
`Framed` rim/fill geometry (`inset_rounded`, `outset_rounded`, `framed`),
1:1 aspect and optical alignment helpers (`hairline`, `uniform_scale`,
`square_in`, `aspect_fit`, `center_in`, `center_y`, `hit_expand`), and exact
compass specs (`power_icon` with a 12-o'clock-symmetric gap, `dial_geometry`
with an exact 270° sweep). `ui_paint::plate_corners` renders independent
per-corner antialiased surfaces (top-rounded card headers, segmented end-caps)
in the existing `Surface`, and `ui_paint::contrast_ratio` checks WCAG 2.1
contrast. `ui_controls::hit_expanded` and `tab_indicator_rect` separate hit
expansion and non-colliding pill indicators from visual bounds, and
`ui_segments::cell_corners` assigns outer end-cap radii to contiguous strips.

### Controls and paint

Use `ui_controls::Control` with the application's role, bounds and state.
`hit` keeps the entire half-open target active (unless disabled); `resolve`
returns a face with an optional focus ring, selected-tab indicator and
foreground. Insets affect the visible surface only. The host supplies a
`Theme`, accent and text metrics. Use a contrasting `on_accent` and check
contrast against your actual colors. A tool or tab can have no fill at rest.
The host owns focus order, command dispatch and accessible names.

`ui_paint::plate` fills one reusable `Surface`. Submit `vertices(&surface)`
as unindexed triangles with straight-alpha blending before reusing it. A
vertex is eight f32 values: logical x/y, normalized r/g/b/a, and two zeros
for texture coordinates. Radius zero emits a quad. Positive radii add a
coverage fringe up to half a physical pixel outside the box; pass the local
backing scale including zoom and clip at parent edges. Colors and `mix` use
0xRRGGBB in the host's component space. See `tests/controls.grl` for bounds,
coverage and zero-size contracts. No SDL handle or allocator is needed.

`ui_range::position` and `value` round-trip pixel centers on a horizontal
axis. `value` clamps a captured drag, not the initial hit, and returns `None`
if the axis is too small. `slider` computes a thumb and signed extent from
a normalized neutral point (0 for level, 0.5 for pan). `fill` instead measures
coverage from zero to the full width for a progress or level bar.

### Geometry

`ui_scroll` handles the continuous axis behind lists and variable-height
card grids. Use rows or logical pixels consistently for `View { extent,
visible, offset }`. `reveal` brings a selected interval into view. Give
`thumb(view, track_length, minimum)` the size of the painted track; `None`
means there is no usable travel. On a press in the host's wider hit strip,
store `grab(thumb, local_pointer)` once. Use `drag(thumb, grab_offset,
local_pointer)` immediately and on motion until release. A press outside
the thumb jumps to that position. Round only the final offset for a
row-snapped list. Keep easing, focus, clipping and capture in the host.

This split follows the interaction in Abundance's crafting grid: the
renderer can keep fractional positions, its own materials, text and input
loop. No game assets, scene state or GPU/window library are required.

`ui_geometry::pixel(edge, scale)` snaps a logical coordinate to a physical
pixel edge. `ui_geometry::pixels(rect, scale)` snaps each edge independently
so adjacent rectangles meet. For a single-pixel divider, use the snapped
origin with a **physical** height of one. Keep the logical hit target larger.

`ui_geometry::stroke(width, scale)` gives a symmetric coverage profile
for a line or ring. Both width and returned distances are logical units;
scale includes any local zoom. At distances up to `inner` from the stroke
center, multiply opacity by `peak`. Interpolate linearly to zero at `outer`.
For a ring, apply these distances about the center radius (use a disc if
there is no hole). This is a one-dimensional box filter across the stroke,
not a join, cap or rasterizer.

`ui_geometry::Rect` and `ui_segments::Strip` describe a single row of choices.
For separated cells, `spaced_cell(strip, gap, index)` reserves an integer
`gap` **between** targets, not at the outer edges. `spaced_hit(strip, gap,
x, y)` returns `None` in a gutter. Both reject a negative gap or an entire
row that would need invisible targets. They take constant time, including
for a hit in the last cell. Zero gap gives the contiguous form below.

Draw each `ui_segments::cell(strip, index)` with the host painter. On pointer
press, pass the same strip and local coordinates to `ui_segments::hit`. Both
return `None` for unavailable targets. Selection, labels and callbacks stay in
the host. Mothership's preset source switch is the first consumer.

`ui_split::arrange(span, leading_min, trailing_min, trailing_max, preferred)`
places a divider along either axis. The preference sizes the trailing pane;
`None` means both panes cannot fit. Paint at `divider.edge` and call
`ui_split::grab(divider, pointer, radius)` at press time. For drag motion,
use `ui_split::move_to(divider, pointer - offset)` with the original grab
offset. For keyboard input, pass `divider.edge + delta` instead. Coordinates
are relative to the start of the span.

`ui_rows::reveal(bounds, height, count, first, focus)` keeps the selected
row on screen and returns a half-open visible range. Pass that same view to
`ui_rows::row` and `ui_rows::hit` so the incomplete bottom row is neither
drawn nor clickable. No storage or traversal of offscreen rows is needed.

`ui_motion::rest()` starts an idle spring. Add signed logical pixels with
`spring.push(delta)`, then apply `spring.advance(elapsed_seconds, reduced)`
as a relative displacement. Request frames only while `spring.active()`.
Pass `true` to take the remaining distance immediately. Reversing direction
cancels the old target; replace with `rest()` for an interrupt without motion.
Precise trackpad input can bypass the spring to avoid smoothing OS momentum twice.

Use the compiler in `.grail-toolchain`. Run `grail check` and `grail test`.
The package entry is the headless contract test, not an application. From a
consumer, pin a revision and commit both manifest and lock:

```sh
grail add --git https://github.com/graillang/grail-ui.git --rev 9598e889801837afd168b48769a52d90f29f3fa2 grail-ui
```

## Optional text package

[grail-ui-text](text/) uses HarfBuzz 15.2+ and its raster library for bounded
text runs, including shaping, fallback and editor caret metrics. It is
separate so geometry-only users do not link a font engine.
Grail resolves Git packages at the repository root, so a `text-v*` tag points
at the exact `text/` subtree, including its manifest and license. Pin that
revision as a second dependency if your build provides the native libraries:

```sh
grail add --git https://github.com/graillang/grail-ui.git --rev 05971de4553076eb0927415aa7553157ce5e8156 grail-ui-text
```

The same approach works for the optional `access-v*` package. Check the
[adapter prerequisites](access/) before enabling it on Linux x86-64.

```sh
grail add --git https://github.com/graillang/grail-ui.git --rev 433587eaa23446d50f0a078a58f3a953746cb1a4 grail-ui-access
```

## Android and iOS

`android/` and `ios/` implement `wayland/grail_wl.h`; `phone/` is what they share. The application is
a library that exports `app_main_v1`, which runs on a thread of its own. `android/build.sh OUT.apk
[arm64-v8a|x86_64 ...]` packages `examples/mobile`; Borg's `borg/phone` builds a full app for both.

- A tap is a left click; a drag is finger scrolling. The logical size is what system bars and the
  keyboard leave free: call `gui_vk_set_origin` with `gui_wl_origin_x/y` each frame. Replace the
  renderer when `gui_wl_generation` changes. `gui_wl_wait_event` does not return in the background.
- `gui_wl_set_text_input` raises the keyboard. Autocorrection, gestures and composing scripts edit a
  hidden system field, whose changes arrive as backspaces and text.
- `gui_wl_open_file_dialog` is the photo picker. `gui_wl_take_link` is a link that opened the app.
- Android needs Vulkan 1.3 with descriptor indexing, scalar block layout, buffer device addresses,
  timeline semaphores, dynamic rendering and synchronization2; iOS links MoltenVK.
- Missing: pasting images, accessibility, more than one touch.

## Display assumptions

- Use the current render target's pixel dimensions. Recompute the layout scale
  and rebuild text masks when the backing scale or text preference changes.
  A compositor can resample a fractional-scale buffer. Its scale is not a
  measurement of the monitor's physical DPI.
- Treat RGBA masks as untagged data. The host must choose the render target,
  transfer function, blending and display profile. Neither an HDR surface nor
  a wide-gamut monitor automatically makes a color Display P3.
- Backdrop blur, native gestures, decoration and momentum conventions depend
  on the OS and compositor. Use an opaque surface and keyboard alternatives
  when they are unavailable. An in-app blur can only sample the app's layers.
- Linux checks do not verify Core Text, DirectWrite, Metal or D3D12. Validate
  font selection, text coverage, input and pacing separately on each target.

## Engineering direction

- **Typography.** Measure and draw the same shaped glyph runs. Support fallback,
  optical size, fractional positions, selection and IME. Compare native text with
  HarfBuzz/FreeType on actual hardware before standardizing a backend. Test
  light on dark as well as dark on light: coverage, blending and perceived
  weight interact. Do not stretch a bitmap atlas across monitor scales.
- **Graphics.** Start with Mothership's SDL3 renderer. Keep platform handles
  out of control layout. Snap shared edges once at the target scale, clip to
  the parent, and check hairlines and color blending at fractional DPI.
- **Controls and layout.** One geometry for painting, hit testing and focus.
  Accept application colors, typography and state. Keep layout and painting
  allocation-free in Mothership's steady-state frame path.
- **Input and accessibility.** Commands belong to the host. Controls should
  expose meaning and state, not just pixels. Preserve platform shortcuts,
  keyboard navigation, focus visibility and assistive technology semantics.
- **Motion and performance.** Time-based, interruptible transitions with a
  reduced-motion path. No redraw loop for an idle view. Measure input latency,
  frame pacing and memory under real workloads, not just average FPS.

These are design criteria, not claims of implemented backends. Add a dependency
only with a working consumer. Exercise controls inside the app, keep geometry
and interaction tests headless, and record changes to the public contract.
