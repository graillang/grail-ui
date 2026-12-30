/* grail_wl.c - Pure native Wayland platform layer for grail-ui (zero SDL).
 * Implements: xdg-shell, xdg-decoration, fractional-scale + viewporter, cursor-shape,
 * xkbcommon keyboard + repeat, pointer + 1:1 trackpad scroll, text-input-v3 IME
 * clipboard + DnD file drop, linux-dmabuf-v1 GPU discovery,
 * and immediate wl_shm CPU first-frame. */
#define _GNU_SOURCE
#include "grail_wl.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "proto/xdg-shell-client-protocol.h"
#include "proto/xdg-decoration-unstable-v1-client-protocol.h"
#include "proto/fractional-scale-v1-client-protocol.h"
#include "proto/viewporter-client-protocol.h"
#include "proto/cursor-shape-v1-client-protocol.h"
#include "proto/text-input-unstable-v3-client-protocol.h"
#include "proto/linux-dmabuf-v1-client-protocol.h"
#include "proto/ext-background-effect-v1-client-protocol.h"

#define EV_CAP 256u

struct gui_wl {
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct wl_data_device_manager *data_mgr;
    struct wl_data_device *data_dev;
    struct xdg_wm_base *wm_base;
    struct zxdg_decoration_manager_v1 *deco_mgr;
    struct wp_fractional_scale_manager_v1 *frac_mgr;
    struct wp_viewporter *viewporter;
    struct wp_cursor_shape_manager_v1 *cursor_mgr;
    struct zwp_text_input_manager_v3 *ti_mgr;
    struct zwp_linux_dmabuf_v1 *dmabuf;
    struct zwp_linux_dmabuf_feedback_v1 *dmabuf_fb;
    struct ext_background_effect_manager_v1 *bg_effect_mgr;

    struct wl_surface *surface;
    struct xdg_surface *xdg_surf;
    struct xdg_toplevel *toplevel;
    struct zxdg_toplevel_decoration_v1 *deco;
    struct wp_fractional_scale_v1 *frac_scale;
    struct wp_viewport *viewport;
    struct wp_cursor_shape_device_v1 *cursor_dev;
    struct zwp_text_input_v3 *text_input;
    struct ext_background_effect_surface_v1 *bg_effect;
    uint32_t bg_effect_caps;

    struct wl_keyboard *keyboard;
    struct wl_pointer *pointer;
    struct xkb_context *xkb_ctx;
    struct xkb_keymap *xkb_keymap;
    struct xkb_state *xkb_state;

    uint32_t logical_w, logical_h;
    uint32_t pixel_w, pixel_h;
    uint32_t scale_120;
    int configured;
    int transparent;
    int focused;
    int closed;
    int shm_painted;
    uint64_t drm_dev;

    /* Pointer state */
    float ptr_x, ptr_y;
    uint32_t ptr_buttons;
    uint64_t last_click_ns;
    uint32_t last_click_btn;
    uint32_t click_count;
    float last_click_x, last_click_y;
    uint32_t ptr_enter_serial;
    uint32_t last_serial;
    int scroll_source;       /* 0=wheel, 1=finger */
    int scroll_has_v120;
    float scroll_dx, scroll_dy;
    int scroll_stop;
    int scroll_pending;

    /* Keyboard repeat */
    int32_t rep_rate;
    int32_t rep_delay;
    uint32_t rep_evdev;
    uint32_t rep_hid;
    uint64_t rep_next_ns;
    char rep_utf8[64];

    /* IME pending state (applied on text_input.done) */
    int ti_enabled;
    char ime_preedit[512];
    int32_t ime_preedit_begin;
    int32_t ime_preedit_end;
    int ime_has_preedit;
    char ime_commit[512];
    int ime_has_commit;

    /* Separate v120 accumulator so ptr_axis + ptr_axis_v120 never double-count */
    float scroll_v120_dx, scroll_v120_dy;

    /* Clipboard + DnD */
    struct wl_data_offer *pending_offer;
    int pending_has_utf8, pending_has_png, pending_has_jpeg, pending_has_webp;
    struct wl_data_offer *sel_offer;
    int sel_has_utf8, sel_has_png, sel_has_jpeg, sel_has_webp;
    struct wl_data_offer *dnd_offer;
    int dnd_has_uri;
    struct wl_data_source *clip_source;
    char *clip_owned;
    size_t clip_owned_len;
    uint8_t *clip_img_owned;
    size_t clip_img_owned_len;
    char clip_img_mime[32];

    /* Ring queue of events */
    gui_wl_event evq[EV_CAP];
    uint32_t ev_head, ev_tail;
    char last_text[512];

    /* Non-blocking file dialog subprocess */
    pid_t dlg_pid;
    int dlg_fd;
    char dlg_buf[16384];
    size_t dlg_len;
};

static gui_wl *g_active_wl = NULL;

uint64_t gui_wl_ticks_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void push_ev(gui_wl *w, const gui_wl_event *ev)
{
    /* Coalesce consecutive pointer-move (same button mask) and resize events in place
     * so high-polling-rate mice never build a multi-frame backlog. */
    if (w->ev_head != w->ev_tail) {
        uint32_t prev = (w->ev_tail + EV_CAP - 1u) % EV_CAP;
        if ((ev->kind == GUI_WL_POINTER_MOVE || ev->kind == GUI_WL_RESIZE) &&
            w->evq[prev].kind == ev->kind &&
            (ev->kind != GUI_WL_POINTER_MOVE || w->evq[prev].code == ev->code)) {
            w->evq[prev] = *ev;
            return;
        }
        if (ev->kind == GUI_WL_POINTER_SCROLL &&
            w->evq[prev].kind == GUI_WL_POINTER_SCROLL &&
            ((w->evq[prev].flags & 4u) == (ev->flags & 4u))) {
            w->evq[prev].x += ev->x;
            w->evq[prev].y += ev->y;
            w->evq[prev].flags |= ev->flags;
            w->evq[prev].timestamp_ns = ev->timestamp_ns;
            return;
        }
    }
    uint32_t next = (w->ev_tail + 1u) % EV_CAP;
    if (next == w->ev_head)
        w->ev_head = (w->ev_head + 1u) % EV_CAP; /* drop oldest */
    w->evq[w->ev_tail] = *ev;
    w->ev_tail = next;
}

static void update_surface_geometry(gui_wl *w)
{
    uint32_t pw, ph;
    float sc = (float)(w->scale_120 ? w->scale_120 : 120u) / 120.0f;
    if (w->logical_w < 1u) w->logical_w = 1u;
    if (w->logical_h < 1u) w->logical_h = 1u;
    pw = (uint32_t)(w->logical_w * sc + 0.5f);
    ph = (uint32_t)(w->logical_h * sc + 0.5f);
    if (pw < 1u) pw = 1u;
    if (ph < 1u) ph = 1u;
    w->pixel_w = pw;
    w->pixel_h = ph;

    if (w->viewport)
        wp_viewport_set_destination(w->viewport, (int32_t)w->logical_w, (int32_t)w->logical_h);

    if (w->compositor && w->surface) {
        if (w->transparent) {
            wl_surface_set_opaque_region(w->surface, NULL);
            if (w->bg_effect) {
                struct wl_region *reg = wl_compositor_create_region(w->compositor);
                if (reg) {
                    wl_region_add(reg, 0, 0, (int32_t)w->logical_w, (int32_t)w->logical_h);
                    ext_background_effect_surface_v1_set_blur_region(w->bg_effect, reg);
                    wl_region_destroy(reg);
                }
            }
        } else {
            struct wl_region *reg = wl_compositor_create_region(w->compositor);
            if (reg) {
                wl_region_add(reg, 0, 0, (int32_t)w->logical_w, (int32_t)w->logical_h);
                wl_surface_set_opaque_region(w->surface, reg);
                wl_region_destroy(reg);
            }
            if (w->bg_effect)
                ext_background_effect_surface_v1_set_blur_region(w->bg_effect, NULL);
        }
    }
}

/* Immediate CPU wl_shm first frame so the window appears on screen in ~5-12 ms
 * before Vulkan finishes driver initialization. */
