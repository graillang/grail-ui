# Grail UI Design Rules

Strict industrial-design and geometric invariants for Grail UI and host
applications (starting with Mothership). Every rule here is expressed as a
measurable formula, token table, or forbidden anti-pattern and is backed by
`$no_alloc` primitives in `ui_tokens`, `ui_geometry`, `ui_controls`,
`ui_segments`, and `ui_paint`.

---

## 1. Concentric Corner Radius Law

Nested rounded rectangles **must** share a common center of curvature so the
visual band between an outer frame and its nested child stays uniform around
every corner.

### 1.1 Exact Formula

For an outer container with corner radius $R_{\text{outer}}$ and inner margin
$\text{inset} \ge 0$:

$$
R_{\text{inner}} =
\begin{cases}
0 & \text{if } R_{\text{outer}} \le 0 \\
\max\!\big(R_{\min},\; R_{\text{outer}} - \text{inset}\big) & \text{if } R_{\text{outer}} > 0
\end{cases}
$$

- **Border / fill pairs** (`ui_geometry::framed`, `ui_geometry::inset_rounded`):
  $R_{\min} = 0$, so a 1 px border around an $R = 8$ dock has exact inner fill
  radius $R_{\text{fill}} = 7$ (never $7.5$, never $8$).
- **Outward focus / routing strokes** (`ui_geometry::outset_rounded`):
  When a selection or drop highlight grows from 1 px to $w$ px outside the
  editable card bounds, the outer border radius grows concentrically:
  $R_{\text{border}} = R_{\text{card}} + w$ (if $R_{\text{card}} > 0$, else $0$).
- **Nested wells & controls inside padded containers**
  (`ui_tokens::concentric_radius_min`, `ui_geometry::inset_rounded_min`):
  When an inner well or control sits at inset $(\Delta x, \Delta y)$ inside a
  rounded card, use $\text{inset}_{\text{eff}} = \max(\Delta x, \Delta y)$ so
  the inner corner never intrudes into the margin, and clamp to $R_{\min} = 2$
  (`RADIUS_MICRO`) when the child should remain softly rounded, or $R_{\min} = 0$
  for flush sharp plot interiors.
- **Clamping on small boxes**: Every effective corner radius is clamped to
  $\min(w, h) / 2$. On a box with independent per-corner radii $(tl, tr, br, bl)$,
  if any adjacent pair exceeds its edge length, all four corners scale by
  $k = \min\!\big(1,\; \frac{w}{tl+tr},\; \frac{w}{bl+br},\; \frac{h}{tl+bl},\; \frac{h}{tr+br}\big)$.

### 1.2 Radius Token Ladder (`ui_tokens`)

Use only integer radii from this ladder (1 px border fills subtract 1, yielding
exact integer inner radii; half-pixel radii like `6.5`, `5.5`, `3.5` are
forbidden):

| Token | Logical px | Border fill (`-1`) | Typical Use |
|---|---:|---:|---|
| `RADIUS_NONE` | `0` | `0` | Full-bleed bars, docked split panes, timeline clips, piano-roll notes |
| `RADIUS_MICRO` | `2` | `1` | Micro badges, recessed scope wells inside `R=10` cards at 8 px pad |
| `RADIUS_SMALL` | `4` | `3` | Compact inline controls (18–24 px), piano keys, `inset = 4` inside `R=8` |
| `RADIUS_CONTROL` | `6` | `5` | Standard bar controls (24–28 px), transport pads, `inset = 2` inside `R=8` |
| `RADIUS_PANEL` | `8` | `7` | Grouped header docks (30–32 px), popovers, compact cards |
| `RADIUS_CARD` | `10` | `9` | Primary Patch module cards (`inset = 8` → `R_well = 2`; `inset = 4` → `R_ctrl = 6`) |
| `RADIUS_SHEET` | `12` | `11` | Modal dialogs and floating sheets (`inset = 8` → `R_child = 4`) |
| `pill_radius(w, h)` | $\min(w,h)/2$ | — | Circular dots, status LEDs, full pills, scrollbar thumbs |

