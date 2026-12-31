/* grail_phone.c - see grail_phone.h. */
#include "grail_phone.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#ifdef GRAIL_IOS
#include <mach/mach_time.h>
#endif

#define SLOP 8.0f
#define FLING_RATE 2.3582f /* ln 0.78 / ln 0.9, from Android\'s OverScroller */

struct gui_wl phone_window;
static pthread_mutex_t queue_lock = PTHREAD_MUTEX_INITIALIZER;

uint64_t gui_wl_ticks_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

uint64_t phone_boottime_ms(void)
{
#ifdef GRAIL_IOS
    static mach_timebase_info_data_t tb;
    if (tb.denom == 0) mach_timebase_info(&tb);
    uint64_t ticks = mach_continuous_time();
    if (tb.denom == 0) return 0ull;
    return (uint64_t)(((__uint128_t)ticks * tb.numer) / ((__uint128_t)tb.denom * 1000000ull));
#elif defined(CLOCK_BOOTTIME)
    struct timespec t;
    if (clock_gettime(CLOCK_BOOTTIME, &t) == 0)
        return (uint64_t)t.tv_sec * 1000ull + (uint64_t)t.tv_nsec / 1000000ull;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000ull + (uint64_t)t.tv_nsec / 1000000ull;
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000ull + (uint64_t)t.tv_nsec / 1000000ull;
#endif
}

void phone_event(gui_wl *w, uint32_t kind, uint32_t code, uint32_t flags, float x, float y, const char *text)
{
    gui_wl_event *e = NULL;
    pthread_mutex_lock(&queue_lock);
    /* What moved while the UI drew is one movement: a frame for each would fall behind the finger. */
    if ((kind == GUI_WL_POINTER_SCROLL || kind == GUI_WL_PINCH) && w->count) {
        gui_wl_event *last = &w->queue[(w->head + w->count - 1u) % PHONE_QUEUE];
        if (last->kind == kind && last->flags == flags && !(flags & PHONE_ONCE)) e = last;
    }
    if (e && kind == GUI_WL_POINTER_SCROLL) {
        e->x += x;
        e->y += y;
    } else if (e) {
        float was, by;
        memcpy(&was, &e->code, sizeof(was));
        memcpy(&by, &code, sizeof(by));
        was *= by;
        memcpy(&e->code, &was, sizeof(was));
        e->x = x;
        e->y = y;
    } else {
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
        if (text) snprintf(e->text, sizeof(e->text), "%s", text);
    }
    e->timestamp_ns = gui_wl_ticks_ns();
    pthread_mutex_unlock(&queue_lock);
    phone_wake(w);
}

static int take(gui_wl *w, gui_wl_event *out, int remove)
{
    int had;
    pthread_mutex_lock(&queue_lock);
    had = w->count > 0;
    if (had) {
        *out = w->queue[w->head];
        if (remove) {
            w->head = (w->head + 1u) % PHONE_QUEUE;
            --w->count;
        }
    }
    pthread_mutex_unlock(&queue_lock);
    return had;
}

/* Finger scrolling, in logical pixels: PHONE_DRAG while the finger is down, PHONE_END once it is over. */
static void scroll(gui_wl *w, float dx, float dy, uint32_t phase)
{
    phone_event(w, GUI_WL_POINTER_SCROLL, 0, (1u << 2) | phase, dx, dy, NULL);
}

static void sample(gui_wl *w, float x, float y, uint64_t at)
{
    uint32_t i = w->samples++ % PHONE_SAMPLES;
    w->sample[i].x = x;
    w->sample[i].y = y;
    w->sample[i].at = at;
}

/* The speed at the end of a drag: the line through its last moments, as the systems fit one. */
static void release_speed(const gui_wl *w, uint64_t now, float *vx, float *vy)
{
    uint32_t n = w->samples < PHONE_SAMPLES ? w->samples : PHONE_SAMPLES, i, used = 0;
    double t = 0, x = 0, y = 0, tt = 0, tx = 0, ty = 0, d;
    uint64_t newest = 0;
    *vx = *vy = 0.0f;
    for (i = 0; i < n; ++i)
        if (w->sample[i].at > newest) newest = w->sample[i].at;
    if (now > newest + 40000000ull) return; /* it rested before it lifted */
    for (i = 0; i < n; ++i) {
        double s;
        if (w->sample[i].at + 80000000ull < newest) continue;
        s = -(double)(newest - w->sample[i].at) / 1e9;
        t += s; x += w->sample[i].x; y += w->sample[i].y;
        tt += s * s; tx += s * w->sample[i].x; ty += s * w->sample[i].y;
        ++used;
    }
    d = used * tt - t * t;
    if (used < 2 || d < 1e-9) return;
    *vx = (float)-((used * tx - t * x) / d);
    *vy = (float)-((used * ty - t * y) / d);
}