static void paint_shm_first_frame(gui_wl *w, uint32_t bg_rgb)
{
    int fd;
    uint32_t stride, size, i;
    uint32_t *pix;
    struct wl_shm_pool *pool;
    struct wl_buffer *buf;
    uint32_t argb;

    if (!w->shm || !w->surface || w->shm_painted) return;
    stride = w->pixel_w * 4u;
    size = stride * w->pixel_h;
    if (size == 0) return;

    fd = memfd_create("grail_wl_first", MFD_CLOEXEC);
    if (fd < 0) return;
    if (ftruncate(fd, (off_t)size) != 0) { close(fd); return; }
    pix = (uint32_t *)mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (pix == MAP_FAILED) { close(fd); return; }

    if (w->transparent) {
        uint32_t a = 0xb8u;
        uint32_t r = (((bg_rgb >> 16) & 0xffu) * a + 127u) / 255u;
        uint32_t g = (((bg_rgb >> 8) & 0xffu) * a + 127u) / 255u;
        uint32_t b = ((bg_rgb & 0xffu) * a + 127u) / 255u;
        argb = (a << 24) | (r << 16) | (g << 8) | b;
    } else {
        argb = 0xff000000u | (bg_rgb & 0x00ffffffu);
    }
    for (i = 0; i < w->pixel_w * w->pixel_h; ++i)
        pix[i] = argb;
    munmap(pix, size);

    pool = wl_shm_create_pool(w->shm, fd, (int32_t)size);
    close(fd);
    if (!pool) return;
    buf = wl_shm_pool_create_buffer(pool, 0, (int32_t)w->pixel_w, (int32_t)w->pixel_h,
                                    (int32_t)stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    if (!buf) return;

    wl_surface_attach(w->surface, buf, 0, 0);
    wl_surface_damage_buffer(w->surface, 0, 0, (int32_t)w->pixel_w, (int32_t)w->pixel_h);
    wl_surface_commit(w->surface);
    wl_display_flush(w->display);
    /* Destroy client-side wrapper after commit; compositor keeps backing until Vulkan attaches. */
    wl_buffer_destroy(buf);
    w->shm_painted = 1;
}

/* Linux evdev keycode -> USB HID usage / SDL scancode mapping (US physical layout). */
static uint32_t evdev_to_hid(uint32_t k)
{
    static const uint16_t map[128] = {
        [1]  = 41, /* ESC */
        [2]  = 30, [3] = 31, [4] = 32, [5] = 33, [6] = 34,
        [7]  = 35, [8] = 36, [9] = 37, [10] = 38, [11] = 39,
        [12] = 45, [13] = 46, [14] = 42, /* -, =, Backspace */
        [15] = 43, /* Tab */
        [16] = 20, [17] = 26, [18] = 8, [19] = 21, [20] = 23,
        [21] = 28, [22] = 24, [23] = 12, [24] = 18, [25] = 19,
        [26] = 47, [27] = 48, [28] = 40, /* [, ], Enter */
        [29] = 224, /* LCtrl */
        [30] = 4, [31] = 22, [32] = 7, [33] = 9, [34] = 10,
        [35] = 11, [36] = 13, [37] = 14, [38] = 15, [39] = 51,
        [40] = 52, [41] = 53, [42] = 225, [43] = 49,
        [44] = 29, [45] = 27, [46] = 6, [47] = 25, [48] = 5,
        [49] = 17, [50] = 16, [51] = 54, [52] = 55, [53] = 56,
        [54] = 229, [56] = 226, [57] = 44, /* RShift, LAlt, Space */
        [59] = 58, [60] = 59, [61] = 60, [62] = 61, [63] = 62, [64] = 63,
        [65] = 64, [66] = 65, [67] = 66, [68] = 67, [87] = 68, [88] = 69, /* F1..F12 */
        [96] = 88, [97] = 228, [100] = 230, /* KPEnter, RCtrl, RAlt */
        [102] = 74, [103] = 82, [104] = 75, /* Home, Up, PageUp */
        [105] = 80, [106] = 79, [107] = 77, [108] = 81, [109] = 78, /* Left, Right, End, Down, PageDown */
        [110] = 73, [111] = 76, /* Insert, Delete */
        [125] = 227, [126] = 231 /* LSuper, RSuper */
    };
    return (k < 128u) ? (uint32_t)map[k] : 0u;
}

static uint32_t current_mods(gui_wl *w)
{
    uint32_t m = 0;
    if (!w->xkb_state) return 0;
    if (xkb_state_mod_name_is_active(w->xkb_state, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0) m |= GUI_WL_MOD_LSHIFT;
    if (xkb_state_mod_name_is_active(w->xkb_state, XKB_MOD_NAME_CTRL,  XKB_STATE_MODS_EFFECTIVE) > 0) m |= GUI_WL_MOD_LCTRL;
    if (xkb_state_mod_name_is_active(w->xkb_state, XKB_MOD_NAME_ALT,   XKB_STATE_MODS_EFFECTIVE) > 0) m |= GUI_WL_MOD_LALT;
    if (xkb_state_mod_name_is_active(w->xkb_state, XKB_MOD_NAME_LOGO,  XKB_STATE_MODS_EFFECTIVE) > 0) m |= GUI_WL_MOD_LSUPER;
    return m;
}

/* ---- xdg_wm_base / xdg_surface / xdg_toplevel ---- */
static void wm_ping(void *data, struct xdg_wm_base *base, uint32_t serial)
{
    (void)data;
    xdg_wm_base_pong(base, serial);
}
static const struct xdg_wm_base_listener wm_listener = { .ping = wm_ping };

static void toplevel_configure(void *data, struct xdg_toplevel *tl, int32_t w_px, int32_t h_px, struct wl_array *states)
{
    gui_wl *w = (gui_wl *)data;
    uint32_t *st;
    int act = 0;
    (void)tl;
    if (w_px > 0) w->logical_w = (uint32_t)w_px;
    if (h_px > 0) w->logical_h = (uint32_t)h_px;
    wl_array_for_each(st, states) {
        if (*st == XDG_TOPLEVEL_STATE_ACTIVATED) act = 1;
    }
    if (act != w->focused) {
        gui_wl_event ev;
        w->focused = act;
        memset(&ev, 0, sizeof(ev));
        ev.kind = GUI_WL_FOCUS;
        ev.flags = (uint32_t)act;
        ev.timestamp_ns = gui_wl_ticks_ns();
        push_ev(w, &ev);
    }
}

static void toplevel_close(void *data, struct xdg_toplevel *tl)
{
    gui_wl *w = (gui_wl *)data;
    gui_wl_event ev;
    (void)tl;
    w->closed = 1;
    memset(&ev, 0, sizeof(ev));
    ev.kind = GUI_WL_CLOSE;
    ev.timestamp_ns = gui_wl_ticks_ns();
    push_ev(w, &ev);
}

static void toplevel_configure_bounds(void *data, struct xdg_toplevel *tl, int32_t width, int32_t height)
{ (void)data; (void)tl; (void)width; (void)height; }
static void toplevel_wm_caps(void *data, struct xdg_toplevel *tl, struct wl_array *caps)
{ (void)data; (void)tl; (void)caps; }

static const struct xdg_toplevel_listener toplevel_listener = {
    .configure = toplevel_configure,
    .close = toplevel_close,
    .configure_bounds = toplevel_configure_bounds,
    .wm_capabilities = toplevel_wm_caps
};

static void xdg_surf_configure(void *data, struct xdg_surface *xs, uint32_t serial)
{
    gui_wl *w = (gui_wl *)data;
    uint32_t old_pw = w->pixel_w, old_ph = w->pixel_h;
    xdg_surface_ack_configure(xs, serial);
    update_surface_geometry(w);
    w->configured = 1;
    if (w->pixel_w != old_pw || w->pixel_h != old_ph) {
        gui_wl_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.kind = GUI_WL_RESIZE;
        ev.x = (float)w->logical_w;
        ev.y = (float)w->logical_h;
        ev.timestamp_ns = gui_wl_ticks_ns();
        push_ev(w, &ev);
    }
}
static const struct xdg_surface_listener xdg_surf_listener = { .configure = xdg_surf_configure };

/* ---- fractional scale ---- */
static void frac_preferred(void *data, struct wp_fractional_scale_v1 *fs, uint32_t scale)
{
    gui_wl *w = (gui_wl *)data;
    (void)fs;
    if (scale > 0 && scale != w->scale_120) {
        gui_wl_event ev;
        w->scale_120 = scale;
        update_surface_geometry(w);
        memset(&ev, 0, sizeof(ev));
        ev.kind = GUI_WL_RESIZE;
        ev.x = (float)w->logical_w;
        ev.y = (float)w->logical_h;
        ev.timestamp_ns = gui_wl_ticks_ns();
        push_ev(w, &ev);
    }
}
static const struct wp_fractional_scale_v1_listener frac_listener = { .preferred_scale = frac_preferred };

/* ---- linux-dmabuf-v1 default feedback (compositor GPU discovery) ---- */
static void dmabuf_done(void *d, struct zwp_linux_dmabuf_feedback_v1 *f) { (void)d; (void)f; }
static void dmabuf_fmt(void *d, struct zwp_linux_dmabuf_feedback_v1 *f, int32_t fd, uint32_t sz) { (void)d; (void)f; (void)sz; if (fd >= 0) close(fd); }
static void dmabuf_main_dev(void *data, struct zwp_linux_dmabuf_feedback_v1 *f, struct wl_array *dev)
{
    gui_wl *w = (gui_wl *)data;
    (void)f;
    if (dev && dev->size >= sizeof(uint64_t))
        memcpy(&w->drm_dev, dev->data, sizeof(uint64_t));
}
static void dmabuf_tranche_done(void *d, struct zwp_linux_dmabuf_feedback_v1 *f) { (void)d; (void)f; }
static void dmabuf_tranche_dev(void *d, struct zwp_linux_dmabuf_feedback_v1 *f, struct wl_array *a) { (void)d; (void)f; (void)a; }
static void dmabuf_tranche_fmt(void *d, struct zwp_linux_dmabuf_feedback_v1 *f, struct wl_array *a) { (void)d; (void)f; (void)a; }
static void dmabuf_tranche_flags(void *d, struct zwp_linux_dmabuf_feedback_v1 *f, uint32_t fl) { (void)d; (void)f; (void)fl; }
static const struct zwp_linux_dmabuf_feedback_v1_listener dmabuf_fb_listener = {
    .done = dmabuf_done,
    .format_table = dmabuf_fmt,
    .main_device = dmabuf_main_dev,
    .tranche_done = dmabuf_tranche_done,
    .tranche_target_device = dmabuf_tranche_dev,
    .tranche_formats = dmabuf_tranche_fmt,
    .tranche_flags = dmabuf_tranche_flags
};

/* ---- wl_keyboard + xkbcommon ---- */
static void kb_keymap(void *data, struct wl_keyboard *kb, uint32_t fmt, int32_t fd, uint32_t size)
{
    gui_wl *w = (gui_wl *)data;
    char *map_str;
    (void)kb;
    if (fmt != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || fd < 0) {
        if (fd >= 0) close(fd);
        return;
    }
    map_str = (char *)mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map_str == MAP_FAILED) return;
    if (w->xkb_state) xkb_state_unref(w->xkb_state);
    if (w->xkb_keymap) xkb_keymap_unref(w->xkb_keymap);
    w->xkb_keymap = xkb_keymap_new_from_string(w->xkb_ctx, map_str, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(map_str, size);
    w->xkb_state = w->xkb_keymap ? xkb_state_new(w->xkb_keymap) : NULL;
}

static void kb_enter(void *data, struct wl_keyboard *kb, uint32_t serial, struct wl_surface *s, struct wl_array *keys)
{
    gui_wl *w = (gui_wl *)data;
    gui_wl_event ev;
    (void)kb; (void)s; (void)keys;
    w->last_serial = serial;
    w->focused = 1;
    memset(&ev, 0, sizeof(ev));
    ev.kind = GUI_WL_FOCUS;
    ev.flags = 1;
    ev.timestamp_ns = gui_wl_ticks_ns();
    push_ev(w, &ev);
}

static void kb_leave(void *data, struct wl_keyboard *kb, uint32_t serial, struct wl_surface *s)
{
    gui_wl *w = (gui_wl *)data;
    gui_wl_event ev;
    (void)kb; (void)serial; (void)s;
    w->focused = 0;
    w->rep_evdev = 0;
    memset(&ev, 0, sizeof(ev));
    ev.kind = GUI_WL_FOCUS;
    ev.flags = 0;
    ev.timestamp_ns = gui_wl_ticks_ns();
    push_ev(w, &ev);
}

static uint32_t keysym_to_hid(xkb_keysym_t sym)
{
    if (sym >= XKB_KEY_a && sym <= XKB_KEY_z) return 4u + (uint32_t)(sym - XKB_KEY_a);
    if (sym >= XKB_KEY_A && sym <= XKB_KEY_Z) return 4u + (uint32_t)(sym - XKB_KEY_A);
    if (sym >= XKB_KEY_1 && sym <= XKB_KEY_9) return 30u + (uint32_t)(sym - XKB_KEY_1);
    if (sym == XKB_KEY_0) return 39u;
    if (sym >= XKB_KEY_F1 && sym <= XKB_KEY_F12) return 58u + (uint32_t)(sym - XKB_KEY_F1);
    switch (sym) {
        case XKB_KEY_Return: case XKB_KEY_KP_Enter: return 40u;
        case XKB_KEY_Escape: return 41u;
        case XKB_KEY_BackSpace: return 42u;
        case XKB_KEY_Tab: case XKB_KEY_ISO_Left_Tab: return 43u;
        case XKB_KEY_space: return 44u;
        case XKB_KEY_comma: return 54u;
        case XKB_KEY_period: return 55u;
        case XKB_KEY_slash: return 56u;
        case XKB_KEY_Home: return 74u;
        case XKB_KEY_Page_Up: return 75u;
        case XKB_KEY_Delete: return 76u;
        case XKB_KEY_End: return 77u;
        case XKB_KEY_Page_Down: return 78u;
        case XKB_KEY_Right: return 79u;
        case XKB_KEY_Left: return 80u;
        case XKB_KEY_Down: return 81u;
        case XKB_KEY_Up: return 82u;
        default: return 0u;
    }
}

static void kb_key(void *data, struct wl_keyboard *kb, uint32_t serial, uint32_t time_ms, uint32_t key, uint32_t state)
{
    gui_wl *w = (gui_wl *)data;
    gui_wl_event ev;
    uint32_t hid = 0u;
    if (w->xkb_state) {
        xkb_keysym_t sym = xkb_state_key_get_one_sym(w->xkb_state, key + 8u);
        hid = keysym_to_hid(sym);
    }
    if (!hid) hid = evdev_to_hid(key);
    uint32_t mods = current_mods(w);
    char utf8[64] = {0};
    int n = 0;
    (void)kb; (void)time_ms;
    w->last_serial = serial;

    if (state == WL_KEYBOARD_KEY_STATE_PRESSED) {
        if (w->xkb_state) {
            n = xkb_state_key_get_utf8(w->xkb_state, key + 8u, utf8, sizeof(utf8) - 1u);
            if (n < 0) n = 0;
            utf8[n] = '\0';
        }
        memset(&ev, 0, sizeof(ev));
        ev.kind = GUI_WL_KEY;
        ev.code = hid;
        ev.mods = mods;
        ev.flags = 1u; /* down */
        ev.timestamp_ns = gui_wl_ticks_ns();
        push_ev(w, &ev);

        /* Emit printable text event when Ctrl/Alt/Super are not held and IME is not active */
        if (n > 0 && !(mods & (GUI_WL_MOD_LCTRL | GUI_WL_MOD_RCTRL | GUI_WL_MOD_LALT | GUI_WL_MOD_RALT | GUI_WL_MOD_LSUPER | GUI_WL_MOD_RSUPER))) {
            unsigned char c0 = (unsigned char)utf8[0];
            if (c0 >= 0x20u && c0 != 0x7fu) {
                gui_wl_event tev;
                memset(&tev, 0, sizeof(tev));
                tev.kind = GUI_WL_TEXT;
                tev.timestamp_ns = ev.timestamp_ns;
                snprintf(tev.text, sizeof(tev.text), "%s", utf8);
                push_ev(w, &tev);
            }
        }

        if (w->rep_rate > 0 && w->xkb_keymap && xkb_keymap_key_repeats(w->xkb_keymap, key + 8u)) {
            w->rep_evdev = key;
            w->rep_hid = hid;
            snprintf(w->rep_utf8, sizeof(w->rep_utf8), "%s", utf8);
            w->rep_next_ns = ev.timestamp_ns + (uint64_t)(w->rep_delay > 0 ? w->rep_delay : 400) * 1000000ull;
        }
    } else {
        if (w->rep_evdev == key)
            w->rep_evdev = 0;
        memset(&ev, 0, sizeof(ev));
        ev.kind = GUI_WL_KEY;
        ev.code = hid;
        ev.mods = mods;
        ev.flags = 0u; /* up */
        ev.timestamp_ns = gui_wl_ticks_ns();
        push_ev(w, &ev);
    }
}

static void kb_modifiers(void *data, struct wl_keyboard *kb, uint32_t serial,
                         uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group)
{
    gui_wl *w = (gui_wl *)data;
    (void)kb; (void)serial;
    if (w->xkb_state)
        xkb_state_update_mask(w->xkb_state, depressed, latched, locked, 0, 0, group);
}

static void kb_repeat_info(void *data, struct wl_keyboard *kb, int32_t rate, int32_t delay)
{
    gui_wl *w = (gui_wl *)data;
    (void)kb;
    w->rep_rate = rate;
    w->rep_delay = delay;
}

static const struct wl_keyboard_listener kb_listener = {
    .keymap = kb_keymap,
    .enter = kb_enter,
    .leave = kb_leave,
    .key = kb_key,
    .modifiers = kb_modifiers,
    .repeat_info = kb_repeat_info
};

/* ---- wl_pointer (1:1 high-res pixel scroll + source + lift-off) ---- */
static void ptr_enter(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s, wl_fixed_t sx, wl_fixed_t sy)
{
    gui_wl *w = (gui_wl *)data;
    gui_wl_event ev;
    (void)p; (void)s;
    w->ptr_enter_serial = serial;
    w->ptr_x = (float)wl_fixed_to_double(sx);
    w->ptr_y = (float)wl_fixed_to_double(sy);
    memset(&ev, 0, sizeof(ev));
    ev.kind = GUI_WL_POINTER_MOVE;
    ev.code = w->ptr_buttons;
    ev.x = w->ptr_x;
    ev.y = w->ptr_y;
    ev.timestamp_ns = gui_wl_ticks_ns();
    push_ev(w, &ev);
}

static void ptr_leave(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s)
{
    gui_wl *w = (gui_wl *)data;
    gui_wl_event ev;
    (void)p; (void)serial; (void)s;
    memset(&ev, 0, sizeof(ev));
    ev.kind = GUI_WL_POINTER_LEAVE;
    ev.timestamp_ns = gui_wl_ticks_ns();
    push_ev(w, &ev);
}

static void ptr_motion(void *data, struct wl_pointer *p, uint32_t time_ms, wl_fixed_t sx, wl_fixed_t sy)
{
    gui_wl *w = (gui_wl *)data;
    gui_wl_event ev;
    (void)p; (void)time_ms;
    w->ptr_x = (float)wl_fixed_to_double(sx);
    w->ptr_y = (float)wl_fixed_to_double(sy);
    memset(&ev, 0, sizeof(ev));
    ev.kind = GUI_WL_POINTER_MOVE;
    ev.code = w->ptr_buttons;
    ev.x = w->ptr_x;
    ev.y = w->ptr_y;
    ev.timestamp_ns = gui_wl_ticks_ns();
    push_ev(w, &ev);
}

static void ptr_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t time_ms, uint32_t btn, uint32_t state)
{
    gui_wl *w = (gui_wl *)data;
    gui_wl_event ev;
    uint32_t b = (btn == 0x110u) ? 1u : (btn == 0x112u) ? 2u : (btn == 0x111u) ? 3u : 0u;
    (void)p; (void)time_ms;
    w->last_serial = serial;
    if (b == 0) return;
    uint64_t now_ns = gui_wl_ticks_ns();
    uint32_t clicks = 0u;
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
        w->ptr_buttons |= (1u << (b - 1u));
        float dx = w->ptr_x - w->last_click_x;
        float dy = w->ptr_y - w->last_click_y;
        if (b == w->last_click_btn && (now_ns - w->last_click_ns) <= 400000000ull &&
            dx >= -6.0f && dx <= 6.0f && dy >= -6.0f && dy <= 6.0f) {
            w->click_count = (w->click_count < 3u) ? (w->click_count + 1u) : 1u;
        } else {
            w->click_count = 1u;
        }
        w->last_click_ns = now_ns;
        w->last_click_btn = b;
        w->last_click_x = w->ptr_x;
        w->last_click_y = w->ptr_y;
        clicks = w->click_count;
    } else {
        w->ptr_buttons &= ~(1u << (b - 1u));
    }
    memset(&ev, 0, sizeof(ev));
    ev.kind = GUI_WL_POINTER_BUTTON;
    ev.code = b | (clicks << 16);
    ev.mods = current_mods(w);
    ev.flags = (state == WL_POINTER_BUTTON_STATE_PRESSED) ? 1u : 0u;
    ev.x = w->ptr_x;
    ev.y = w->ptr_y;
    ev.timestamp_ns = now_ns;
    push_ev(w, &ev);
}

