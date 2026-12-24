/* grail_phone.c - see grail_phone.h. */
#include "grail_phone.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define SLOP 8.0f

struct gui_wl phone_window;
static pthread_mutex_t queue_lock = PTHREAD_MUTEX_INITIALIZER;

uint64_t gui_wl_ticks_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

void phone_event(gui_wl *w, uint32_t kind, uint32_t code, uint32_t flags, float x, float y, const char *text)
{
    gui_wl_event *e;
    pthread_mutex_lock(&queue_lock);
    if (w->count == PHONE_QUEUE) { /* drop the oldest */
        w->head = (w->head + 1u) % PHONE_QUEUE;
        --w->count;
    }
    e = &w->queue[(w->head + w->count++) % PHONE_QUEUE];
    memset(e, 0, sizeof(*e));
    e->kind = kind;
    e->code = code;
    e->flags = flags;
    e->x = x;
    e->y = y;
    e->timestamp_ns = gui_wl_ticks_ns();
    if (text) snprintf(e->text, sizeof(e->text), "%s", text);
    pthread_mutex_unlock(&queue_lock);
    phone_wake(w);
}

/* Text, and the keys a text field's edits are made of. */
static int typing(const gui_wl_event *e)
{
    return e->kind == GUI_WL_TEXT || (e->kind == GUI_WL_KEY && (e->code == 40 || e->code == 42));
}

/* The next event, or the next one that is not typing while that is held. */
static int take(gui_wl *w, gui_wl_event *out, int remove)
{
    uint32_t at = 0;
    int had;
    pthread_mutex_lock(&queue_lock);
    while (w->held && at < w->count && typing(&w->queue[(w->head + at) % PHONE_QUEUE])) ++at;
    had = at < w->count;
    if (had) {
        *out = w->queue[(w->head + at) % PHONE_QUEUE];
        if (remove) {
            for (; at > 0; --at) w->queue[(w->head + at) % PHONE_QUEUE] = w->queue[(w->head + at - 1) % PHONE_QUEUE];
            w->head = (w->head + 1u) % PHONE_QUEUE;
            --w->count;
        }
    }
    pthread_mutex_unlock(&queue_lock);
    return had;
}

void gui_wl_hold_typing(gui_wl *w, int hold) { w->held = hold; }

static void scroll(gui_wl *w, float dy, int stop)
{
    phone_event(w, GUI_WL_POINTER_SCROLL, 0, (1u << 2) | (stop ? 1u << 3 : 0u), 0.0f, dy, NULL);
}

void phone_down(gui_wl *w, float x, float y, uint64_t at)
{
    w->x = w->down_x = x;
    w->y = w->down_y = y;
    w->pressed = 1;
    w->scrolling = 0;
    w->velocity = 0.0f;
    w->moved_ns = at;
    phone_event(w, GUI_WL_POINTER_MOVE, 0, 0, x, y, NULL);
}

/* The system merges moves while the UI draws, so the release can carry travel too. */
void phone_move(gui_wl *w, float x, float y, uint64_t at, int up)
{
    float dy = w->y - y;
    if (!w->pressed) return;
    if (w->scrolling || hypotf(x - w->down_x, y - w->down_y) >= SLOP) {
        w->scrolling = 1;
        if (dy != 0.0f && at > w->moved_ns) {
            float v = dy * 1e9f / (float)(at - w->moved_ns);
            w->velocity = w->velocity == 0.0f ? v : 0.6f * v + 0.4f * w->velocity;
            w->moved_ns = at;
        }
        w->x = x;
        w->y = y;
        if (dy != 0.0f) scroll(w, dy, 0);
    }
    if (!up) return;
    if (!w->scrolling) {
        phone_event(w, GUI_WL_POINTER_BUTTON, 1u | (1u << 16), 1u, w->x, w->y, NULL);
        phone_event(w, GUI_WL_POINTER_BUTTON, 1u | (1u << 16), 0u, w->x, w->y, NULL);
    } else if (at - w->moved_ns > 80000000ull || fabsf(w->velocity) < 40.0f) {
        w->velocity = 0.0f; /* the finger rested before it lifted */
        scroll(w, 0.0f, 1);
    }
    w->moved_ns = gui_wl_ticks_ns();
    w->pressed = 0;
    phone_wake(w);
}

