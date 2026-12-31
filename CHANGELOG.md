# Changelog

## Unreleased

- Fixed Android ART `SIGBUS`/`SIGSEGV` process deaths, emoji JNI aborts, and Vulkan shader capability validation (`android/grail_android.c`, `gpu/grail_graphics_crossplatform.patch`):
  - Saved Android ART's kernel `SIGSEGV` and `SIGBUS` (`userfaultfd` Concurrent Mark-Compact GC) dispositions and `sigaltstack` before entering `app_main_v1`, restoring them in `phone_pump` if overwritten by raw `rt_sigaction` stack-guard setup.
  - Replaced `NewStringUTF` with UTF-16 `NewString` conversion (`jstring_from_utf8`) for clipboard, alert, URL, and media paths so 4-byte UTF-8 emojis no longer abort ART JNI, and added missing `env` null guards across JNI helpers.
  - Enabled queried `shaderStorageBufferArrayNonUniformIndexing` and `shaderDemoteToHelperInvocation` features in `gr_vk_abi_device_create`, clearing all Khronos Vulkan Validation errors.
- Fixed Android typing and mobile GPU crashes across Vulkan, JNI, IME, and HarfBuzz (`grail_graphics_crossplatform.patch`, `grail_ui_vk.c`, `GrailActivity.java`, `grail_android.c`, `grail_phone.c`, `ui_type.grl`):
  - Implemented real deferred resource retirement (`gr_vk_abi_device_retire` / `gr_vk_abi_device_collect`) with bindless sampled-image slot recycling and proper global object-table slot reclamation in `gr_vk_abi_device_destroy`, eliminating ~48 MiB/resize GPU VRAM and handle leaks.
  - Replaced mobile host timeline-semaphore waits (`vkWaitSemaphores`) with a 4-slot `VkFence` submission ring, created `render_finished` semaphores for all actual Android swapchain images after `vkGetSwapchainImagesKHR`, enabled `UPDATE_UNUSED_WHILE_PENDING_BIT`, fixed `vk_find_memory_type` failure checks, and guarded `gui_vk_create_texture`, full-clear atlas tracking, and null `scene_view` fallback in `grail_ui_vk.c`.
  - Hardened `GrailActivity.java` IME `Connection` against dead-key/combining-accent `Character.toChars` crashes, null/stale connections, Android 14+ `replaceText` edits, and uncaught Java exceptions (logged to `stderr.log`), fixed unpaired UTF-16 surrogates and JNI null/exception guards in `grail_android.c`, removed `phone_pump` from `gui_wl_peek_event` in `grail_phone.c` to prevent mid-frame surface teardown races, and pinned emoji fonts (`pin2`) in `ui_type::Shaper`.
- Tuned `WINDOW_ALPHA` in `ui_glass.grl` from `0.84` to `0.74` so the main window backdrop matches the floating Liquid Glass Sessions card translucency.
- Replaced the multi-octave bevel blur ramp with a unified 4-level full-frame Dual-Kawase creamy frost (`σ ≈ 18 px`), sleek sculpted bevel, uniform rim-to-center optical absorption, and crisp thin Fresnel rim in `grail_ui_vk.c` and `liquid_glass.frag`.
- Hardened Android/mobile stability: pinned live HarfBuzz `hb_font_t` handles during `Shaper` eviction (cap raised to 256) with `hb_buffer_reset`, guarded JNI null/exception paths in `grail_android.c`, clamped logical dimensions in `grail_phone.c`, moved dirty atlas uploads ahead of `gr_swapchain_acquire`, and added Vulkan memory-type / submit error checks in `grail_graphics_crossplatform.patch`.
- Added `gui_wl_clipboard_set_image` across Wayland (with self-paste fast path), macOS Cocoa, Windows Win32, and phone layers.
- **Major mobile & desktop UI performance speedups (`text/src/ui_type.grl`, `gpu/grail_ui_vk.c`, `gpu/shaders/liquid_glass.frag`, `gpu/grail_graphics_crossplatform.patch`, `phone/grail_phone.{h,c}`, `android/grail_android.c`, `android/java/ml/grail/ui/GrailActivity.java`)**:
  - Added `ui_type::Shaper` to cache parsed HarfBuzz `hb_face_t` handles, styled `hb_font_t` instances, reusable `hb_buffer_t`, and reusable `hb_raster_draw_t` across shaping/raster calls (~16× faster `measure_width`, ~1.9× faster rasterization, bit-for-bit identical output).
  - Double-buffered Vulkan frame command buffers and mapped prim/glass storage rings (`GUI_FRAMES = 2`) with timeline-fence waits (`gr_fence_wait`) right before swapchain acquire instead of `gr_queue_wait_idle` at `gui_vk_begin_frame`, letting CPU layout/shaping overlap GPU execution.
  - Added dirty row-band atlas sub-rect tracking in `grail_ui_vk.c` and patched `gr_vk_abi_texture_write` in `grail_graphics_crossplatform.patch` to use a persistent mapped staging buffer, reusable command buffer/fence, and sub-rect `vkCmdCopyBufferToImage` (eliminating per-upload 4 MiB `vkAllocateMemory` + `vkQueueWaitIdle` stalls on mobile/cross-platform builds).
  - Added a `glass_count == 0` fast path bypassing `scene_tex` + `blit_swap`, scissored the 3 Kawase blur passes to padded active glass panel bands, and replaced the 5-tap prism loop with a single tap in the flat interior of `liquid_glass.frag` (`spread <= 0.15 px`).
  - Replaced Android's per-pump `follow_insets()` JNI reflection storm with an API 30+ `OnApplyWindowInsetsListener` native push callback, throttled mobile fling cadence from 500 Hz (2 ms) to 120 Hz (8 ms), and made `gui_wl_peek_event()` non-blocking (removing the 8 ms spin loop).