static void ptr_axis(void *data, struct wl_pointer *p, uint32_t time_ms, uint32_t axis, wl_fixed_t val)
{
    gui_wl *w = (gui_wl *)data;
    (void)p; (void)time_ms;
    float v = (float)wl_fixed_to_double(val);
    if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) w->scroll_dy += v;
    else w->scroll_dx += v;
    w->scroll_pending = 1;
}

static void ptr_frame(void *data, struct wl_pointer *p)
{
    gui_wl *w = (gui_wl *)data;
    (void)p;
    if (w->scroll_pending || w->scroll_stop) {
        gui_wl_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.kind = GUI_WL_POINTER_SCROLL;
        if (w->scroll_has_v120) {
            ev.x = w->scroll_v120_dx * 15.0f;
            ev.y = w->scroll_v120_dy * 15.0f;
        } else {
            ev.x = w->scroll_dx;
            ev.y = w->scroll_dy;
        }
        ev.flags = (w->scroll_source ? 4u : 0u) | (w->scroll_stop ? 8u : 0u);
        ev.timestamp_ns = gui_wl_ticks_ns();
        if (ev.x != 0.0f || ev.y != 0.0f)
            push_ev(w, &ev);
        w->scroll_dx = w->scroll_dy = 0.0f;
        w->scroll_v120_dx = w->scroll_v120_dy = 0.0f;
        w->scroll_stop = 0;
        w->scroll_pending = 0;
        w->scroll_has_v120 = 0;
    }
}

