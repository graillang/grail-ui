/* grail_ui_vk.h - Liquid Glass GPU UI renderer backed by the frozen grail/graphics RHI subset. */
#ifndef GRAIL_UI_VK_H
#define GRAIL_UI_VK_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct gui_vk gui_vk;

/* Pre-instance helper: narrows VK_DRIVER_FILES (if unset) to the ICD matching Linux DRM dev_t
 * (from linux-dmabuf-v1 main_device) so Vulkan init skips unused drivers (174 ms -> ~9 ms on Intel). */
void gui_vk_select_icd_for_drm(uint64_t drm_dev);

/* Create a Vulkan renderer presenting to a raw Wayland surface (wl_display*, wl_surface*). */
gui_vk *gui_vk_create_wayland(void *wl_display, void *wl_surface,
                              uint32_t width, uint32_t height,
                              int transparent, int low_power,
                              const char *pipeline_cache_path);

/* Create an offscreen/headless Vulkan renderer (for golden tests and visual verification). */
gui_vk *gui_vk_create_headless(uint32_t width, uint32_t height, int low_power);

void gui_vk_destroy(gui_vk *r);

/* Recreate swapchain + offscreen targets on resize. Returns 0 on success. */
int gui_vk_resize(gui_vk *r, uint32_t width, uint32_t height);

/* Query actual pixel dimensions and device name. */
uint32_t gui_vk_width(const gui_vk *r);
uint32_t gui_vk_height(const gui_vk *r);
const char *gui_vk_device_name(const gui_vk *r);

/* Upload a straight-RGBA (or alpha mask) 2D texture into the bindless table.
 * Returns a non-zero opaque texture ID (>0), or 0 on error. */
uint32_t gui_vk_create_texture(gui_vk *r, uint32_t w, uint32_t h, const uint8_t *rgba);
int gui_vk_update_texture(gui_vk *r, uint32_t tex_id, uint32_t x, uint32_t y,
                          uint32_t w, uint32_t h, const uint8_t *rgba);
void gui_vk_destroy_texture(gui_vk *r, uint32_t tex_id);

/* Persistent GPU shelf atlas for text labels. After begin_frame, validate cached
 * rectangles with atlas_gen before drawing and touch every page used by a draw.
 * Dirty pages upload once per submit; packing never evicts a page used this frame. */
typedef struct gui_vk_atlas_rect {
    uint32_t tex_id;
    uint32_t page;
    uint32_t gen;
    uint32_t x;
    uint32_t y;
    uint32_t atlas_w;
    uint32_t atlas_h;
} gui_vk_atlas_rect;

int gui_vk_atlas_pack(gui_vk *r, uint32_t w, uint32_t h, const uint8_t *rgba, gui_vk_atlas_rect *out);
uint32_t gui_vk_atlas_gen(const gui_vk *r, uint32_t page);
void gui_vk_atlas_touch(gui_vk *r, uint32_t page);
void gui_vk_atlas_clear(gui_vk *r);

/* Begin recording a frame (premultiplied or straight clear color in [0,1]). */
void gui_vk_begin_frame(gui_vk *r, float clear_r, float clear_g, float clear_b, float clear_a);

/* Pixels added to every following push, clips included (not to damage): the corner of the part of
 * the window the UI may use. */
void gui_vk_set_origin(gui_vk *r, float x, float y);

/* Push an analytical SDF squircle/rounded rect.
 * layer: 0 = base scene (behind Liquid Glass), 1 = overlay (above Liquid Glass). */
typedef struct gui_vk_rect_desc {
    float x;
    float y;
    float w;
    float h;
    float cx;
    float cy;
    float cw;
    float ch;
    float radius;
    float squircle_n;
    float border_px;
    uint32_t top_rgb;
    float top_a;
    uint32_t bot_rgb;
    float bot_a;
    uint32_t brd_rgb;
    float brd_a;
} gui_vk_rect_desc;
void gui_vk_push_rect(gui_vk *r, int layer, const gui_vk_rect_desc *d);