### 1.3 Per-Corner Masking (`ui_geometry::Corners`, `ui_paint::plate_corners`)

- **Attached card header bars**: Round **only** top-left and top-right
  (`corners_top(r)`). Bottom corners must be `0` so the header meets the card
  body cleanly with no pinched notches.
- **Attached footers**: Round **only** bottom-left and bottom-right
  (`corners_bottom(r)`).
- **Contiguous segmented bars** (`ui_segments::cell_corners`):
  - Single cell (`count == 1`): `corners_all(r)`
  - First cell (`index == 0`): `corners_left(r)`
  - Interior cell (`0 < index < count - 1`): `corners_all(0.0)`
  - Last cell (`index == count - 1`): `corners_right(r)`
- **State invariance**: Hovering, pressing, focusing, or activating a control
  **must never** change its corner radius.

### 1.4 Curve Smoothness & Antialiasing

- Vector arcs and rings must bound chord sagitta error to $\le 0.15$ physical
  pixels: $n \ge \lceil |\Delta\theta| \sqrt{r \cdot s} \rceil + 1$.
- Rounded plates use a symmetric 1 physical pixel coverage fringe
  ($\pm 0.5 / s$ logical around the exact contour), clipped to the parent box.

---

## 2. Strict 1:1 Aspect & Pixel-Grid Discipline

### 2.1 Zero Anisotropic Stretching

- Chrome, text, icons, logos, circular dials, sockets, and rounded corners
  **must** render with isotropic scale $s_x = s_y$.
- Never apply a non-uniform viewport (`sx != sy`) to UI chrome or circular
  controls. When fitting a surface or icon into a rectangular container, use
  `ui_geometry::uniform_scale(sx, sy)`, `ui_geometry::aspect_fit(bounds, w, h)`,
  or `ui_geometry::square_in(bounds)`.

### 2.2 Integer Pixel-Edge Snapping

- Snap **shared edges**, never widths independently:
  `ui_geometry::pixels(rect, scale)` computes
  $x_0 = \text{round}(x \cdot s)$, $x_1 = \text{round}((x + w) \cdot s)$,
  $w_{\text{px}} = x_1 - x_0$. Adjacent controls share exact edge coordinates
  with zero 1 px cracks or double-painted seams.
- **1 px hairline rule**: Structural dividers use exact thickness
  `ui_geometry::hairline(scale) = 1.0 / scale` (one physical pixel) anchored at
  a snapped pixel edge.
- **Symmetric insets**: Square controls and icon tiles must have $\Delta x = \Delta y$.
  Horizontal bars and cards must keep equal left and right outer margins.

---

## 3. Spatial Rhythm & Control Proportions

### 3.1 Base Grid (`ui_tokens`)

- Primary spatial grid: **`GRID = 4` px**. All container padding, inter-control
  gaps, bar heights, and section offsets belong to multiples of 4 px.
- Micro-step: **`GRID_MICRO = 2` px**, permitted **only** for 1 px border pairs,
  tight keycap insets, or optical nudges.
- Standard spacing tokens:
  - `GAP_TIGHT = 2` (keycap gutter, tight icon-group seam)
  - `GAP_MICRO = 4` (adjacent pills, header tool chips)
  - `GAP_COMPACT = 6` (scope-to-meter split inside dense cards)
  - `GAP_STANDARD = 8` (standard inter-section gap)
  - `PAD_MICRO = 4`, `PAD_COMPACT = 8`, `PAD_STANDARD = 12`, `PAD_SHEET = 16`

### 3.2 Control Height Tiers

| Tier | Token | Height | Default Radius | Min Horiz. Pad | Use |
|---|---|---:|---:|---:|---|
| Micro | `HEIGHT_MICRO` | `18 px` | `4 px` (`RADIUS_SMALL`) | `6 px` | Card header chips (`Env`, `Solo`, `→`), power/zoom icon tiles, inline badges |
| Compact | `HEIGHT_COMPACT` | `24 px` | `4–6 px` | `8 px` | Segmented waveform/mode strips, inline dropdowns, compact buttons |
| Standard | `HEIGHT_STANDARD` | `28 px` | `6 px` (`RADIUS_CONTROL`) | `10 px` | Card title bars, toolbar/header buttons, transport pads, param rows |
| Dock | `HEIGHT_DOCK` | `32 px` | `8 px` (`RADIUS_PANEL`) | `12 px` | Grouped header docks, footer strip, primary modal actions |
| Header | `HEIGHT_HEADER` | `36 px` (34 min) | `0 px` (`RADIUS_NONE`) | `12 px` | Full-bleed top application bar |

