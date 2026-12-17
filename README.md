# Grail UI

Shared native UI for Grail applications, released under the [MIT License](LICENSE). Mothership is the first consumer; a
Borg desktop client should be able to use the same library without pulling a
window system into `borg`, `borgd`, or a headless test.

Build each capability in a real product. Keep musical state, sessions and
commands in the applications. Share the mechanics of drawing and interacting,
not a single look or a mandatory application shell.

## Available now

[Optional Linux accessibility](access/) publishes a read-only window tree
through AccessKit and AT-SPI. No access library is linked into the core.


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
Draw each `ui_segments::cell(strip, index)` with the host painter. On pointer
press, pass the same strip and local coordinates to `ui_segments::hit`. Both
return `None` for unavailable targets. Selection, labels and callbacks stay in
the host. Mothership's preset source switch is the first consumer.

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
REV=$(git ls-remote https://github.com/sashaduke/grail-ui.git HEAD | cut -f1)
grail add --git https://github.com/sashaduke/grail-ui.git --rev "$REV" grail-ui
```

## Optional text package

[grail-ui-text](text/) shapes and rasterizes small horizontal labels using
HarfBuzz. It is separate so geometry-only users do not link a font engine.
Grail resolves Git packages at the repository root, so a `text-v*` tag points
at the exact `text/` subtree, including its manifest and license. Pin that
revision as a second dependency if your build provides the native libraries:

```sh
grail add --git https://github.com/sashaduke/grail-ui.git --rev 4aff081ad48f5282ae635cae4fd5f3db8234c8a6 grail-ui-text
```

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