/* Push an animated bottom mode-color ambient glow into the base scene. */
void gui_vk_push_glow(gui_vk *r,
                      float x, float y, float w, float h,
                      uint32_t primary_rgb, uint32_t secondary_rgb,
                      float intensity, float height_frac, float rim_strength, float focus_x);

/* Descriptors keep these calls register-only: macOS arm64 packs stack arguments. */
/* Push a textured glyph (is_color=0) or RGBA image/emoji (is_color=1).
 * layer: 0 = base scene (behind glass), 1 = overlay (above glass). */
/* Push a smooth anti-aliased radial comet-ring spinner into the given layer. */
typedef struct gui_vk_spinner_desc {
    float cx;
    float cy;
    float radius;
    float stroke_px;
    float clip_x;
    float clip_y;
    float clip_w;
    float clip_h;
    uint32_t rgb;
    float alpha;
    float phase_rad;
} gui_vk_spinner_desc;
void gui_vk_push_spinner(gui_vk *r, int layer, const gui_vk_spinner_desc *d);

/* Push a native GPU SDF icon (kind 4 = paper airplane, kind 5 = minimal mic). */
typedef struct gui_vk_icon_desc {
    int32_t icon_kind;
    float cx;
    float cy;
    float radius;
    float stroke_px;
    float clip_x;
    float clip_y;
    float clip_w;
    float clip_h;
    uint32_t rgb;
    float alpha;
    float extra0;
} gui_vk_icon_desc;
void gui_vk_push_icon(gui_vk *r, int layer, const gui_vk_icon_desc *d);

typedef struct gui_vk_glyph_desc {
    float x;
    float y;
    float w;
    float h;
    float cx;
    float cy;
    float cw;
    float ch;
    float u0;
    float v0;
    float u1;
    float v1;
    uint32_t tex_id;
    uint32_t tint_rgb;
    float tint_a;
    int32_t is_color;
    int32_t nearest;
} gui_vk_glyph_desc;
void gui_vk_push_glyph(gui_vk *r, int layer, const gui_vk_glyph_desc *d);

typedef struct gui_vk_glyph_sweep_desc {
    float x;
    float y;
    float w;
    float h;
    float cx;
    float cy;
    float cw;
    float ch;
    float u0;
    float v0;
    float u1;
    float v1;
    uint32_t tex_id;
    uint32_t tint_rgb;
    float tint_a;
    int32_t nearest;
    int32_t sweep_mode;
    float sweep_center_x;
    float sweep_half_px;
    uint32_t mid_rgb;
    uint32_t peak_rgb;
} gui_vk_glyph_sweep_desc;
void gui_vk_push_glyph_sweep(gui_vk *r, int layer, const gui_vk_glyph_sweep_desc *d);

/* Push a Liquid Glass panel (evaluated over the Dual-Kawase blurred + sharp base scene). */
typedef struct gui_vk_glass_desc {
    float x, y, w, h;
    float cx, cy, cw, ch;
    float radius;
    float squircle_n;
    uint32_t tint_rgb;
    float tint_alpha;
    float ior;
    float bevel_px;
    float refraction_px;
    float dispersion;
    float vibrancy;
    float blur_mix;
    float rim_strength;
    float shadow_px;
    float shadow_alpha;
    float opacity;      /* fades the whole panel, shadow included */
    float light_x, light_y, light_strength;
} gui_vk_glass_desc;

void gui_vk_push_glass(gui_vk *r, const gui_vk_glass_desc *g);

/* Push a changed physical pixel rect for VK_KHR_incremental_present. */
void gui_vk_push_damage(gui_vk *r, int32_t x, int32_t y, uint32_t w, uint32_t h);

/* Present the frame. Returns:
 *   0 = OK
 *   1 = OUT_OF_DATE (caller should resize and redraw)
 *  -1 = fatal error */
int gui_vk_end_frame(gui_vk *r);

/* For headless mode: render the recorded frame and read back tightly packed RGBA8 pixels.
 * out_rgba must hold width * height * 4 bytes. Returns 0 on success. */
int gui_vk_end_frame_readback(gui_vk *r, uint8_t *out_rgba);

#ifdef __cplusplus
}
#endif

#endif /* GRAIL_UI_VK_H */