- Android and iOS can play validated, app-private movie and audio files with system playback controls after an explicit user action. Backgrounding pauses playback.
- Android system Back gestures and buttons reach the native event loop on Android 13 and later, after the keyboard has had a chance to dismiss.
- Phone scroll events distinguish cancelled drags from finger lifts on Android and iOS. A cancelled drag still sends the normal stop flag.
- Added SDF Archive (`icon_kind = 13`) and Unarchive/Restore (`icon_kind = 14`) vector icons to `ui_quad.frag`.
- Fixed newly typed text and changing status labels vanishing in long sessions. The GPU text atlas now makes room before cached labels can pin every page, without adding textures or evicting any queued draw.
- Android soft keyboard (`grail_android.c`, `GrailActivity.java`): `gui_wl_set_text_input(w, 1, ...)` now always invokes `typing(true)` (with a posted `showSoftInput` retry if the first call is deferred) so tapping back into an editor reopens the keyboard reliably after dictation or system Back dismissal.
- **Mobile lifecycle, network fingerprinting, and secret-store hardening (`phone/grail_phone.{h,c}`, `android/grail_android.c`, `android/java/ml/grail/ui/GrailActivity.java`, `ios/grail_ios.m`, `wayland/grail_wl.h`)**:
  - Added suspend-inclusive background duration reporting (`gui_wl_take_bg_ms`) via Android `SystemClock.elapsedRealtime()` / `CLOCK_BOOTTIME` and iOS `mach_continuous_time()`.
  - Filtered noisy network-change callbacks on both Android (`NetworkCallback` active-handle + transport/validated + interface/IPv4/IPv6-presence fingerprint) and iOS (`NWPathMonitor` status/interface/expensive/constrained/IP-family signature) so signal/bandwidth/privacy-IP jitter no longer triggers spurious reconnects.
  - Hardened mobile secret storage: `gui_wl_secret_get` now distinguishes genuinely missing keys (`-1`) from temporarily unavailable/invalidated stores (`-2`), Android reads never generate a replacement master key (`lookupMasterKey` vs `getOrCreateMasterKey`) and retry transient Keystore faults once, and iOS writes use `SecItemUpdate` before `SecItemAdd` instead of delete-before-add.

- **Mobile touch selection (`phone/grail_phone.{h,c}`)**: added 380 ms stationary long-press-to-select + drag extension (`GUI_WL_POINTER_BUTTON` down with word-select click count -> `GUI_WL_POINTER_MOVE` with button mask -> button up on release) and double/triple-tap click-count tracking on Android and iOS, and pinned `.grail-toolchain` to Grail `f09ae7350`.
- **Typography (`text/src/ui_type.grl`, `gpu/shaders/ui_quad.frag`)**: implemented Clearstem / macOS CoreText-grade text rendering across all platforms:
  - Added auto-tapering optical stem darkening (`ui_type::stem_darkening`, enabled by default via `Style.stem_darkening` and applied in-place via `hb_font_set_synthetic_bold` + `hb_font_set_ppem` so advances stay bit-for-bit identical, skipping color emoji and tapering smoothly to zero on Retina/3x and bold/large sizes).
  - Added dual-polarity `SkMaskGamma` (`gamma = 1.8`, `contrast = 0.25`) coverage compensation (`clearstem_glyph_cov`) in `ui_quad.frag` for monochrome glyphs on both linear HDR scene targets (Layer 0) and UNORM sRGB swapchain targets (Layers 1–3), unifying text weight across all layers and eliminating dark-mode OLED bloom and light-mode washout.