### 3.3 Hit Targets vs. Visual Bounds

- Visual insets **never** shrink the interactive hit rectangle. Always route
  pointer events against the full cell bounds and inset only the painted face
  (`ui_controls::inset`).
- Minimum comfortable pointer hit target: **`HIT_MIN = 24 × 24` px**
  (**`HIT_TOOL_MIN = 22 × 22` px** for dense card-header icon tools).
- For visual glyphs or tiles smaller than the minimum hit size (e.g., an
  18 × 18 power or zoom icon), symmetrically expand the hit rectangle with
  `ui_geometry::hit_expand(visual, HIT_TOOL_MIN, HIT_TOOL_MIN)` or
  `ui_controls::hit_expanded(control, min_w, min_h, x, y)`.

---

## 4. Stroke, Elevation & Surface Contrast Grammar

### 4.1 Border Weights & Rim Lighting

- **Resting chrome**: `STROKE_HAIRLINE = 1.0` logical px.
- **Focus / drop / multi-select**: `STROKE_FOCUS = 2.0` logical px, grown
  *outward* (`ui_geometry::outset_rounded`) so interior controls and ports never
  shift by a single pixel.
- **Raised surfaces** (buttons, keycaps, cards): Subtle top-lit gradient
  (`+2%` to `+5%` luminance lift at top rest; `+5%` to `+10%` on hover) inside a
  top-lit 1 px rim (`rim_top` slightly brighter than `rim_bottom`).
- **Recessed surfaces** (scope wells, numeric fields, dropdowns, meter tracks):
  Darker top-to-bottom interior with a 1 px inner top shadow lip and calmer
  hairline frame so concave wells read unambiguously against raised keycaps.

### 4.2 State Luminance & Contrast Floor (`ui_paint::contrast_ratio`)

- Primary text, titles, and numeric readouts: WCAG contrast ratio **$\ge 4.5:1$**
  against their immediate face background (including `theme.on_accent` over
  every solid accent fill).
- Secondary/muted labels, active icons, focus rings, and interactive borders:
  contrast ratio **$\ge 3.0:1$** against their resting surface.
- Disabled controls: retain shape and legibility without hover or focus rings
  (`ui_controls::hit` returns `false`, `Face.ring` returns `None`).

### 4.3 Forbidden Anti-Patterns

1. **No colliding underlines inside rounded pills**: Never draw a rectangular
   underline that touches or clips a rounded corner curve. Use
   `ui_controls::tab_indicator_rect(box, radius, thickness)` which enforces
   horizontal corner clearance `ceil(radius) + 2`, or switch to a tinted fill /
   centered indicator dot when `None` is returned.
2. **No double borders**: Inside a shared `seg_frame` or docked split, never
   paint individual cell outlines; paint a single 1 px interior hairline divider.
3. **No radius drift across states**: Active, hover, pressed, and resting states
   of the same control must share identical corner radii.
4. **No sharp header over a rounded card**: Never paint a 0 px `panel_header`
   over a rounded `card_chrome`; use `corners_top(card_fill_radius)`.
5. **No half-pixel corner radii**: Use integer radii from the token ladder.
6. **No off-axis icon gaps**: Symmetric glyphs (power symbol, rotary dials,
   chevrons) must align strictly to cardinal/compass axes.
7. **No anisotropic distortion**: Never stretch circular rings, icons, or text.
8. **No double-premultiplied alpha**: See §6.4.

---

## 5. Icon & Vector Geometry Grammar

### 5.1 Grid, Stroke Weight & Optical Centering

