/* grail_wl.h - Pure native Wayland platform layer for grail-ui (zero SDL). */
#ifndef GRAIL_WL_H
#define GRAIL_WL_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct gui_wl gui_wl;

typedef enum gui_wl_event_kind {
    GUI_WL_NONE = 0,
    GUI_WL_CLOSE = 1,
    GUI_WL_RESIZE = 2,          /* width/height logical, pixel_w/pixel_h physical, scale */
    GUI_WL_FOCUS = 3,           /* focused: 1 or 0 */
    GUI_WL_KEY = 4,             /* hid_scancode, mods, down, repeat, text[64] */
    GUI_WL_TEXT = 5,            /* committed UTF-8 text (IME or typing) */
    GUI_WL_PREEDIT = 6,         /* IME preedit UTF-8 + preedit_start/end byte offsets */
    GUI_WL_POINTER_MOVE = 7,    /* x, y logical, buttons mask */
    GUI_WL_POINTER_BUTTON = 8,  /* button (1=L,2=M,3=R), down, x, y, buttons */
    GUI_WL_POINTER_SCROLL = 9,  /* dx, dy, is_finger (1=trackpad, 0=wheel), is_stop */
    GUI_WL_POINTER_LEAVE = 10,
    GUI_WL_DROP_FILE = 11,      /* text = local file path from text/uri-list */
    GUI_WL_PINCH = 12           /* x, y between the fingers; code: bits of the float they spread by;
                                 * flags bit 0 began, bit 1 ended. Phones only. */
} gui_wl_event_kind;

typedef enum gui_wl_mod {
    GUI_WL_MOD_LSHIFT = 1u << 0,
    GUI_WL_MOD_RSHIFT = 1u << 1,
    GUI_WL_MOD_LCTRL  = 1u << 6,
    GUI_WL_MOD_RCTRL  = 1u << 7,
    GUI_WL_MOD_LALT   = 1u << 8,
    GUI_WL_MOD_RALT   = 1u << 9,
    GUI_WL_MOD_LSUPER = 1u << 10,
    GUI_WL_MOD_RSUPER = 1u << 11
} gui_wl_mod;

typedef enum gui_wl_cursor {
    GUI_WL_CURSOR_DEFAULT = 0,
    GUI_WL_CURSOR_TEXT = 1,
    GUI_WL_CURSOR_HAND = 2,
    GUI_WL_CURSOR_SPLIT = 3
} gui_wl_cursor;

typedef struct gui_wl_event {
    uint32_t kind;
    uint32_t code;          /* USB HID scancode (KEY), button|(clicks<<16) (BUTTON), or buttons mask (MOVE) */
    uint32_t mods;          /* SDL-compatible mod bitmask (Shift=0x3, Ctrl=0xc0, Alt=0x300, Super=0xc00) */
    uint32_t flags;         /* down (bit 0), repeat (bit 1), is_finger (bit 2), is_stop (bit 3),
                               phone drag (bit 4), cancelled phone stop (bit 5) */
    float x, y;             /* logical coords or scroll dx, dy */
    int32_t preedit_start;
    int32_t preedit_end;
    uint64_t timestamp_ns;
    char text[512];
} gui_wl_event;

/* Open a native Wayland window, paint an immediate CPU wl_shm first frame (<=50ms launch),
 * and resolve the compositor's main DRM GPU dev_t via linux-dmabuf-v1. */
gui_wl *gui_wl_open(const char *title, const char *app_id,
                    uint32_t width, uint32_t height,
                    uint32_t min_width, uint32_t min_height,
                    int transparent, uint32_t initial_bg_rgb);

void gui_wl_close(gui_wl *w);

/* Native Wayland handles for Vulkan swapchain creation. */
void *gui_wl_display(const gui_wl *w);
void *gui_wl_surface(const gui_wl *w);
uint64_t gui_wl_drm_device(const gui_wl *w);

/* Current logical & physical pixel dimensions and fractional scale. */
uint32_t gui_wl_logical_width(const gui_wl *w);
uint32_t gui_wl_logical_height(const gui_wl *w);
uint32_t gui_wl_pixel_width(const gui_wl *w);
uint32_t gui_wl_pixel_height(const gui_wl *w);
float gui_wl_scale(const gui_wl *w);
int gui_wl_focused(const gui_wl *w);

/* Update window title, opaque/transparent state, cursor shape, and IME state. */
void gui_wl_set_title(gui_wl *w, const char *title);
void gui_wl_set_transparent(gui_wl *w, int transparent);
void gui_wl_set_cursor(gui_wl *w, gui_wl_cursor shape);
void gui_wl_set_text_input(gui_wl *w, int enabled,
                           int32_t x, int32_t y, int32_t width, int32_t height);