- **macOS (`cocoa/grail_cocoa.m`)**: load and apply the application Dock/switcher icon (`[NSApp setApplicationIconImage:]`) from the embedded Mach-O `(__DATA,__app_icon)` section, app bundle `Borg.icns`, or sibling `share/borg/` icon files.
- **Windows (`win32/grail_win32.c`)**: load big and small app icons from PE resource ID 1 (with sibling `share/borg/borg.ico` fallback) for `WNDCLASSEXW`, `WM_SETICON`, and `Shell_NotifyIconW` notifications.

- Mobile launch polish (`ios/grail_ios.m`, `android/grail_android.c`, `android/java/ml/grail/ui/GrailActivity.java`): wired `gui_wl_alert` on both iOS (`UNUserNotificationCenter` + `UNUserNotificationCenterDelegate` + badge clearing + `UINotificationFeedbackGenerator` haptics) and Android (`NotificationChannel` + lazy API 33+ `POST_NOTIFICATIONS` request + `PendingIntent.FLAG_IMMUTABLE` + `Vibrator` haptics + dark status/navigation bars).
- Added SDF eye vector icon (`icon_kind = 12`) to `ui_quad.frag`.
- Added SDF hourglass vector icon (`icon_kind = 11`) to `ui_quad.frag`.
- Mobile push & hardware secret storage: added `gui_wl_push_token` (APNs `didRegisterForRemoteNotificationsWithDeviceToken` + Android `GrailActivity.reportPushToken`) and `gui_wl_secret_{set,get,del}` (iOS Keychain `AfterFirstUnlockThisDeviceOnly` + Android Keystore AES-256-GCM in `no_backup`).
- Mobile network & resume hooks: added `gui_wl_take_net_changed` backed by Android `ConnectivityManager.NetworkCallback` and iOS `NWPathMonitor`, handled Android `APP_CMD_RESUME` and iOS foreground transitions for wake probing, and excluded iOS Application Support from cloud backups.

- Phone voice dictation (`gui_wl_dictate_start`, `gui_wl_dictate_stop`, `gui_wl_dictate_cancel`, `gui_wl_dictate_poll`): Android `SpeechRecognizer` + runtime `RECORD_AUDIO` permission and iOS `SFSpeechRecognizer` + `AVAudioEngine`.
- Switched the `Approval` bottom aurora glow from amber (`0xffb830` / `0xe36d17`) to deep blue (`0x2563eb` / `0x1e3a8a`).
- Android and iOS window layers: `android/grail_android.c` with `GrailActivity` (a NativeActivity with a
  text field for the keyboard) and `ios/grail_ios.m` (UIKit, a CAMetalLayer and static MoltenVK).
  `phone/` is what they share: events, taps and momentum scrolling, keyboard edits, the photo picker.
  The UI's window is what system bars and the keyboard leave free; `gui_vk_set_origin` places it.
  `examples/mobile` is a phone screen; `android/build.sh` packages it. They need a Grail with the
  `android-*` and `ios-*` targets.
- `gui_vk_push_rect`, `_spinner`, `_icon`, `_glyph` and `_glyph_sweep` take a descriptor struct, and `gui_wl_set_text_input` drops its unused surrounding-text arguments, so Grail can call them on macOS arm64.
- Added native Windows (`win32/grail_win32.c`, Win32 + DWM + IMM32 + clipboard/PNG/DIB + async file dialog) and macOS (`cocoa/grail_cocoa.m`, Cocoa `NSWindow` + `NSVisualEffectView` + `CAMetalLayer` + `NSTextInputClient` + pasteboard/PNG + `NSOpenPanel`) platform layers implementing the `gui_wl_*` ABI, cross-platform Win32/Metal Vulkan surface dispatch in `gpu/grail_ui_vk.c` + `gpu/grail_graphics_crossplatform.patch`, and OS-gated `ui_access.grl` / `ui_bidi.grl`.
- Redesigned the `ui_quad.frag` vector Settings cog (`kind == 8`) as a crisp 6-tooth Lucide/macOS-style outline gear and refined the minimal outline microphone (`kind == 5`) with a clearer capsule-to-cradle air gap and delicate base foot.
- Added gentle radial pillow-lens refraction across the Liquid Glass body and unified whole-panel lighter frost (~4.0 px sigma across rim and body, replacing the sharp-lip vs 6.5 px center-only blur seam) in `liquid_glass.frag` and `grail_ui_vk.c`.
- Redesigned Liquid Glass optics (`liquid_glass.frag`, `liquid_glass.vert`, `grail_ui_vk.c`, `ui_glass.grl`): replaced paint-over tint and 44 px 7-pass frost with a multiplicative Beer-Lambert dark filter and 3-pass ~6.5 px blur (eliminating milky center haze), switched edge refraction to a non-folding upright meniscus + shallow dome with 5-tap combined anti-aliasing and spectral RGB dispersion, added rim-only studio key/caustic lighting with saturation-gated mode-glow gathering, and prevented floating popover shadows from cutting into neighboring glass panels.