void phone_cancel(gui_wl *w)
{
    w->pressed = 0;
    w->velocity = 0.0f;
}

/* A released drag keeps scrolling, slowing by 1/e about every 325 ms. */
static void fling(gui_wl *w)
{
    uint64_t now = gui_wl_ticks_ns();
    float seconds = (float)(now - w->moved_ns) / 1e9f;
    if (w->pressed || w->velocity == 0.0f || seconds < 0.004f) return;
    w->moved_ns = now;
    scroll(w, w->velocity * seconds, 0);
    w->velocity *= expf(-seconds / 0.325f);
    if (fabsf(w->velocity) < 20.0f) {
        w->velocity = 0.0f;
        scroll(w, 0.0f, 1);
    }
}

void phone_key(gui_wl *w, uint32_t hid)
{
    phone_event(w, GUI_WL_KEY, hid, 1u, 0.0f, 0.0f, NULL);
    phone_event(w, GUI_WL_KEY, hid, 0u, 0.0f, 0.0f, NULL);
}

void phone_edit(gui_wl *w, int backspaces, const char *utf8)
{
    char piece[500];
    size_t n = strlen(utf8), at = 0;
    for (; backspaces > 0; --backspaces) phone_event(w, GUI_WL_KEY, 42, 1u, 0.0f, 0.0f, NULL);
    while (at < n) { /* in whole characters that fit an event */
        size_t end = n - at < sizeof(piece) ? n : at + sizeof(piece) - 1;
        while (end < n && end > at && ((unsigned char)utf8[end] & 0xc0u) == 0x80u) --end;
        if (end == at) return;
        memcpy(piece, utf8 + at, end - at);
        piece[end - at] = 0;
        phone_event(w, GUI_WL_TEXT, 0, 0, 0.0f, 0.0f, piece);
        at = end;
    }
}

/* A system can send a key only once the last was taken and drop those it cannot deliver in time,
 * so give the next one a moment to arrive before the caller spends a frame. */
int gui_wl_peek_event(gui_wl *w, gui_wl_event *out)
{
    uint64_t now = gui_wl_ticks_ns(), end = now + 8000000ull;
    if (now - w->taken_ns < 50000000ull)
        for (; !take(w, out, 0) && now < end; now = gui_wl_ticks_ns()) phone_pump(w, 2);
    return take(w, out, 0);
}

int gui_wl_wait_event(gui_wl *w, gui_wl_event *out, int timeout_ms)
{
    uint64_t end = gui_wl_ticks_ns() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 0) * 1000000ull;
    phone_pump(w, 0);
    /* Without a surface there is nothing to draw, and the system wants the app still. */
    if (!w->surface && !w->closed) {
        while (!w->surface && !w->closed) phone_pump(w, -1);
        w->resumed = 1;
    }
    for (;;) {
        uint64_t now;
        int left;
        fling(w);
        if (take(w, out, 1)) {
            w->taken_ns = gui_wl_ticks_ns();
            if (out->kind == GUI_WL_TEXT) memcpy(w->last_text, out->text, sizeof(w->last_text));
            return 1;
        }
        if (w->closed) return -1;
        now = gui_wl_ticks_ns();
        if (timeout_ms >= 0 && now >= end) return 0;
        left = timeout_ms < 0 ? -1 : (int)((end - now + 999999ull) / 1000000ull);
        if (w->velocity != 0.0f && !w->pressed && (left < 0 || left > 8)) left = 8;
        phone_pump(w, left);
        if (!w->surface && !w->closed) return gui_wl_wait_event(w, out, timeout_ms);
    }
}

int gui_wl_poll_event(gui_wl *w, gui_wl_event *out) { return gui_wl_wait_event(w, out, 0); }