/* Bidirectional clipboard (UTF-8). gui_wl_clipboard_get returns bytes written (NUL-terminated). */
size_t gui_wl_clipboard_get(gui_wl *w, char *out_buf, size_t cap);
int gui_wl_clipboard_has_image(const gui_wl *w);
size_t gui_wl_clipboard_get_image(gui_wl *w, uint8_t *out_buf, size_t cap, int *out_is_jpeg);
int gui_wl_clipboard_set(gui_wl *w, const char *utf8, size_t len);
int gui_wl_clipboard_set_image(gui_wl *w, const uint8_t *img, size_t img_len,
                               const char *utf8, size_t utf8_len);

/* Sleep efficiently (0% CPU via poll) until an event arrives or timeout_ms elapses.
 * Returns 1 if an event was popped into *out, 0 on timeout, -1 on Wayland disconnect. */
int gui_wl_wait_event(gui_wl *w, gui_wl_event *out, int timeout_ms);
int gui_wl_poll_event(gui_wl *w, gui_wl_event *out);
int gui_wl_peek_event(gui_wl *w, gui_wl_event *out);

gui_wl *gui_wl_active(void);
float gui_wl_pointer_x(const gui_wl *w);
float gui_wl_pointer_y(const gui_wl *w);
const char *gui_wl_last_text(const gui_wl *w);

/* Non-blocking native file picker (zenity / kdialog fallback).
 * gui_wl_open_file_dialog returns 0 on launch, -1 if unavailable.
 * gui_wl_poll_file_dialog returns 0 while open, 1 if cancelled/empty, or len+1 with path in out_path. */
int gui_wl_open_file_dialog(gui_wl *w);
int gui_wl_poll_file_dialog(gui_wl *w, char *out_path, size_t cap);

uint64_t gui_wl_ticks_ns(void);

#if defined(__ANDROID__) || defined(GRAIL_IOS)
/* A phone's logical size and pointer coordinates cover only what system bars and the on-screen
 * keyboard leave free; its corner is this many pixels into the surface (gui_vk_set_origin). */
float gui_wl_origin_x(const gui_wl *w);
float gui_wl_origin_y(const gui_wl *w);
/* What the system covers under the window, in pixels: painted, but nothing to touch goes there. */
float gui_wl_below(const gui_wl *w);
/* Ends a fling that has nowhere left to go. */
void gui_wl_stop_scroll(gui_wl *w);
/* Counts surfaces: a renderer made for an earlier one must be replaced. */
uint32_t gui_wl_generation(const gui_wl *w);
/* 1 once after the app returns from the background, when its connections are likely dead. */
int gui_wl_take_resumed(gui_wl *w);
/* Elapsed suspend-inclusive background duration (ms) for the most recent resume, once; 0 if none. */
uint64_t gui_wl_take_bg_ms(gui_wl *w);
/* 1 once after the OS reports a meaningful network route or interface change (Wi-Fi/cellular/VPN). */
int gui_wl_take_net_changed(gui_wl *w);
/* A link the system opened the app with, once; the length, or 0. */
size_t gui_wl_take_link(gui_wl *w, char *out, size_t cap);
int gui_wl_open_url(gui_wl *w, const char *url);
/* Native voice dictation: start listening, stop to finish, cancel, and poll state.
 * gui_wl_dictate_poll returns 0 (idle), 1 (listening), 2 (transcribing), 3 (done: text in out),
 * or -1 (error: message in out). Done and error reset the state to idle once read. */
int gui_wl_dictate_start(gui_wl *w);
void gui_wl_dictate_stop(gui_wl *w);
void gui_wl_dictate_cancel(gui_wl *w);
int gui_wl_dictate_poll(gui_wl *w, char *out, size_t cap);
/* Push notification token: returns provider (1 = APNs, 2 = FCM, 0 = none) and writes UTF-8 token. */
int gui_wl_push_token(gui_wl *w, char *out, size_t cap);
/* Hardware-backed secret storage (iOS Keychain / Android Keystore AES-256-GCM, excluded from backup).
 * gui_wl_secret_get returns >= 0 (byte length) if found, -1 if genuinely absent, or -2 if the
 * hardware store is temporarily unavailable, invalidated, or returned an error. */
int gui_wl_secret_set(gui_wl *w, const char *key, const uint8_t *data, size_t len);
int gui_wl_secret_get(gui_wl *w, const char *key, uint8_t *out, size_t cap);
int gui_wl_secret_del(gui_wl *w, const char *key);
#endif

#if defined(_WIN32)
/* Desktop notification (none when title is empty) and system chime. */
void gui_wl_alert(gui_wl *w, const char *title, const char *body, int sound);
#endif

/* Hot-reload helpers: fingerprint the running executable on disk and execv() into it. */
uint64_t gui_wl_exe_stamp(void);
void gui_wl_reexec(const char *restore_path);

#ifdef __cplusplus
}
#endif

#endif /* GRAIL_WL_H */