- Refined Liquid Glass optics for translucent windows: lifted `sheet`/`dock` tints (`0x1d181c`/`0x181418`), fixed glass alpha inversion (`bg_a + 0.02`), added TR/BL secondary corner Fresnel catchlights, suppressed translucent aurora shadow soot, re-tuned `Approval` aurora to luminous honey-amber (`0xffb830` / `0xe36d17`), and deleted unused `adapt_tint`, `card`/`pill`/`overlay` presets, `sheen_alpha`, and metaball `partner`/`morph_k` plumbing.

- Wired Wayland `ext-background-effect-v1` blur regions in `wayland/grail_wl.c` (with premultiplied `wl_shm` first-frame alpha) and updated `gpu/shaders/liquid_glass.frag` + `gpu/grail_ui_vk.c` to un-premultiply `scene_tex` and preserve translucent panel alpha over compositor-blurred windows.

- Added Apple Liquid Glass optical stack and pure native Wayland platform layer:
  - `src/ui_glass.grl`: `$no_alloc` optical glass material presets (`dock`, `sheet`, `card`, `pill`, `overlay`, `reduced_transparency`), WCAG 2.1 `adapt_tint` contrast solver, and harmonized linear-safe mode glow palettes (`Mode`, `ModeColors`, `ModeGlow`).
  - `src/ui_scene.grl`: `$no_alloc` GPU Scene IR (`AlphaMode`, `RectCmd`, `GlowCmd`, `GlassPanel`, `GlassGroup`, `GlyphCmd`, `Scene`).
  - `src/ui_motion.grl`: added `$copy Scalar` critically-damped spring.
  - `gpu/`: linear-HDR `RGBA16F` Dual-Kawase blur pyramid, Euclidean-normalized G2 squircle optical refraction, opposing-diagonal Fresnel catchlights, and pre-instance DRM ICD selection (`libgrail_ui_vk.a` over `grail/graphics`).
  - `wayland/`: pure native Wayland client layer (`libgrail_wl.a`) with immediate `wl_shm` CPU first-frame, `xdg-shell` + `xdg-decoration`, `fractional-scale-v1`, `viewporter`, `cursor-shape-v1`, `xkbcommon` keyboard + repeat, `text-input-unstable-v3` IME, bidirectional clipboard + `text/uri-list` DnD, `linux-dmabuf-v1`, `ext-background-effect-v1`, and `poll()` 0% idle loop.

- Added centralized signal curve, cable stroke, AA feather (`STROKE_CURVE`, `STROKE_CABLE_*`, `AA_FRINGE_PX`), and chrome/board margin tokens (`BAR_INSET_X`, `BOARD_MARGIN`, `BOARD_MARGIN_WIDE`) in `ui_tokens`.

- Centralize semantic surface, control, and typography tokens (`BORDER_PX`, `CARD_HEADER_H`, `RADIUS_DOCK`/`RADIUS_DOCK_ITEM`/`RADIUS_PILL`/`RADIUS_TOOL`/`RADIUS_SEG`/`RADIUS_WELL`/`RADIUS_KEY_*`/`RADIUS_PAD`, `TEXT_CAP_H`, `TITLE_CAP_H`) in `src/ui_tokens.grl`.
- Added `DESIGN_RULES.md` codifying concentric corner radii, 1:1 aspect and
  pixel-grid snapping, 4 px spatial rhythm, control height tiers, stroke and
  contrast floors, compass icon/dial geometry, and typography rules.