#define PHONE_LONG_PRESS_NS 380000000ull
#define PHONE_MULTI_TAP_NS  350000000ull
#define PHONE_MULTI_TAP_PX  28.0f

static void check_long_press(gui_wl *w)
{
    if (!w->pressed || w->scrolling || w->selecting || w->caught) return;
    if (gui_wl_ticks_ns() - w->down_ns < PHONE_LONG_PRESS_NS) return;
    w->selecting = 1;
    w->tap_count = 0;
    /* Long-press starts word selection and stays pressed so finger drag extends it. */
    phone_event(w, GUI_WL_POINTER_BUTTON, 1u | (2u << 16), 1u, w->down_x, w->down_y, NULL);
    phone_wake(w);
}

void phone_down(gui_wl *w, float x, float y, uint64_t at)
{
    w->x = w->down_x = x;
    w->y = w->down_y = y;
    w->pressed = 1;
    w->scrolling = 0;
    w->selecting = 0;
    w->down_ns = gui_wl_ticks_ns();
    w->caught = w->fling_s > 0.0f; /* a touch that stops a fling is no tap */
    w->fling_s = 0.0f;
    w->samples = 0;
    sample(w, x, y, at);
    phone_event(w, GUI_WL_POINTER_MOVE, 0, 0, x, y, NULL);
    phone_wake(w);
}

void phone_history(gui_wl *w, float x, float y, uint64_t at)
{
    if (w->pressed) sample(w, x, y, at);
}

/* The system merges moves while the UI draws, so the release can carry travel too. */
void phone_move(gui_wl *w, float x, float y, uint64_t at, int up)
{
    float far = hypotf(x - w->down_x, y - w->down_y);
    if (!w->pressed) return;
    if (!w->selecting && !w->scrolling && far < SLOP) check_long_press(w);
    if (w->selecting) {
        w->x = x;
        w->y = y;
        phone_event(w, GUI_WL_POINTER_MOVE, 1u, 0u, x, y, NULL);
        if (up) {
            w->pressed = 0;
            w->selecting = 0;
            phone_event(w, GUI_WL_POINTER_BUTTON, 1u | (1u << 16), 0u, x, y, NULL);
        }
        phone_wake(w);
        return;
    }
    if (!up || x != w->x || y != w->y) sample(w, x, y, at);
    if (!w->scrolling && far >= SLOP) {
        /* The slack is not made up for: that would be a jump. */
        w->scrolling = 1;
        w->tap_count = 0;
        w->x = w->down_x + (x - w->down_x) * SLOP / far;
        w->y = w->down_y + (y - w->down_y) * SLOP / far;
    }
    if (w->scrolling) {
        float dx = w->x - x, dy = w->y - y;
        w->x = x;
        w->y = y;
        if (dx != 0.0f || dy != 0.0f) scroll(w, dx, dy, PHONE_DRAG);
    }
    if (!up) return;
    w->pressed = 0;
    if (w->scrolling) {
        float vx, vy, speed;
        release_speed(w, at, &vx, &vy);
        /* A mostly vertical flick is a vertical one. */
        if (fabsf(vy) > 2.0f * fabsf(vx)) vx = 0.0f;
        speed = hypotf(vx, vy);
        if (speed > 8000.0f) { vx *= 8000.0f / speed; vy *= 8000.0f / speed; speed = 8000.0f; }
        if (speed < 50.0f) {
            scroll(w, 0.0f, 0.0f, PHONE_END);
        } else {
#if defined(__APPLE__)
            w->fling_s = 0.4995f * logf(speed / 10.0f); /* until it is down to 10 px/s */
            if (w->fling_s < 0.05f) w->fling_s = 0.05f;
            w->fling_x = vx * 0.4995f;
            w->fling_y = vy * 0.4995f;
#else
            w->fling_s = FLING_RATE * 0.35f * powf(speed / 2223.9f, 1.0f / (FLING_RATE - 1.0f));
            w->fling_x = vx * w->fling_s / FLING_RATE;
            w->fling_y = vy * w->fling_s / FLING_RATE;
#endif
            w->fling_done = 0.0f;
            w->fling_ns = gui_wl_ticks_ns();
        }
    } else if (w->caught) {
        w->tap_count = 0;
        scroll(w, 0.0f, 0.0f, PHONE_END);
    } else {
        uint64_t now = gui_wl_ticks_ns();
        if (w->tap_count > 0 && now - w->last_tap_ns <= PHONE_MULTI_TAP_NS
            && hypotf(w->x - w->last_tap_x, w->y - w->last_tap_y) <= PHONE_MULTI_TAP_PX) {
            w->tap_count = w->tap_count < 3u ? w->tap_count + 1u : 1u;
        } else {
            w->tap_count = 1u;
        }
        w->last_tap_ns = now;
        w->last_tap_x = w->x;
        w->last_tap_y = w->y;
        uint32_t btn = 1u | (w->tap_count << 16);
        phone_event(w, GUI_WL_POINTER_BUTTON, btn, 1u, w->x, w->y, NULL);
        phone_event(w, GUI_WL_POINTER_BUTTON, btn, 0u, w->x, w->y, NULL);
    }
    phone_wake(w);
}