static void ptr_axis_source(void *data, struct wl_pointer *p, uint32_t src)
{
    gui_wl *w = (gui_wl *)data;
    (void)p;
    w->scroll_source = (src == WL_POINTER_AXIS_SOURCE_FINGER || src == WL_POINTER_AXIS_SOURCE_CONTINUOUS) ? 1 : 0;
}

static void ptr_axis_stop(void *data, struct wl_pointer *p, uint32_t time_ms, uint32_t axis)
{
    gui_wl *w = (gui_wl *)data;
    (void)p; (void)time_ms; (void)axis;
    w->scroll_stop = 1;
}

static void ptr_axis_discrete(void *d, struct wl_pointer *p, uint32_t a, int32_t v) { (void)d; (void)p; (void)a; (void)v; }

static void ptr_axis_v120(void *data, struct wl_pointer *p, uint32_t axis, int32_t v120)
{
    gui_wl *w = (gui_wl *)data;
    float notches = (float)v120 / 120.0f;
    (void)p;
    w->scroll_has_v120 = 1;
    w->scroll_source = 0;
    if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) w->scroll_v120_dy += notches;
    else w->scroll_v120_dx += notches;
    w->scroll_pending = 1;
}

static void ptr_axis_rel_dir(void *d, struct wl_pointer *p, uint32_t a, uint32_t dir) { (void)d; (void)p; (void)a; (void)dir; }

static const struct wl_pointer_listener ptr_listener = {
    .enter = ptr_enter,
    .leave = ptr_leave,
    .motion = ptr_motion,
    .button = ptr_button,
    .axis = ptr_axis,
    .frame = ptr_frame,
    .axis_source = ptr_axis_source,
    .axis_stop = ptr_axis_stop,
    .axis_discrete = ptr_axis_discrete,
    .axis_value120 = ptr_axis_v120,
    .axis_relative_direction = ptr_axis_rel_dir
};

/* ---- zwp_text_input_v3 (CJK / IME) ---- */
static void ti_enter(void *d, struct zwp_text_input_v3 *ti, struct wl_surface *s) { (void)d; (void)ti; (void)s; }
static void ti_leave(void *d, struct zwp_text_input_v3 *ti, struct wl_surface *s) { (void)d; (void)ti; (void)s; }
static void ti_preedit(void *data, struct zwp_text_input_v3 *ti, const char *text, int32_t cb, int32_t ce)
{
    gui_wl *w = (gui_wl *)data;
    (void)ti;
    w->ime_has_preedit = 1;
    snprintf(w->ime_preedit, sizeof(w->ime_preedit), "%s", text ? text : "");
    w->ime_preedit_begin = cb;
    w->ime_preedit_end = ce;
}
static void ti_commit(void *data, struct zwp_text_input_v3 *ti, const char *text)
{
    gui_wl *w = (gui_wl *)data;
    (void)ti;
    w->ime_has_commit = 1;
    snprintf(w->ime_commit, sizeof(w->ime_commit), "%s", text ? text : "");
}
static void ti_delete_surr(void *d, struct zwp_text_input_v3 *ti, uint32_t b, uint32_t a) { (void)d; (void)ti; (void)b; (void)a; }
static void ti_done(void *data, struct zwp_text_input_v3 *ti, uint32_t serial)
{
    gui_wl *w = (gui_wl *)data;
    (void)ti; (void)serial;
    if (w->ime_has_commit) {
        gui_wl_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.kind = GUI_WL_TEXT;
        ev.timestamp_ns = gui_wl_ticks_ns();
        snprintf(ev.text, sizeof(ev.text), "%s", w->ime_commit);
        push_ev(w, &ev);
        w->ime_has_commit = 0;
        w->ime_commit[0] = '\0';
    }
    if (w->ime_has_preedit) {
        gui_wl_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.kind = GUI_WL_PREEDIT;
        ev.preedit_start = w->ime_preedit_begin;
        ev.preedit_end = w->ime_preedit_end;
        ev.timestamp_ns = gui_wl_ticks_ns();
        snprintf(ev.text, sizeof(ev.text), "%s", w->ime_preedit);
        push_ev(w, &ev);
        w->ime_has_preedit = 0;
        w->ime_preedit[0] = '\0';
    }
}
static const struct zwp_text_input_v3_listener ti_listener = {
    .enter = ti_enter,
    .leave = ti_leave,
    .preedit_string = ti_preedit,
    .commit_string = ti_commit,
    .delete_surrounding_text = ti_delete_surr,
    .done = ti_done
};

/* ---- wl_data_device (clipboard + file drop) ---- */
static void offer_mime(void *data, struct wl_data_offer *offer, const char *mime)
{
    gui_wl *w = (gui_wl *)data;
    if (!mime) return;
    int is_utf8 = (strcmp(mime, "text/plain;charset=utf-8") == 0 || strcmp(mime, "UTF8_STRING") == 0 || strcmp(mime, "text/plain") == 0);
    int is_png = (strcmp(mime, "image/png") == 0);
    int is_jpeg = (strcmp(mime, "image/jpeg") == 0 || strcmp(mime, "image/jpg") == 0);
    int is_webp = (strcmp(mime, "image/webp") == 0);
    if (offer == w->pending_offer) {
        if (is_utf8) w->pending_has_utf8 = 1;
        if (is_png) w->pending_has_png = 1;
        if (is_jpeg) w->pending_has_jpeg = 1;
        if (is_webp) w->pending_has_webp = 1;
    }
    if (offer == w->sel_offer) {
        if (is_utf8) w->sel_has_utf8 = 1;
        if (is_png) w->sel_has_png = 1;
        if (is_jpeg) w->sel_has_jpeg = 1;
        if (is_webp) w->sel_has_webp = 1;
    }
    if (strcmp(mime, "text/uri-list") == 0) {
        w->dnd_has_uri = 1;
    }
}
static void offer_src_act(void *d, struct wl_data_offer *o, uint32_t a) { (void)d; (void)o; (void)a; }
static void offer_act(void *d, struct wl_data_offer *o, uint32_t a) { (void)d; (void)o; (void)a; }
static const struct wl_data_offer_listener offer_listener = {
    .offer = offer_mime, .source_actions = offer_src_act, .action = offer_act
};