gui_wl *gui_wl_open(const char *title, const char *app_id, uint32_t width, uint32_t height,
                    uint32_t min_width, uint32_t min_height, int transparent, uint32_t initial_bg_rgb)
{
    gui_wl *w = &phone_window;
    (void)title; (void)app_id; (void)width; (void)height;
    (void)min_width; (void)min_height; (void)transparent; (void)initial_bg_rgb;
    while (!w->surface && !w->closed) phone_pump(w, -1);
    return w->surface ? w : NULL;
}

gui_wl *gui_wl_active(void) { return &phone_window; }
void *gui_wl_surface(const gui_wl *w) { return w->surface; }
uint64_t gui_wl_drm_device(const gui_wl *w) { (void)w; return 0; }
uint32_t gui_wl_logical_width(const gui_wl *w) { return (uint32_t)(((float)gui_wl_pixel_width(w) - w->inset[0] - w->inset[2]) / w->scale); }
uint32_t gui_wl_logical_height(const gui_wl *w) { return (uint32_t)(((float)gui_wl_pixel_height(w) - w->inset[1] - w->inset[3]) / w->scale); }
float gui_wl_origin_x(const gui_wl *w) { return w->inset[0]; }
float gui_wl_origin_y(const gui_wl *w) { return w->inset[1]; }
uint32_t gui_wl_generation(const gui_wl *w) { return w->generation; }
int gui_wl_take_resumed(gui_wl *w) { int was = w->resumed; w->resumed = 0; return was; }
float gui_wl_scale(const gui_wl *w) { return w->scale; }
int gui_wl_focused(const gui_wl *w) { return w->focused; }
float gui_wl_pointer_x(const gui_wl *w) { return w->x; }
float gui_wl_pointer_y(const gui_wl *w) { return w->y; }
const char *gui_wl_last_text(const gui_wl *w) { return w->last_text; }
void gui_wl_set_title(gui_wl *w, const char *title) { (void)w; (void)title; }
void gui_wl_set_transparent(gui_wl *w, int transparent) { (void)w; (void)transparent; }
void gui_wl_set_cursor(gui_wl *w, gui_wl_cursor shape) { (void)w; (void)shape; }

/* Not offered: a paste is text. */
int gui_wl_clipboard_has_image(const gui_wl *w) { (void)w; return 0; }
size_t gui_wl_clipboard_get_image(gui_wl *w, uint8_t *out, size_t cap, int *jpeg) { (void)w; (void)out; (void)cap; (void)jpeg; return 0; }

/* The system's photo picker. `picked` is 0 while it is open, 1 without a photo, or length + 1. */
static char picked_path[1024];
static int picked = 1;

int gui_wl_open_file_dialog(gui_wl *w)
{
    pthread_mutex_lock(&queue_lock);
    picked = 0;
    pthread_mutex_unlock(&queue_lock);
    phone_pick(w);
    return 0;
}

int gui_wl_poll_file_dialog(gui_wl *w, char *out, size_t cap)
{
    int state;
    (void)w;
    pthread_mutex_lock(&queue_lock);
    state = picked;
    if (state > 1 && (size_t)state <= cap) memcpy(out, picked_path, (size_t)state);
    else if (state > 1) state = 1;
    pthread_mutex_unlock(&queue_lock);
    return state;
}

void phone_picked(gui_wl *w, const char *path)
{
    size_t n = path ? strlen(path) : 0;
    pthread_mutex_lock(&queue_lock);
    if (n && n < sizeof(picked_path)) {
        memcpy(picked_path, path, n + 1);
        picked = (int)n + 1;
    } else {
        picked = 1;
    }
    pthread_mutex_unlock(&queue_lock);
    phone_event(w, GUI_WL_RESIZE, 0, 0, 0.0f, 0.0f, NULL); /* so the UI looks */
}

uint64_t gui_wl_exe_stamp(void) { return 0; }
void gui_wl_reexec(const char *path) { (void)path; }