- Standard icon boxes are **even integers**: `12 × 12`, `14 × 14`, `16 × 16`,
  `20 × 20` px, extracted via `ui_geometry::square_in(bounds)`.
- Uniform stroke ladder (`ui_tokens`):
  - `12–15 px` icons: **`ICON_STROKE_SM = 1.5` px**
  - `16–19 px` icons: **`ICON_STROKE_MD = 1.75` px**
  - `20+ px` icons: **`ICON_STROKE_LG = 2.0` px**
  Never mix arbitrary weights (`1.3`, `1.35`, `1.4`, `1.55`) within one icon set.
- Optical centering:
  - Asymmetric triangles (Play icon) shift $+0.08 \cdot w$ horizontally so visual
    mass centers in the button.
  - Power symbol ring shifts $+0.03 \cdot h$ downward so the protruding 12
    o'clock stem produces equal top and bottom ink margins.

### 5.2 Compass Angle Convention

All Grail UI circular primitives (`ui_tokens`, `ui_geometry::power_icon`,
`ui_geometry::dial_geometry`) use **compass angles**:

- `0.0` = **12 o'clock** $(0, -1)$
- $+\pi/2$ = **3 o'clock** $(+1, 0)$
- $\pm\pi$ = **6 o'clock** $(0, +1)$
- $-\pi/2$ = **9 o'clock** $(-1, 0)$

Direction vector for angle $\theta$: $(\sin\theta,\; -\cos\theta)$.

### 5.3 Power Symbol & Rotary Dial Contracts

- **Power icon** (`ui_geometry::power_icon`):
  - Arc gap is strictly symmetric about 12 o'clock (`ANGLE_TOP = 0.0`):
    $\theta_{\text{start}} = +\text{POWER\_GAP} = +0.65\text{ rad}$,
    $\theta_{\text{end}} = 2\pi - 0.65\text{ rad}$ (midpoint exactly $\pi$, 6 o'clock).
  - Stem lies strictly on $x = c_x$ inside the 12 o'clock gap from
    $y_0 = c_y - r - 0.55 \cdot \text{stroke}$ to $y_1 = c_y - 0.08 \cdot r$.
- **Rotary dial** (`ui_geometry::dial_geometry`):
  - Exact $270^\circ$ sweep symmetric about 12 o'clock:
    `DIAL_START = -3*PI/4` ($-135^\circ$) to `DIAL_END = +3*PI/4` ($+135^\circ$).
  - Normalized `0.5` points straight up at `0.0` (12 o'clock).

---

## 6. Typography & Numeric Alignment

### 6.1 Tabular Numerals

- All live or scrubbable numeric readouts (BPM, bar.beat.step, Hz/kHz, dB, ms,
  %, cents, ratios, sample-rate/buffer counters) **must** use tabular figures
  (`ui_type::Style { tabular: true, .. }`, OpenType `tnum`) so changing digits
  never jitter horizontally or re-wrap neighboring labels.

### 6.2 Optical Vertical Centering

- Never hardcode mixed font heights (`10`, `11`, `12`, `13`) across sibling
  controls. Measure the font's actual cap/ascent height once per style and
  center every label with a single helper:
  `ui_geometry::center_y(bounds, cap_height, optical_dy)`.

### 6.3 Truncation & Clearance

- Horizontal text clearance inside pills/cells: minimum `4 px` (micro), `6 px`
  (compact), `8 px` (standard) on each side.
- Use one consistent Unicode ellipsis `"…"` (`U+2026`) measured with the **exact
  same font style** as the truncated string (never mix `"…"` and `"..."`, and
  never subtract a magic pixel constant for ellipsis width).

### 6.4 Straight-Alpha Rendering Discipline

- `ui_paint` vertices and `ui_type` glyph masks produce **straight (unpremultiplied)
  RGBA** where RGB carries the true surface/ink color and A carries linear
  coverage in $[0, 1]$.
- Hosts must composite with standard straight-alpha blending
  (`SRC_ALPHA`, `ONE_MINUS_SRC_ALPHA`) and **never** premultiply RGB by alpha
  before upload or apply opacity twice (which darkens anti-aliased fringes and
  thins light-on-dark glyphs).