static void ddev_offer(void *data, struct wl_data_device *dd, struct wl_data_offer *id)
{
    gui_wl *w = (gui_wl *)data;
    (void)dd;
    w->pending_offer = id;
    w->pending_has_utf8 = 0;
    w->pending_has_png = 0;
    w->pending_has_jpeg = 0;
    wl_data_offer_add_listener(id, &offer_listener, w);
}
static void ddev_enter(void *data, struct wl_data_device *dd, uint32_t serial,
                       struct wl_surface *s, wl_fixed_t x, wl_fixed_t y, struct wl_data_offer *id)
{
    gui_wl *w = (gui_wl *)data;
    (void)dd; (void)s; (void)x; (void)y;
    if (w->dnd_offer && w->dnd_offer != id) wl_data_offer_destroy(w->dnd_offer);
    w->dnd_offer = id;
    if (id) wl_data_offer_accept(id, serial, "text/uri-list");
}
static void ddev_leave(void *data, struct wl_data_device *dd)
{
    gui_wl *w = (gui_wl *)data;
    (void)dd;
    if (w->dnd_offer) { wl_data_offer_destroy(w->dnd_offer); w->dnd_offer = NULL; }
    w->dnd_has_uri = 0;
}
static void ddev_motion(void *d, struct wl_data_device *dd, uint32_t t, wl_fixed_t x, wl_fixed_t y)
{ (void)d; (void)dd; (void)t; (void)x; (void)y; }

static size_t read_offer_pipe(gui_wl *w, struct wl_data_offer *offer, const char *mime, char *out, size_t cap)
{
    int fds[2];
    size_t got = 0;
    struct pollfd pfd;
    if (!offer || !out || cap < 2) return 0;
    if (pipe2(fds, O_CLOEXEC) != 0) return 0;
    wl_data_offer_receive(offer, mime, fds[1]);
    wl_display_flush(w->display);
    close(fds[1]);
    pfd.fd = fds[0];
    pfd.events = POLLIN;
    while (got + 1 < cap && poll(&pfd, 1, 250) > 0) {
        ssize_t n = read(fds[0], out + got, cap - 1 - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    close(fds[0]);
    out[got] = '\0';
    return got;
}

static void ddev_drop(void *data, struct wl_data_device *dd)
{
    gui_wl *w = (gui_wl *)data;
    char buf[512];
    size_t n;
    (void)dd;
    if (!w->dnd_offer) return;
    n = read_offer_pipe(w, w->dnd_offer, "text/uri-list", buf, sizeof(buf));
    wl_data_offer_finish(w->dnd_offer);
    wl_data_offer_destroy(w->dnd_offer);
    w->dnd_offer = NULL;
    w->dnd_has_uri = 0;
    if (n > 7 && strncmp(buf, "file://", 7) == 0) {
        gui_wl_event ev;
        char *p = buf + 7, *nl = strpbrk(p, "\r\n");
        if (nl) *nl = '\0';
        memset(&ev, 0, sizeof(ev));
        ev.kind = GUI_WL_DROP_FILE;
        ev.timestamp_ns = gui_wl_ticks_ns();
        snprintf(ev.text, sizeof(ev.text), "%s", p);
        push_ev(w, &ev);
    }
}
static void ddev_selection(void *data, struct wl_data_device *dd, struct wl_data_offer *id)
{
    gui_wl *w = (gui_wl *)data;
    (void)dd;
    if (w->sel_offer && w->sel_offer != id) wl_data_offer_destroy(w->sel_offer);
    w->sel_offer = id;
    if (id && id == w->pending_offer) {
        w->sel_has_utf8 = w->pending_has_utf8;
        w->sel_has_png = w->pending_has_png;
        w->sel_has_jpeg = w->pending_has_jpeg;
        w->sel_has_webp = w->pending_has_webp;
        w->pending_offer = NULL;
    } else {
        w->sel_has_utf8 = id ? 1 : 0;
        w->sel_has_png = 0;
        w->sel_has_jpeg = 0;
        w->sel_has_webp = 0;
    }
}
static const struct wl_data_device_listener ddev_listener = {
    .data_offer = ddev_offer,
    .enter = ddev_enter,
    .leave = ddev_leave,
    .motion = ddev_motion,
    .drop = ddev_drop,
    .selection = ddev_selection
};

static void dsrc_target(void *d, struct wl_data_source *s, const char *m) { (void)d; (void)s; (void)m; }
static void write_all_fd(int fd, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t wr = write(fd, p + off, len - off);
        if (wr > 0) {
            off += (size_t)wr;
        } else if (wr < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
}

static void dsrc_send(void *data, struct wl_data_source *s, const char *mime, int32_t fd)
{
    gui_wl *w = (gui_wl *)data;
    if (w->clip_source == s) {
        if (mime && strncmp(mime, "image/", 6) == 0 && w->clip_img_owned && w->clip_img_owned_len > 0) {
            write_all_fd(fd, w->clip_img_owned, w->clip_img_owned_len);
        } else if (w->clip_owned && w->clip_owned_len > 0) {
            write_all_fd(fd, w->clip_owned, w->clip_owned_len);
        }
    }
    close(fd);
}
static void dsrc_cancel(void *data, struct wl_data_source *s)
{
    gui_wl *w = (gui_wl *)data;
    if (w->clip_source == s) w->clip_source = NULL;
    wl_data_source_destroy(s);
}
static void dsrc_dnd_drop(void *d, struct wl_data_source *s) { (void)d; (void)s; }
static void dsrc_dnd_fin(void *d, struct wl_data_source *s) { (void)d; (void)s; }
static void dsrc_action(void *d, struct wl_data_source *s, uint32_t a) { (void)d; (void)s; (void)a; }
static const struct wl_data_source_listener dsrc_listener = {
    .target = dsrc_target, .send = dsrc_send, .cancelled = dsrc_cancel,
    .dnd_drop_performed = dsrc_dnd_drop, .dnd_finished = dsrc_dnd_fin, .action = dsrc_action
};

/* ---- wl_seat ---- */
static void seat_caps(void *data, struct wl_seat *seat, uint32_t caps)
{
    gui_wl *w = (gui_wl *)data;
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !w->keyboard) {
        w->keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(w->keyboard, &kb_listener, w);
    }
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !w->pointer) {
        w->pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(w->pointer, &ptr_listener, w);
        if (w->cursor_mgr && !w->cursor_dev)
            w->cursor_dev = wp_cursor_shape_manager_v1_get_pointer(w->cursor_mgr, w->pointer);
    }
}
static void seat_name(void *d, struct wl_seat *s, const char *n) { (void)d; (void)s; (void)n; }
static const struct wl_seat_listener seat_listener = { .capabilities = seat_caps, .name = seat_name };

/* ---- wl_registry ---- */
static void bg_effect_caps_cb(void *data, struct ext_background_effect_manager_v1 *mgr, uint32_t caps)
{
    gui_wl *w = (gui_wl *)data;
    (void)mgr;
    w->bg_effect_caps = caps;
}
static const struct ext_background_effect_manager_v1_listener bg_effect_mgr_listener = {
    .capabilities = bg_effect_caps_cb,
};

static void reg_global(void *data, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t ver)
{
    gui_wl *w = (gui_wl *)data;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        w->compositor = (struct wl_compositor *)wl_registry_bind(reg, name, &wl_compositor_interface, ver < 6u ? ver : 6u);
    } else if (strcmp(iface, wl_shm_interface.name) == 0) {
        w->shm = (struct wl_shm *)wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
        w->wm_base = (struct xdg_wm_base *)wl_registry_bind(reg, name, &xdg_wm_base_interface, ver < 6u ? ver : 6u);
        xdg_wm_base_add_listener(w->wm_base, &wm_listener, w);
    } else if (strcmp(iface, zxdg_decoration_manager_v1_interface.name) == 0) {
        w->deco_mgr = (struct zxdg_decoration_manager_v1 *)wl_registry_bind(reg, name, &zxdg_decoration_manager_v1_interface, 1);
    } else if (strcmp(iface, wp_fractional_scale_manager_v1_interface.name) == 0) {
        w->frac_mgr = (struct wp_fractional_scale_manager_v1 *)wl_registry_bind(reg, name, &wp_fractional_scale_manager_v1_interface, 1);
    } else if (strcmp(iface, wp_viewporter_interface.name) == 0) {
        w->viewporter = (struct wp_viewporter *)wl_registry_bind(reg, name, &wp_viewporter_interface, 1);
    } else if (strcmp(iface, wp_cursor_shape_manager_v1_interface.name) == 0) {
        w->cursor_mgr = (struct wp_cursor_shape_manager_v1 *)wl_registry_bind(reg, name, &wp_cursor_shape_manager_v1_interface, 1);
    } else if (strcmp(iface, zwp_text_input_manager_v3_interface.name) == 0) {
        w->ti_mgr = (struct zwp_text_input_manager_v3 *)wl_registry_bind(reg, name, &zwp_text_input_manager_v3_interface, 1);
    } else if (strcmp(iface, wl_data_device_manager_interface.name) == 0) {
        w->data_mgr = (struct wl_data_device_manager *)wl_registry_bind(reg, name, &wl_data_device_manager_interface, ver < 3u ? ver : 3u);
    } else if (strcmp(iface, zwp_linux_dmabuf_v1_interface.name) == 0 && ver >= 4u) {
        w->dmabuf = (struct zwp_linux_dmabuf_v1 *)wl_registry_bind(reg, name, &zwp_linux_dmabuf_v1_interface, 4);
    } else if (strcmp(iface, ext_background_effect_manager_v1_interface.name) == 0) {
        w->bg_effect_mgr = (struct ext_background_effect_manager_v1 *)wl_registry_bind(reg, name, &ext_background_effect_manager_v1_interface, 1);
        ext_background_effect_manager_v1_add_listener(w->bg_effect_mgr, &bg_effect_mgr_listener, w);
    } else if (strcmp(iface, wl_seat_interface.name) == 0 && !w->seat) {
        w->seat = (struct wl_seat *)wl_registry_bind(reg, name, &wl_seat_interface, ver < 8u ? ver : 8u);
        wl_seat_add_listener(w->seat, &seat_listener, w);
    }
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t n) { (void)d; (void)r; (void)n; }
static const struct wl_registry_listener reg_listener = { .global = reg_global, .global_remove = reg_remove };