- Added `ui_tokens` with integer radius, spacing, height, stroke, icon weight,
  and compass dial/power-gap tokens plus `$no_alloc` concentricity and grid
  helpers (`concentric_radius`, `concentric_radius_min`, `grid_snap`,
  `pill_radius`, `clamp_radius`, `icon_stroke`, `dial_angle`).
- Extended `ui_geometry` with `RoundedRect`, per-corner `Corners`, paired
  `Framed` borders (`inset_rounded`, `inset_rounded_min`, `outset_rounded`,
  `framed`), 1:1 aspect/grid helpers (`hairline`, `uniform_scale`, `square_in`,
  `aspect_fit`, `center_in`, `center_y`, `hit_expand`), and exact compass
  vector specs (`power_icon`, `dial_geometry`).
- Extended `ui_paint` with per-corner antialiased `plate_corners` and WCAG 2.1
  `relative_luminance` / `contrast_ratio`; extended `ui_controls` with
  `hit_expanded` and corner-clearing `tab_indicator_rect`; extended
  `ui_segments` with `cell_corners`.

- Migrated to Grail Round 2 spellings (`$copy`, `$no_alloc`);
  re-pinned `.grail-toolchain` to Grail cfbe48e11.
- `grail-ui-text` and `grail-ui-access` migrated the same way;
  `text/.grail-toolchain` re-pinned to cfbe48e11.

- `ui_scroll` reveals variable-size selections and resolves proportional
  scrollbar thumbs, track presses and captured drags in a continuous axis.

- `grail-ui-text` 0.13.0 maps mixed-direction rows into editable logical
  ranges with visual hit testing and caret placement.

- `ui_segments::spaced_cell` and `spaced_hit` divide rows with explicit
  gutters. Pointer lookup, including the existing `hit`, is constant time.

- `grail-ui` 0.2.0 adds allocation-free control states and hit regions,
  antialiased surface meshes, sliders and meter geometry. The core remains
  independent of the window system.

- `grail-ui-access` 0.2.0 exposes multiline text, caret and selection through AT-SPI.

- `grail-ui-text` 0.12.0 renders outline masks at quarter-pixel horizontal offsets without changing advances.

- `grail-ui-text` 0.11.1 removes the POSIX loader import from Windows builds.

- `grail-ui-text` 0.11.0 supports wrapped paragraphs combining two outline faces with color glyphs.

- `grail-ui-text` 0.10.0 adds opt-in, bounded undo and redo, including selection direction and scroll position.

- Add `ui_split` for resizable panes with shared keyboard and pointer bounds.

- Refresh the core, text and accessibility installation pins and document display assumptions.

- `grail-ui-text` 0.9.0 adds `color_line` for short LTR labels, combining a trusted emoji fallback with outline text and returning matching cluster metrics and straight-alpha RGBA.

- `grail-ui-text` 0.8.0 adds optional FriBidi visual runs and HarfBuzz mixed-direction line rendering with logical UTF-8 cluster ranges. Existing LTR APIs are unchanged.

- Add `ui_geometry::stroke` for density-aware line and ring coverage down to subpixel widths.

- Add `grail-ui-access` 0.1.0, an optional read-only AT-SPI adapter for Linux x86-64 via AccessKit C 0.24.0.

- Add `ui_motion::Spring` for interruptible, time-based scrolling with an immediate reduced-motion path.

- `grail-ui-text` 0.7.0 supports a second outline face for missing LTR glyph clusters in layout and rasterization.

- `grail-ui-text` 0.6.0 supports an optional optical size in points independent of pixel scale.

- Snap shared layout edges to physical pixels at fractional backing scales.

- Keep the caret on a cluster boundary after inserting a joiner or deleting a separator between regional indicators.

- `grail-ui-text` 0.5.0 adds `raster_batch` to reuse a shaped font across a group of labels.

- `grail-ui-text` 0.4.0 supports multiline editing and vertical cursor movement, treating CRLF as one stop.

- `grail-ui-text` 0.3.0 adds one-paragraph UTF-8 editing with selection, cluster navigation and separate IME preview.
- Preserve readable text around missing glyphs with `raster_with_boxes`.
- `grail-ui-text` 0.2.0 adds UTF-8 line ranges and shaped cluster metrics for wrapping and caret placement.
- Keep keyboard focus in view and map clicks to the same complete rows in large uniform lists.
- Add optional `grail-ui-text` for shaping and rasterizing variable-font labels.
- Publish Grail UI under the MIT license with anonymous HTTPS installation.
- Add allocation-free rectangle and segmented control layout with shared paint and hit boundaries.