void phone_cancel(gui_wl *w)
{
    if (w->pressed && w->selecting) {
        phone_event(w, GUI_WL_POINTER_BUTTON, 1u | (1u << 16), 0u, w->x, w->y, NULL);
    } else if (w->pressed && w->scrolling) {
        scroll(w, 0.0f, 0.0f, PHONE_END | PHONE_CANCEL);
    }
    w->pressed = 0;
    w->scrolling = 0;
    w->selecting = 0;
    w->fling_s = 0.0f;
}

/* Two fingers: the point between them and how far apart they are. `phase` 0 puts the second one
 * down, 1 moves, 2 lifts either. What one finger was doing ends. */
void phone_pinch(gui_wl *w, float x, float y, float apart, int phase)
{
    float by = 1.0f;
    uint32_t code;
    if (phase == 0) phone_cancel(w);
    else if (w->apart <= 0.0f) return;
    if (phase == 1 && apart > 1.0f) by = apart / w->apart;
    memcpy(&code, &by, sizeof(code));
    phone_event(w, GUI_WL_PINCH, code, phase == 0 ? PHONE_ONCE | 1u : phase == 2 ? PHONE_ONCE | 2u : 0u, x, y, NULL);
    w->apart = phase == 2 ? 0.0f : apart > 1.0f ? apart : 1.0f;
}

void gui_wl_stop_scroll(gui_wl *w) { w->fling_s = 0.0f; }