gui_wl *gui_wl_open(const char *title, const char *app_id,
                    uint32_t width, uint32_t height,
                    uint32_t min_width, uint32_t min_height,
                    int transparent, uint32_t initial_bg_rgb)
{
    gui_wl *w = (gui_wl *)calloc(1, sizeof(*w));
    if (!w) return NULL;
    w->logical_w = width ? width : 960u;
    w->logical_h = height ? height : 640u;
    w->scale_120 = 120u;
    w->transparent = transparent ? 1 : 0;
    w->xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);

    w->display = wl_display_connect(NULL);
    if (!w->display) { gui_wl_close(w); return NULL; }

    w->registry = wl_display_get_registry(w->display);
    wl_registry_add_listener(w->registry, &reg_listener, w);
    wl_display_roundtrip(w->display);
    if (!w->compositor || !w->wm_base) { gui_wl_close(w); return NULL; }

    if (w->dmabuf) {
        w->dmabuf_fb = zwp_linux_dmabuf_v1_get_default_feedback(w->dmabuf);
        zwp_linux_dmabuf_feedback_v1_add_listener(w->dmabuf_fb, &dmabuf_fb_listener, w);
    }
    if (w->seat && w->data_mgr) {
        w->data_dev = wl_data_device_manager_get_data_device(w->data_mgr, w->seat);
        wl_data_device_add_listener(w->data_dev, &ddev_listener, w);
    }
    if (w->seat && w->ti_mgr) {
        w->text_input = zwp_text_input_manager_v3_get_text_input(w->ti_mgr, w->seat);
        zwp_text_input_v3_add_listener(w->text_input, &ti_listener, w);
    }
    if (w->pointer && w->cursor_mgr && !w->cursor_dev)
        w->cursor_dev = wp_cursor_shape_manager_v1_get_pointer(w->cursor_mgr, w->pointer);

    w->surface = wl_compositor_create_surface(w->compositor);
    if (!w->surface) { gui_wl_close(w); return NULL; }

    if (w->frac_mgr) {
        w->frac_scale = wp_fractional_scale_manager_v1_get_fractional_scale(w->frac_mgr, w->surface);
        wp_fractional_scale_v1_add_listener(w->frac_scale, &frac_listener, w);
    }
    if (w->viewporter)
        w->viewport = wp_viewporter_get_viewport(w->viewporter, w->surface);
    if (w->bg_effect_mgr)
        w->bg_effect = ext_background_effect_manager_v1_get_background_effect(w->bg_effect_mgr, w->surface);

    w->xdg_surf = xdg_wm_base_get_xdg_surface(w->wm_base, w->surface);
    xdg_surface_add_listener(w->xdg_surf, &xdg_surf_listener, w);
    w->toplevel = xdg_surface_get_toplevel(w->xdg_surf);
    xdg_toplevel_add_listener(w->toplevel, &toplevel_listener, w);
    if (title) xdg_toplevel_set_title(w->toplevel, title);
    if (app_id) xdg_toplevel_set_app_id(w->toplevel, app_id);
    if (min_width || min_height)
        xdg_toplevel_set_min_size(w->toplevel, (int32_t)min_width, (int32_t)min_height);
    if (w->deco_mgr) {
        w->deco = zxdg_decoration_manager_v1_get_toplevel_decoration(w->deco_mgr, w->toplevel);
        zxdg_toplevel_decoration_v1_set_mode(w->deco, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    }

    wl_surface_commit(w->surface);
    /* Wait for initial xdg_surface.configure + dmabuf main_device + fractional scale */
    while (!w->configured && wl_display_dispatch(w->display) != -1) {}
    wl_display_roundtrip(w->display);

    update_surface_geometry(w);
    /* Immediate <=50ms CPU first frame before caller even starts Vulkan! */
    paint_shm_first_frame(w, initial_bg_rgb);
    w->dlg_fd = -1;
    g_active_wl = w;
    return w;
}

void gui_wl_close(gui_wl *w)
{
    if (!w) return;
    if (g_active_wl == w) g_active_wl = NULL;
    if (w->dlg_fd >= 0) { close(w->dlg_fd); w->dlg_fd = -1; }
    if (w->dlg_pid > 0) { waitpid(w->dlg_pid, NULL, WNOHANG); w->dlg_pid = 0; }
    if (w->clip_source) wl_data_source_destroy(w->clip_source);
    free(w->clip_owned);
    free(w->clip_img_owned);
    if (w->sel_offer) wl_data_offer_destroy(w->sel_offer);
    if (w->dnd_offer) wl_data_offer_destroy(w->dnd_offer);
    if (w->text_input) zwp_text_input_v3_destroy(w->text_input);
    if (w->cursor_dev) wp_cursor_shape_device_v1_destroy(w->cursor_dev);
    if (w->deco) zxdg_toplevel_decoration_v1_destroy(w->deco);
    if (w->toplevel) xdg_toplevel_destroy(w->toplevel);
    if (w->xdg_surf) xdg_surface_destroy(w->xdg_surf);
    if (w->bg_effect) ext_background_effect_surface_v1_destroy(w->bg_effect);
    if (w->viewport) wp_viewport_destroy(w->viewport);
    if (w->frac_scale) wp_fractional_scale_v1_destroy(w->frac_scale);
    if (w->surface) wl_surface_destroy(w->surface);
    if (w->bg_effect_mgr) ext_background_effect_manager_v1_destroy(w->bg_effect_mgr);
    if (w->dmabuf_fb) zwp_linux_dmabuf_feedback_v1_destroy(w->dmabuf_fb);
    if (w->keyboard) wl_keyboard_destroy(w->keyboard);
    if (w->pointer) wl_pointer_destroy(w->pointer);
    if (w->data_dev) wl_data_device_destroy(w->data_dev);
    if (w->xkb_state) xkb_state_unref(w->xkb_state);
    if (w->xkb_keymap) xkb_keymap_unref(w->xkb_keymap);
    if (w->xkb_ctx) xkb_context_unref(w->xkb_ctx);
    if (w->display) wl_display_disconnect(w->display);
    free(w);
}

void *gui_wl_display(const gui_wl *w) { return w ? w->display : NULL; }
void *gui_wl_surface(const gui_wl *w) { return w ? w->surface : NULL; }
uint64_t gui_wl_drm_device(const gui_wl *w) { return w ? w->drm_dev : 0; }
uint32_t gui_wl_logical_width(const gui_wl *w) { return w ? w->logical_w : 0; }
uint32_t gui_wl_logical_height(const gui_wl *w) { return w ? w->logical_h : 0; }
uint32_t gui_wl_pixel_width(const gui_wl *w) { return w ? w->pixel_w : 0; }
uint32_t gui_wl_pixel_height(const gui_wl *w) { return w ? w->pixel_h : 0; }
float gui_wl_scale(const gui_wl *w) { return w ? (float)(w->scale_120 ? w->scale_120 : 120u) / 120.0f : 1.0f; }
int gui_wl_focused(const gui_wl *w) { return w ? w->focused : 0; }
gui_wl *gui_wl_active(void) { return g_active_wl; }
float gui_wl_pointer_x(const gui_wl *w) { return w ? w->ptr_x : 0.0f; }
float gui_wl_pointer_y(const gui_wl *w) { return w ? w->ptr_y : 0.0f; }
const char *gui_wl_last_text(const gui_wl *w) { return w ? w->last_text : ""; }

int gui_wl_open_file_dialog(gui_wl *w)
{
    int pfd[2];
    pid_t pid;
    if (!w || w->dlg_pid > 0) return -1;
    if (pipe(pfd) < 0) return -1;
    pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        close(pfd[1]);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) { dup2(devnull, STDERR_FILENO); close(devnull); }
        execlp("zenity", "zenity", "--file-selection", "--multiple", "--separator=\n", "--title=Attach files", (char *)NULL);
        execlp("kdialog", "kdialog", "--getopenfilename", "--multiple", "--separate-output", ".", (char *)NULL);
        _exit(127);
    }
    close(pfd[1]);
    fcntl(pfd[0], F_SETFL, O_NONBLOCK);
    w->dlg_pid = pid;
    w->dlg_fd = pfd[0];
    w->dlg_len = 0;
    w->dlg_buf[0] = '\0';
    return 0;
}

int gui_wl_poll_file_dialog(gui_wl *w, char *out_path, size_t cap)
{
    int status = 0;
    if (!w || w->dlg_pid <= 0) return 0;
    if (w->dlg_fd >= 0) {
        for (;;) {
            if (w->dlg_len + 1u >= sizeof(w->dlg_buf)) break;
            ssize_t n = read(w->dlg_fd, w->dlg_buf + w->dlg_len, sizeof(w->dlg_buf) - 1u - w->dlg_len);
            if (n > 0) w->dlg_len += (size_t)n;
            else break;
        }
    }
    if (waitpid(w->dlg_pid, &status, WNOHANG) <= 0)
        return 0;
    if (w->dlg_fd >= 0) {
        for (;;) {
            if (w->dlg_len + 1u >= sizeof(w->dlg_buf)) break;
            ssize_t n = read(w->dlg_fd, w->dlg_buf + w->dlg_len, sizeof(w->dlg_buf) - 1u - w->dlg_len);
            if (n > 0) w->dlg_len += (size_t)n;
            else break;
        }
        close(w->dlg_fd);
        w->dlg_fd = -1;
    }
    w->dlg_pid = 0;
    while (w->dlg_len > 0 && (w->dlg_buf[w->dlg_len - 1] == '\n' || w->dlg_buf[w->dlg_len - 1] == '\r'))
        w->dlg_len--;
    w->dlg_buf[w->dlg_len] = '\0';
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0 || w->dlg_len == 0) {
        if (out_path && cap > 0) out_path[0] = '\0';
        return 1;
    }
    if (out_path && cap > 0) {
        size_t cp = (w->dlg_len < cap - 1u) ? w->dlg_len : (cap - 1u);
        memcpy(out_path, w->dlg_buf, cp);
        out_path[cp] = '\0';
        return (int)cp + 1;
    }
    return 1;
}

void gui_wl_set_title(gui_wl *w, const char *title)
{
    if (w && w->toplevel && title) {
        xdg_toplevel_set_title(w->toplevel, title);
        wl_display_flush(w->display);
    }
}

void gui_wl_set_transparent(gui_wl *w, int transparent)
{
    if (!w) return;
    w->transparent = transparent ? 1 : 0;
    update_surface_geometry(w);
    if (w->surface) wl_surface_commit(w->surface);
}

void gui_wl_set_cursor(gui_wl *w, gui_wl_cursor shape)
{
    uint32_t s = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
    if (!w || !w->cursor_dev || !w->ptr_enter_serial) return;
    if (shape == GUI_WL_CURSOR_TEXT) s = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT;
    else if (shape == GUI_WL_CURSOR_HAND) s = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER;
    else if (shape == GUI_WL_CURSOR_SPLIT) s = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_COL_RESIZE;
    wp_cursor_shape_device_v1_set_shape(w->cursor_dev, w->ptr_enter_serial, s);
}

void gui_wl_set_text_input(gui_wl *w, int enabled,
                           int32_t x, int32_t y, int32_t width, int32_t height)
{
    if (!w || !w->text_input) return;
    if (enabled) {
        if (!w->ti_enabled) {
            zwp_text_input_v3_enable(w->text_input);
            w->ti_enabled = 1;
        }
        zwp_text_input_v3_set_cursor_rectangle(w->text_input, x, y, width > 0 ? width : 1, height > 0 ? height : 18);
        zwp_text_input_v3_commit(w->text_input);
    } else if (w->ti_enabled) {
        zwp_text_input_v3_disable(w->text_input);
        zwp_text_input_v3_commit(w->text_input);
        w->ti_enabled = 0;
    }
}