/* A released drag goes on along its system's own curve. */
static void fling(gui_wl *w)
{
    uint64_t now;
    float t, at;
    if (w->pressed || w->fling_s <= 0.0f) return;
    now = gui_wl_ticks_ns();
    if (w->fling_step_ns != 0 && now >= w->fling_step_ns && (now - w->fling_step_ns) < 7000000ull) return;
    t = (float)(now - w->fling_ns) / 1e9f;
    if (t < 0.002f) return;
    w->fling_step_ns = now;
#if defined(__APPLE__)
    at = 1.0f - expf(-(t < w->fling_s ? t : w->fling_s) / 0.4995f);
#else
    at = t < w->fling_s ? 1.0f - powf(1.0f - t / w->fling_s, FLING_RATE) : 1.0f;
#endif
    if (at > w->fling_done) scroll(w, w->fling_x * (at - w->fling_done), w->fling_y * (at - w->fling_done), 0u);
    w->fling_done = at;
    if (t >= w->fling_s) {
        w->fling_s = 0.0f;
        w->fling_step_ns = 0;
        scroll(w, 0.0f, 0.0f, PHONE_END);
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

int gui_wl_peek_event(gui_wl *w, gui_wl_event *out)
{
    /* Never pump platform lifecycle commands (e.g. APP_CMD_TERM_WINDOW) during a mid-frame peek;
     * typing events arrive directly into w->queue under queue_lock. */
    return take(w, out, 0);
}

int gui_wl_wait_event(gui_wl *w, gui_wl_event *out, int timeout_ms)
{
    uint64_t end = gui_wl_ticks_ns() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 0) * 1000000ull;
    phone_pump(w, 0);
    /* Without a surface there is nothing to draw, and the system wants the app still. */
    if (!w->surface && !w->closed) {
        uint64_t bg0 = phone_boottime_ms();
        while (!w->surface && !w->closed) phone_pump(w, -1);
        uint64_t bg1 = phone_boottime_ms();
        phone_resumed_ms(w, bg1 >= bg0 ? (bg1 - bg0) : 0ull);
    }
    for (;;) {
        uint64_t now;
        int left;
        fling(w);
        check_long_press(w);
        if (take(w, out, 1)) {
            if (out->kind == GUI_WL_TEXT || out->kind == GUI_WL_KEY) w->taken_ns = gui_wl_ticks_ns();
            if (out->kind == GUI_WL_TEXT) memcpy(w->last_text, out->text, sizeof(w->last_text));
            return 1;
        }
        if (w->closed) return -1;
        if (__atomic_load_n(&w->resumed, __ATOMIC_ACQUIRE) || __atomic_load_n(&w->net_changed, __ATOMIC_ACQUIRE))
            return 0;
        now = gui_wl_ticks_ns();
        if (timeout_ms >= 0 && now >= end) return 0;
        left = timeout_ms < 0 ? -1 : (int)((end - now + 999999ull) / 1000000ull);
        if (w->fling_s > 0.0f && !w->pressed && (left < 0 || left > 8)) left = 8;
        if (w->pressed && !w->scrolling && !w->selecting && !w->caught) {
            uint64_t elapsed = now >= w->down_ns ? (now - w->down_ns) : 0ull;
            int wait_lp = elapsed >= PHONE_LONG_PRESS_NS
                ? 1
                : (int)((PHONE_LONG_PRESS_NS - elapsed + 999999ull) / 1000000ull);
            if (wait_lp < 1) wait_lp = 1;
            if (left < 0 || left > wait_lp) left = wait_lp;
        }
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
uint32_t gui_wl_logical_width(const gui_wl *w) {
    float avail = ((float)gui_wl_pixel_width(w) - w->inset[0] - w->inset[2]) / (w->scale > 0.0f ? w->scale : 1.0f);
    return avail >= 1.0f ? (uint32_t)avail : 1u;
}
uint32_t gui_wl_logical_height(const gui_wl *w) {
    float avail = ((float)gui_wl_pixel_height(w) - w->inset[1] - w->inset[3]) / (w->scale > 0.0f ? w->scale : 1.0f);
    return avail >= 1.0f ? (uint32_t)avail : 1u;
}
float gui_wl_origin_x(const gui_wl *w) { return w->inset[0]; }
float gui_wl_origin_y(const gui_wl *w) { return w->inset[1]; }
float gui_wl_below(const gui_wl *w) { return w->inset[3]; }
uint32_t gui_wl_generation(const gui_wl *w) { return w->generation; }
void phone_resumed_ms(gui_wl *w, uint64_t bg_ms)
{
    if (bg_ms > 0) {
        uint64_t cur = __atomic_load_n(&w->bg_ms, __ATOMIC_RELAXED);
        while (bg_ms > cur && !__atomic_compare_exchange_n(
                &w->bg_ms, &cur, bg_ms, 1, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {}
    }
    __atomic_store_n(&w->resumed, 1, __ATOMIC_RELEASE);
    phone_wake(w);
}
void phone_resumed(gui_wl *w) { phone_resumed_ms(w, 0ull); }
void phone_net_changed(gui_wl *w) { __atomic_store_n(&w->net_changed, 1, __ATOMIC_RELEASE); phone_wake(w); }
int gui_wl_take_resumed(gui_wl *w) { return __atomic_exchange_n(&w->resumed, 0, __ATOMIC_ACQ_REL); }
uint64_t gui_wl_take_bg_ms(gui_wl *w) { return __atomic_exchange_n(&w->bg_ms, 0ull, __ATOMIC_ACQ_REL); }
int gui_wl_take_net_changed(gui_wl *w) { return __atomic_exchange_n(&w->net_changed, 0, __ATOMIC_ACQ_REL); }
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
int gui_wl_clipboard_set_image(gui_wl *w, const uint8_t *img, size_t img_len,
                               const char *utf8, size_t utf8_len)
{
    (void)img; (void)img_len;
    if (utf8 && utf8_len > 0)
        return gui_wl_clipboard_set(w, utf8, utf8_len);
    return -1;
}

/* The system's file/photo picker (newline-separated paths). `picked` is 0 while open, 1 if cancelled, or length + 1. */
static char picked_path[16384];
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

/* Native phone voice dictation state.
 * dict_state: 0 = idle, 1 = listening, 2 = transcribing, 3 = done (text), -1 = error (message). */
static char dict_buf[8192];
static int dict_state = 0;

static void copy_dict_buf(const char *src)
{
    size_t n = src ? strlen(src) : 0;
    if (n >= sizeof(dict_buf)) {
        n = sizeof(dict_buf) - 1;
        while (n > 0 && ((unsigned char)src[n] & 0xc0u) == 0x80u) n--;
    }
    if (n) memcpy(dict_buf, src, n);
    dict_buf[n] = 0;
}

int gui_wl_dictate_start(gui_wl *w)
{
    pthread_mutex_lock(&queue_lock);
    dict_state = 1;
    dict_buf[0] = 0;
    pthread_mutex_unlock(&queue_lock);
    phone_dictate_start(w);
    return 0;
}

void gui_wl_dictate_stop(gui_wl *w)
{
    pthread_mutex_lock(&queue_lock);
    if (dict_state == 1) dict_state = 2;
    pthread_mutex_unlock(&queue_lock);
    phone_dictate_stop(w);
}

void gui_wl_dictate_cancel(gui_wl *w)
{
    pthread_mutex_lock(&queue_lock);
    dict_state = 0;
    dict_buf[0] = 0;
    pthread_mutex_unlock(&queue_lock);
    phone_dictate_cancel(w);
}

int gui_wl_dictate_poll(gui_wl *w, char *out, size_t cap)
{
    int state;
    (void)w;
    pthread_mutex_lock(&queue_lock);
    state = dict_state;
    if (state == 3 || state == -1) {
        if (out && cap) {
            size_t n = strlen(dict_buf);
            if (n >= cap) {
                n = cap - 1;
                while (n > 0 && ((unsigned char)dict_buf[n] & 0xc0u) == 0x80u) n--;
            }
            if (n) memcpy(out, dict_buf, n);
            out[n] = 0;
        }
        dict_state = 0;
        dict_buf[0] = 0;
    } else if (out && cap) {
        out[0] = 0;
    }
    pthread_mutex_unlock(&queue_lock);
    return state;
}

void phone_dictate_state(gui_wl *w, int state)
{
    pthread_mutex_lock(&queue_lock);
    if (state >= 0 && state <= 2) dict_state = state;
    pthread_mutex_unlock(&queue_lock);
    phone_event(w, GUI_WL_RESIZE, 0, 0, 0.0f, 0.0f, NULL);
}

void phone_dictate_done(gui_wl *w, const char *text, const char *err)
{
    pthread_mutex_lock(&queue_lock);
    if (text && text[0]) {
        copy_dict_buf(text);
        dict_state = 3;
    } else {
        copy_dict_buf((err && err[0]) ? err : "No speech detected");
        dict_state = -1;
    }
    pthread_mutex_unlock(&queue_lock);
    phone_event(w, GUI_WL_RESIZE, 0, 0, 0.0f, 0.0f, NULL);
}

static int push_provider;
static char push_token_buf[512];

void phone_push_token(gui_wl *w, int provider, const char *token)
{
    size_t n;
    if (!token || !token[0]) return;
    n = strlen(token);
    if (n >= sizeof(push_token_buf)) return;
    pthread_mutex_lock(&queue_lock);
    push_provider = provider;
    memcpy(push_token_buf, token, n + 1);
    pthread_mutex_unlock(&queue_lock);
    phone_event(w, GUI_WL_RESIZE, 0, 0, 0.0f, 0.0f, NULL);
}

int gui_wl_push_token(gui_wl *w, char *out, size_t cap)
{
    int p;
    (void)w;
    pthread_mutex_lock(&queue_lock);
    p = push_provider;
    if (p > 0 && push_token_buf[0] && out && cap) {
        size_t n = strlen(push_token_buf);
        if (n < cap) {
            memcpy(out, push_token_buf, n + 1);
        } else {
            out[0] = 0;
            p = 0;
        }
    } else if (out && cap) {
        out[0] = 0;
    }
    pthread_mutex_unlock(&queue_lock);
    return p;
}

uint64_t gui_wl_exe_stamp(void) { return 0; }
void gui_wl_reexec(const char *path) { (void)path; }