static size_t read_offer_pipe_bin(gui_wl *w, struct wl_data_offer *offer, const char *mime, uint8_t *out, size_t cap)
{
    int fds[2];
    size_t got = 0;
    struct pollfd pfd;
    if (!offer || !out || cap == 0) return 0;
    if (pipe2(fds, O_CLOEXEC) != 0) return 0;
    wl_data_offer_receive(offer, mime, fds[1]);
    wl_display_flush(w->display);
    close(fds[1]);
    pfd.fd = fds[0];
    pfd.events = POLLIN;
    while (got < cap && poll(&pfd, 1, 400) > 0) {
        ssize_t n = read(fds[0], out + got, cap - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    close(fds[0]);
    return got;
}

static const char *detect_image_mime(const uint8_t *img, size_t len)
{
    if (len >= 8 && img[0] == 0x89 && img[1] == 'P' && img[2] == 'N' && img[3] == 'G')
        return "image/png";
    if (len >= 3 && img[0] == 0xff && img[1] == 0xd8 && img[2] == 0xff)
        return "image/jpeg";
    if (len >= 12 && memcmp(img, "RIFF", 4) == 0 && memcmp(img + 8, "WEBP", 4) == 0)
        return "image/webp";
    if (len >= 6 && memcmp(img, "GIF8", 4) == 0)
        return "image/gif";
    return "image/png";
}

size_t gui_wl_clipboard_get(gui_wl *w, char *out_buf, size_t cap)
{
    if (!w || !out_buf || cap < 2) return 0;
    if (w->clip_source) {
        if (!w->clip_owned || w->clip_owned_len == 0) return 0;
        size_t n = w->clip_owned_len;
        if (n >= cap) n = cap - 1;
        memcpy(out_buf, w->clip_owned, n);
        out_buf[n] = '\0';
        return n;
    }
    if (!w->sel_offer) return 0;
    if (!w->sel_has_utf8 && (w->sel_has_png || w->sel_has_jpeg || w->sel_has_webp)) return 0;
    return read_offer_pipe(w, w->sel_offer, "text/plain;charset=utf-8", out_buf, cap);
}

int gui_wl_clipboard_has_image(const gui_wl *w)
{
    if (!w) return 0;
    if (w->clip_source)
        return (w->clip_img_owned && w->clip_img_owned_len > 0) ? 1 : 0;
    if (!w->sel_offer) return 0;
    return (w->sel_has_png || w->sel_has_jpeg || w->sel_has_webp) ? 1 : 0;
}

size_t gui_wl_clipboard_get_image(gui_wl *w, uint8_t *out_buf, size_t cap, int *out_is_jpeg)
{
    if (out_is_jpeg) *out_is_jpeg = 0;
    if (!w || !out_buf || cap < 32) return 0;
    if (w->clip_source) {
        if (!w->clip_img_owned || w->clip_img_owned_len == 0 || w->clip_img_owned_len > cap)
            return 0;
        memcpy(out_buf, w->clip_img_owned, w->clip_img_owned_len);
        if (out_is_jpeg) *out_is_jpeg = (strcmp(w->clip_img_mime, "image/jpeg") == 0) ? 1 : 0;
        return w->clip_img_owned_len;
    }
    if (!w->sel_offer) return 0;
    if (w->sel_has_png) {
        size_t n = read_offer_pipe_bin(w, w->sel_offer, "image/png", out_buf, cap);
        if (n >= 33) {
            if (out_is_jpeg) *out_is_jpeg = 0;
            return n;
        }
    }
    if (w->sel_has_jpeg) {
        size_t n = read_offer_pipe_bin(w, w->sel_offer, "image/jpeg", out_buf, cap);
        if (n >= 32) {
            if (out_is_jpeg) *out_is_jpeg = 1;
            return n;
        }
    }
    if (w->sel_has_webp) {
        size_t n = read_offer_pipe_bin(w, w->sel_offer, "image/webp", out_buf, cap);
        if (n >= 32) {
            if (out_is_jpeg) *out_is_jpeg = 0;
            return n;
        }
    }
    return 0;
}

int gui_wl_clipboard_set(gui_wl *w, const char *utf8, size_t len)
{
    struct wl_data_source *src;
    if (!w || !w->data_mgr || !w->data_dev || !utf8 || len == 0) return -1;
    free(w->clip_owned);
    w->clip_owned = (char *)malloc(len + 1);
    if (!w->clip_owned) return -1;
    memcpy(w->clip_owned, utf8, len);
    w->clip_owned[len] = '\0';
    w->clip_owned_len = len;
    free(w->clip_img_owned);
    w->clip_img_owned = NULL;
    w->clip_img_owned_len = 0;
    w->clip_img_mime[0] = '\0';

    src = wl_data_device_manager_create_data_source(w->data_mgr);
    if (!src) return -1;
    wl_data_source_add_listener(src, &dsrc_listener, w);
    wl_data_source_offer(src, "text/plain;charset=utf-8");
    wl_data_source_offer(src, "text/plain");
    wl_data_source_offer(src, "UTF8_STRING");
    wl_data_device_set_selection(w->data_dev, src, w->last_serial);
    w->clip_source = src;
    wl_display_flush(w->display);
    return 0;
}

int gui_wl_clipboard_set_image(gui_wl *w, const uint8_t *img, size_t img_len,
                               const char *utf8, size_t utf8_len)
{
    struct wl_data_source *src;
    uint8_t *img_copy;
    char *txt_copy = NULL;
    const char *mime;
    if (!w || !w->data_mgr || !w->data_dev || !img || img_len == 0) return -1;
    img_copy = (uint8_t *)malloc(img_len);
    if (!img_copy) return -1;
    memcpy(img_copy, img, img_len);
    if (utf8 && utf8_len > 0) {
        txt_copy = (char *)malloc(utf8_len + 1);
        if (!txt_copy) { free(img_copy); return -1; }
        memcpy(txt_copy, utf8, utf8_len);
        txt_copy[utf8_len] = '\0';
    }
    src = wl_data_device_manager_create_data_source(w->data_mgr);
    if (!src) {
        free(img_copy);
        free(txt_copy);
        return -1;
    }
    free(w->clip_img_owned);
    w->clip_img_owned = img_copy;
    w->clip_img_owned_len = img_len;
    mime = detect_image_mime(img_copy, img_len);
    snprintf(w->clip_img_mime, sizeof(w->clip_img_mime), "%s", mime);
    free(w->clip_owned);
    w->clip_owned = txt_copy;
    w->clip_owned_len = txt_copy ? utf8_len : 0;

    wl_data_source_add_listener(src, &dsrc_listener, w);
    wl_data_source_offer(src, w->clip_img_mime);
    if (txt_copy && utf8_len > 0) {
        wl_data_source_offer(src, "text/plain;charset=utf-8");
        wl_data_source_offer(src, "text/plain");
        wl_data_source_offer(src, "UTF8_STRING");
    }
    wl_data_device_set_selection(w->data_dev, src, w->last_serial);
    w->clip_source = src;
    wl_display_flush(w->display);
    return 0;
}

static void pump_repeat(gui_wl *w)
{
    uint64_t now;
    if (!w->rep_evdev || w->rep_rate <= 0) return;
    now = gui_wl_ticks_ns();
    if (now >= w->rep_next_ns) {
        gui_wl_event ev;
        uint32_t mods = current_mods(w);
        memset(&ev, 0, sizeof(ev));
        ev.kind = GUI_WL_KEY;
        ev.code = w->rep_hid;
        ev.mods = mods;
        ev.flags = 1u | 2u; /* down + repeat */
        ev.timestamp_ns = now;
        push_ev(w, &ev);
        if (w->rep_utf8[0] >= 0x20 && w->rep_utf8[0] != 0x7f &&
            !(mods & (GUI_WL_MOD_LCTRL | GUI_WL_MOD_RCTRL | GUI_WL_MOD_LALT | GUI_WL_MOD_RALT | GUI_WL_MOD_LSUPER | GUI_WL_MOD_RSUPER))) {
            gui_wl_event tev;
            memset(&tev, 0, sizeof(tev));
            tev.kind = GUI_WL_TEXT;
            tev.timestamp_ns = now;
            snprintf(tev.text, sizeof(tev.text), "%s", w->rep_utf8);
            push_ev(w, &tev);
        }
        w->rep_next_ns = now + (1000000000ull / (uint64_t)w->rep_rate);
    }
}

static void drain_wayland_nonblock(gui_wl *w)
{
    /* Flush all ready Wayland socket packets non-blockingly so high-Hz pointer moves
     * always coalesce into the single latest coordinate before rendering the next frame. */
    for (int iter = 0; iter < 32; ++iter) {
        while (wl_display_prepare_read(w->display) != 0)
            wl_display_dispatch_pending(w->display);
        wl_display_flush(w->display);
        struct pollfd pfd;
        pfd.fd = wl_display_get_fd(w->display);
        pfd.events = POLLIN;
        pfd.revents = 0;
        if (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
            if (wl_display_read_events(w->display) == 0)
                wl_display_dispatch_pending(w->display);
            else
                break;
        } else {
            wl_display_cancel_read(w->display);
            break;
        }
    }
}

int gui_wl_poll_event(gui_wl *w, gui_wl_event *out)
{
    if (!w || !out) return -1;
    drain_wayland_nonblock(w);
    pump_repeat(w);
    if (w->ev_head != w->ev_tail) {
        *out = w->evq[w->ev_head];
        memcpy(w->last_text, out->text, sizeof(w->last_text));
        w->ev_head = (w->ev_head + 1u) % EV_CAP;
        return 1;
    }
    return 0;
}

int gui_wl_peek_event(gui_wl *w, gui_wl_event *out)
{
    if (!w || !out) return -1;
    pump_repeat(w);
    if (w->ev_head == w->ev_tail) {
        wl_display_dispatch_pending(w->display);
        pump_repeat(w);
    }
    if (w->ev_head != w->ev_tail) {
        *out = w->evq[w->ev_head];
        return 1;
    }
    return 0;
}

int gui_wl_wait_event(gui_wl *w, gui_wl_event *out, int timeout_ms)
{
    int fd, wait_ms;
    struct pollfd pfd;
    if (!w || !out) return -1;
    if (gui_wl_poll_event(w, out) > 0) return 1;

    while (wl_display_prepare_read(w->display) != 0) {
        wl_display_dispatch_pending(w->display);
        if (gui_wl_poll_event(w, out) > 0) return 1;
    }
    if (wl_display_flush(w->display) < 0 && errno != EAGAIN) {
        wl_display_cancel_read(w->display);
        return -1;
    }

    wait_ms = timeout_ms;
    if (w->rep_evdev && w->rep_rate > 0) {
        uint64_t now = gui_wl_ticks_ns();
        int rep_ms = (w->rep_next_ns > now) ? (int)((w->rep_next_ns - now) / 1000000ull) + 1 : 0;
        if (wait_ms < 0 || rep_ms < wait_ms) wait_ms = rep_ms;
    }

    fd = wl_display_get_fd(w->display);
    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    if (poll(&pfd, 1, wait_ms) > 0) {
        if (pfd.revents & (POLLERR | POLLHUP)) {
            wl_display_cancel_read(w->display);
            return -1;
        }
        if (wl_display_read_events(w->display) < 0)
            return -1;
        wl_display_dispatch_pending(w->display);
    } else {
        wl_display_cancel_read(w->display);
    }
    return gui_wl_poll_event(w, out);
}

/* C ABI trampolines for AccessKit functions taking 32-byte structs by value
 * (Grail 0.9 removed `byval`; Grail passes pointers to these thin C wrappers). */
typedef struct { double x0, y0, x1, y1; } gui_access_bounds;
typedef struct { uint64_t anchor, start, focus, end; } gui_access_selection;

void gui_access_set_bounds(void *fn, uint64_t node, const gui_access_bounds *b) {
    if (!fn || !b) return;
    ((void (*)(uint64_t, gui_access_bounds))fn)(node, *b);
}

void gui_access_set_text_selection(void *fn, uint64_t node, const gui_access_selection *s) {
    if (!fn || !s) return;
    ((void (*)(uint64_t, gui_access_selection))fn)(node, *s);
}

static int resolve_self_exe(char *buf, size_t cap)
{
    ssize_t n = readlink("/proc/self/exe", buf, cap - 1);
    if (n <= 0 || (size_t)n >= cap) return 0;
    buf[n] = '\0';
    /* Strip Linux " (deleted)" suffix when the binary was atomically replaced via rename(). */
    const char *del = " (deleted)";
    size_t dlen = strlen(del);
    if ((size_t)n > dlen && strcmp(buf + n - dlen, del) == 0) {
        buf[n - dlen] = '\0';
    }
    return 1;
}

uint64_t gui_wl_exe_stamp(void)
{
    char path[4096];
    struct stat st;
    uint64_t h;
    if (!resolve_self_exe(path, sizeof(path))) return 0;
    if (stat(path, &st) != 0) return 0;
    if (!S_ISREG(st.st_mode) || st.st_size < 65536) return 0;
    h = 14695981039346656037ULL;
    h = (h ^ (uint64_t)st.st_ino) * 1099511628211ULL;
    h = (h ^ (uint64_t)st.st_size) * 1099511628211ULL;
    h = (h ^ (uint64_t)st.st_mtim.tv_sec) * 1099511628211ULL;
    h = (h ^ (uint64_t)st.st_mtim.tv_nsec) * 1099511628211ULL;
    return h ? h : 1;
}

void gui_wl_reexec(const char *restore_path)
{
    char path[4096];
    char *argv[2];
    if (!resolve_self_exe(path, sizeof(path))) return;
    if (restore_path && restore_path[0]) {
        setenv("BORG_UI_RESTORE", restore_path, 1);
    }
    argv[0] = path;
    argv[1] = NULL;
    execv(path, argv);
}
