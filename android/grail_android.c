/* grail_android.c - the grail_wl.h platform layer on an Android NativeActivity.
 *
 * android_main runs on the activity's native thread and calls the application's
 * app_main_v1. A tap arrives as a left-button press and release; a drag past the slop
 * arrives as finger scrolling, so the desktop's views scroll without touch code of their own. */
#include "grail_wl.h"

#include <android/configuration.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android_native_app_glue.h>
#include <jni.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define SLOP_DP 8.0f
#define QUEUE 128u

struct gui_wl {
    struct android_app *app;
    ANativeWindow *window;
    float scale;
    float x, y;                 /* the last touch, logical */
    float down_x, down_y;
    int pressed, scrolling, focused, closed, text_input;
    uint64_t moved_ns;          /* fling: the last drag sample and its velocity, dp/s */
    float velocity;
    gui_wl_event queue[QUEUE];
    uint32_t head, count;
    char last_text[512];
    float inset[4];             /* left, top, right, bottom, in pixels */
    uint32_t generation;        /* counts surfaces: see gui_wl_surface */
    int resumed;
    uint64_t taken_ns;          /* when an event was last handed out */
};

extern int32_t app_main_v1(void);
static gui_wl g_window;

uint64_t gui_wl_ticks_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static gui_wl_event *push(gui_wl *w, uint32_t kind)
{
    gui_wl_event *e;
    if (w->count == QUEUE) { /* drop the oldest */
        w->head = (w->head + 1u) % QUEUE;
        --w->count;
    }
    e = &w->queue[(w->head + w->count++) % QUEUE];
    memset(e, 0, sizeof(*e));
    e->kind = kind;
    e->timestamp_ns = gui_wl_ticks_ns();
    e->x = w->x;
    e->y = w->y;
    return e;
}

static void button(gui_wl *w, int down)
{
    gui_wl_event *e = push(w, GUI_WL_POINTER_BUTTON);
    e->code = 1u | (1u << 16);
    e->flags = down ? 1u : 0u;
}

static void scroll(gui_wl *w, float dy, int stop)
{
    gui_wl_event *e = push(w, GUI_WL_POINTER_SCROLL);
    e->x = 0.0f;
    e->y = dy;
    e->flags = (1u << 2) | (stop ? 1u << 3 : 0u);
}

static JNIEnv *env_of(gui_wl *w)
{
    JNIEnv *env = NULL;
    JavaVM *vm = w->app->activity->vm;
    if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK)
        (*vm)->AttachCurrentThread(vm, &env, NULL);
    return env;
}

/* A failed Java call leaves an exception that would abort the next one. */
static int threw(JNIEnv *env)
{
    if (!(*env)->ExceptionCheck(env)) return 0;
    (*env)->ExceptionClear(env);
    return 1;
}

static jobject decor_view(JNIEnv *env, jobject activity)
{
    jclass ac = (*env)->GetObjectClass(env, activity);
    jobject win = (*env)->CallObjectMethod(env, activity,
        (*env)->GetMethodID(env, ac, "getWindow", "()Landroid/view/Window;"));
    jclass wc = (*env)->GetObjectClass(env, win);
    return (*env)->CallObjectMethod(env, win,
        (*env)->GetMethodID(env, wc, "getDecorView", "()Landroid/view/View;"));
}

static uint32_t unicode_of(gui_wl *w, const AInputEvent *in)
{
    JNIEnv *env = env_of(w);
    jclass kc;
    jobject key;
    jint ch;
    if ((*env)->PushLocalFrame(env, 8) != 0) return 0;
    kc = (*env)->FindClass(env, "android/view/KeyEvent");
    key = (*env)->NewObject(env, kc, (*env)->GetMethodID(env, kc, "<init>", "(II)V"),
                            (jint)AKEY_EVENT_ACTION_DOWN, (jint)AKeyEvent_getKeyCode(in));
    ch = (*env)->CallIntMethod(env, key, (*env)->GetMethodID(env, kc, "getUnicodeChar", "(I)I"),
                               (jint)AKeyEvent_getMetaState(in));
    if (threw(env)) ch = 0;
    (*env)->PopLocalFrame(env, NULL);
    return ch > 0 ? (uint32_t)ch : 0u;
}

static void utf8(char out[5], uint32_t c)
{
    memset(out, 0, 5);
    if (c < 0x80u) out[0] = (char)c;
    else if (c < 0x800u) { out[0] = (char)(0xc0u | c >> 6); out[1] = (char)(0x80u | (c & 63u)); }
    else if (c < 0x10000u) { out[0] = (char)(0xe0u | c >> 12); out[1] = (char)(0x80u | (c >> 6 & 63u)); out[2] = (char)(0x80u | (c & 63u)); }
    else { out[0] = (char)(0xf0u | c >> 18); out[1] = (char)(0x80u | (c >> 12 & 63u)); out[2] = (char)(0x80u | (c >> 6 & 63u)); out[3] = (char)(0x80u | (c & 63u)); }
}

/* Android key codes the UI acts on, as USB HID scancodes. */
static uint32_t hid(int32_t key)
{
    switch (key) {
    case AKEYCODE_ENTER: return 40;
    case AKEYCODE_BACK:
    case AKEYCODE_ESCAPE: return 41;
    case AKEYCODE_DEL: return 42;
    case AKEYCODE_TAB: return 43;
    case AKEYCODE_FORWARD_DEL: return 76;
    case AKEYCODE_DPAD_RIGHT: return 79;
    case AKEYCODE_DPAD_LEFT: return 80;
    case AKEYCODE_DPAD_DOWN: return 81;
    case AKEYCODE_DPAD_UP: return 82;
    default: return 0;
    }
}

static int32_t on_input(struct android_app *app, AInputEvent *in)
{
    gui_wl *w = app->userData;
    if (AInputEvent_getType(in) == AINPUT_EVENT_TYPE_KEY) {
        int down = AKeyEvent_getAction(in) == AKEY_EVENT_ACTION_DOWN;
        uint32_t code = hid(AKeyEvent_getKeyCode(in));
        if (code) {
            gui_wl_event *e = push(w, GUI_WL_KEY);
            e->code = code;
            e->flags = (down ? 1u : 0u) | (AKeyEvent_getRepeatCount(in) > 0 ? 2u : 0u);
            return 1;
        }
        if (down) {
            uint32_t ch = unicode_of(w, in);
            if (ch >= 32u) {
                utf8(push(w, GUI_WL_TEXT)->text, ch);
                return 1;
            }
        }
        return 0;
    }
    if (AInputEvent_getType(in) != AINPUT_EVENT_TYPE_MOTION) return 0;
    {
        int32_t action = AMotionEvent_getAction(in) & AMOTION_EVENT_ACTION_MASK;
        float x = (AMotionEvent_getX(in, 0) - w->inset[0]) / w->scale;
        float y = (AMotionEvent_getY(in, 0) - w->inset[1]) / w->scale;
        uint64_t at = (uint64_t)AMotionEvent_getEventTime(in);
        int up = action == AMOTION_EVENT_ACTION_UP;
        if (action == AMOTION_EVENT_ACTION_DOWN) {
            w->x = w->down_x = x;
            w->y = w->down_y = y;
            w->pressed = 1;
            w->scrolling = 0;
            w->velocity = 0.0f;
            w->moved_ns = at;
            push(w, GUI_WL_POINTER_MOVE);
        } else if ((action == AMOTION_EVENT_ACTION_MOVE || up) && w->pressed) {
            /* Android merges moves while the app draws, so the release can carry travel too. */
            float dy = w->y - y;
            if (w->scrolling || hypotf(x - w->down_x, y - w->down_y) >= SLOP_DP) {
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
            if (up) {
                w->pressed = 0;
                if (!w->scrolling) {
                    button(w, 1);
                    button(w, 0);
                } else if (at - w->moved_ns > 80000000ull || fabsf(w->velocity) < 40.0f) {
                    w->velocity = 0.0f; /* the finger rested before it lifted */
                    scroll(w, 0.0f, 1);
                }
                w->moved_ns = gui_wl_ticks_ns();
            }
        } else if (action == AMOTION_EVENT_ACTION_CANCEL) {
            w->pressed = 0;
            w->velocity = 0.0f;
        }
    }
    return 1;
}

static void on_command(struct android_app *app, int32_t command)
{
    gui_wl *w = app->userData;
    switch (command) {
    case APP_CMD_INIT_WINDOW:
        ++w->generation;
        /* fall through */
    case APP_CMD_WINDOW_RESIZED:
    case APP_CMD_CONFIG_CHANGED:
    case APP_CMD_CONTENT_RECT_CHANGED:
        w->window = app->window;
        push(w, GUI_WL_RESIZE);
        break;
    case APP_CMD_TERM_WINDOW: /* the surface is gone once this returns: see gui_wl_surface */
        w->window = NULL;
        push(w, GUI_WL_RESIZE);
        break;
    case APP_CMD_GAINED_FOCUS:
    case APP_CMD_LOST_FOCUS:
        w->focused = command == APP_CMD_GAINED_FOCUS;
        push(w, GUI_WL_FOCUS)->flags = (uint32_t)w->focused;
        break;
    default: break;
    }
}

/* Pixels the status bar, cutout, navigation bar and on-screen keyboard cover: left, top, right,
 * bottom. */
static void read_insets(gui_wl *w, float out[4])
{
    JNIEnv *env = env_of(w);
    memset(out, 0, 4 * sizeof(float));
    if (w->app->activity->sdkVersion < 30 || (*env)->PushLocalFrame(env, 16) != 0) return;
    {
        jobject view = decor_view(env, w->app->activity->clazz), insets, box;
        jclass vc = (*env)->GetObjectClass(env, view), type, ic, bc;
        insets = (*env)->CallObjectMethod(env, view,
            (*env)->GetMethodID(env, vc, "getRootWindowInsets", "()Landroid/view/WindowInsets;"));
        if (!threw(env) && insets) {
            static const char *const names[4] = { "left", "top", "right", "bottom" };
            jint mask;
            type = (*env)->FindClass(env, "android/view/WindowInsets$Type");
            mask = (*env)->CallStaticIntMethod(env, type, (*env)->GetStaticMethodID(env, type, "systemBars", "()I")) |
                   (*env)->CallStaticIntMethod(env, type, (*env)->GetStaticMethodID(env, type, "displayCutout", "()I")) |
                   (*env)->CallStaticIntMethod(env, type, (*env)->GetStaticMethodID(env, type, "ime", "()I"));
            ic = (*env)->GetObjectClass(env, insets);
            box = (*env)->CallObjectMethod(env, insets,
                (*env)->GetMethodID(env, ic, "getInsets", "(I)Landroid/graphics/Insets;"), mask);
            if (!threw(env) && box) {
                bc = (*env)->GetObjectClass(env, box);
                for (int i = 0; i < 4; ++i)
                    out[i] = (float)(*env)->GetIntField(env, box, (*env)->GetFieldID(env, bc, names[i], "I"));
            }
        }
    }
    (*env)->PopLocalFrame(env, NULL);
}

/* The UI's window is what the system leaves free, so the keyboard shrinks it like any resize. */
static void follow_insets(gui_wl *w)
{
    float now[4];
    if (!w->window) return;
    read_insets(w, now);
    if (memcmp(now, w->inset, sizeof(now)) == 0) return;
    memcpy(w->inset, now, sizeof(now));
    push(w, GUI_WL_RESIZE);
}

static int pump(gui_wl *w, int timeout_ms)
{
    int events;
    struct android_poll_source *source = NULL;
    int id = ALooper_pollOnce(timeout_ms, NULL, &events, (void **)&source);
    if (id >= 0 && source) source->process(w->app, source);
    if (w->app->destroyRequested && !w->closed) {
        w->closed = 1;
        push(w, GUI_WL_CLOSE);
    }
    return id >= 0;
}

/* A released drag keeps scrolling, slowing by 1/e about every 325 ms. */
static void fling(gui_wl *w)
{
    uint64_t now = gui_wl_ticks_ns();
    float seconds = (float)(now - w->moved_ns) / 1e9f;
    if (w->pressed || w->velocity == 0.0f || seconds < 0.004f) return;
    scroll(w, w->velocity * seconds, 0);
    w->velocity *= expf(-seconds / 0.325f);
    w->moved_ns = now;
    if (fabsf(w->velocity) < 20.0f) {
        w->velocity = 0.0f;
        scroll(w, 0.0f, 1);
    }
}

/* Android sends a key only once the last was taken and drops those it cannot deliver in time, so
 * give the next one a moment to arrive before the caller spends a frame. */
int gui_wl_peek_event(gui_wl *w, gui_wl_event *out)
{
    uint64_t now = gui_wl_ticks_ns(), end = now + 8000000ull;
    if (now - w->taken_ns < 50000000ull)
        for (; !w->count && now < end; now = gui_wl_ticks_ns()) pump(w, 2);
    if (!w->count) return 0;
    *out = w->queue[w->head];
    return 1;
}

int gui_wl_wait_event(gui_wl *w, gui_wl_event *out, int timeout_ms)
{
    uint64_t end = gui_wl_ticks_ns() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 0) * 1000000ull;
    while (pump(w, 0)) {}
    /* Without a surface there is nothing to draw and Android wants the app still. */
    if (!w->window && !w->closed) {
        while (!w->window && !w->closed) pump(w, -1);
        w->resumed = 1;
    }
    follow_insets(w);
    for (;;) {
        uint64_t now;
        int left;
        if (!w->pressed) fling(w);
        if (w->count) {
            *out = w->queue[w->head];
            w->taken_ns = gui_wl_ticks_ns();
            w->head = (w->head + 1u) % QUEUE;
            --w->count;
            if (out->kind == GUI_WL_TEXT) memcpy(w->last_text, out->text, sizeof(w->last_text));
            return 1;
        }
        if (w->closed) return -1;
        now = gui_wl_ticks_ns();
        if (timeout_ms >= 0 && now >= end) return 0;
        left = timeout_ms < 0 ? -1 : (int)((end - now + 999999ull) / 1000000ull);
        if (w->velocity != 0.0f && !w->pressed && (left < 0 || left > 8)) left = 8;
        pump(w, left);
    }
}

int gui_wl_poll_event(gui_wl *w, gui_wl_event *out) { return gui_wl_wait_event(w, out, 0); }

gui_wl *gui_wl_open(const char *title, const char *app_id, uint32_t width, uint32_t height,
                    uint32_t min_width, uint32_t min_height, int transparent, uint32_t initial_bg_rgb)
{
    gui_wl *w = &g_window;
    (void)title; (void)app_id; (void)width; (void)height;
    (void)min_width; (void)min_height; (void)transparent; (void)initial_bg_rgb;
    while (!w->window && !w->app->destroyRequested) pump(w, -1);
    if (w->window) follow_insets(w);
    return w->window ? w : NULL;
}

void gui_wl_close(gui_wl *w) { ANativeActivity_finish(w->app->activity); }
gui_wl *gui_wl_active(void) { return &g_window; }
void *gui_wl_display(const gui_wl *w) { return w->app->activity; }
/* gui_wl_wait_event returns only while there is a surface. A renderer belongs to one: when
 * gui_wl_generation changes, destroy the renderer and create another. */
void *gui_wl_surface(const gui_wl *w) { return w->window; }
uint64_t gui_wl_drm_device(const gui_wl *w) { (void)w; return 0; }
uint32_t gui_wl_pixel_width(const gui_wl *w) { return w->window ? (uint32_t)ANativeWindow_getWidth(w->window) : 0u; }
uint32_t gui_wl_pixel_height(const gui_wl *w) { return w->window ? (uint32_t)ANativeWindow_getHeight(w->window) : 0u; }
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

/* Shows or hides the on-screen keyboard. Its keys arrive as KEY and TEXT events; composing text
 * (GUI_WL_PREEDIT) needs an InputConnection, which a NativeActivity does not offer. */
void gui_wl_set_text_input(gui_wl *w, int enabled, int32_t x, int32_t y, int32_t width, int32_t height)
{
    JNIEnv *env;
    (void)x; (void)y; (void)width; (void)height;
    if (enabled == w->text_input) return;
    w->text_input = enabled;
    env = env_of(w);
    if ((*env)->PushLocalFrame(env, 16) != 0) return;
    {
        jobject activity = w->app->activity->clazz, view = decor_view(env, activity), imm;
        jclass ac = (*env)->GetObjectClass(env, activity), ic, vc = (*env)->GetObjectClass(env, view);
        imm = (*env)->CallObjectMethod(env, activity,
            (*env)->GetMethodID(env, ac, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;"),
            (*env)->NewStringUTF(env, "input_method"));
        ic = (*env)->GetObjectClass(env, imm);
        if (enabled) {
            (*env)->CallBooleanMethod(env, imm,
                (*env)->GetMethodID(env, ic, "showSoftInput", "(Landroid/view/View;I)Z"), view, (jint)2);
        } else {
            jobject token = (*env)->CallObjectMethod(env, view,
                (*env)->GetMethodID(env, vc, "getWindowToken", "()Landroid/os/IBinder;"));
            (*env)->CallBooleanMethod(env, imm,
                (*env)->GetMethodID(env, ic, "hideSoftInputFromWindow", "(Landroid/os/IBinder;I)Z"), token, (jint)0);
        }
        threw(env);
    }
    (*env)->PopLocalFrame(env, NULL);
}

/* The clipboard's plain text, and what the system asked the app to open (a scanned pairing code). */
static jstring string_of(JNIEnv *env, jobject chars)
{
    jclass c = (*env)->FindClass(env, "java/lang/Object");
    return chars ? (*env)->CallObjectMethod(env, chars, (*env)->GetMethodID(env, c, "toString", "()Ljava/lang/String;")) : NULL;
}

static size_t copy_out(JNIEnv *env, jstring from, char *out, size_t cap)
{
    const char *utf = from ? (*env)->GetStringUTFChars(env, from, NULL) : NULL;
    size_t n = utf ? strlen(utf) : 0;
    if (n >= cap) n = 0; /* never a clipped value */
    if (utf && n) memcpy(out, utf, n);
    if (utf) (*env)->ReleaseStringUTFChars(env, from, utf);
    if (cap) out[n] = 0;
    return n;
}

static jobject service(JNIEnv *env, gui_wl *w, const char *name)
{
    jobject activity = w->app->activity->clazz;
    return (*env)->CallObjectMethod(env, activity,
        (*env)->GetMethodID(env, (*env)->GetObjectClass(env, activity), "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;"),
        (*env)->NewStringUTF(env, name));
}

size_t gui_wl_clipboard_get(gui_wl *w, char *out, size_t cap)
{
    JNIEnv *env = env_of(w);
    size_t n = 0;
    if (cap) out[0] = 0;
    if ((*env)->PushLocalFrame(env, 16) != 0) return 0;
    {
        jobject board = service(env, w, "clipboard"), clip = NULL, item = NULL, text = NULL;
        if (!threw(env) && board)
            clip = (*env)->CallObjectMethod(env, board, (*env)->GetMethodID(env, (*env)->GetObjectClass(env, board),
                "getPrimaryClip", "()Landroid/content/ClipData;"));
        if (!threw(env) && clip)
            item = (*env)->CallObjectMethod(env, clip, (*env)->GetMethodID(env, (*env)->GetObjectClass(env, clip),
                "getItemAt", "(I)Landroid/content/ClipData$Item;"), (jint)0);
        if (!threw(env) && item)
            text = (*env)->CallObjectMethod(env, item, (*env)->GetMethodID(env, (*env)->GetObjectClass(env, item),
                "getText", "()Ljava/lang/CharSequence;"));
        if (!threw(env) && text) n = copy_out(env, string_of(env, text), out, cap);
        threw(env);
    }
    (*env)->PopLocalFrame(env, NULL);
    return n;
}

int gui_wl_clipboard_set(gui_wl *w, const char *text, size_t len)
{
    JNIEnv *env = env_of(w);
    char *copy = malloc(len + 1);
    int ok = -1;
    if (!copy) return -1;
    memcpy(copy, text, len);
    copy[len] = 0;
    if ((*env)->PushLocalFrame(env, 16) == 0) {
        jobject board = service(env, w, "clipboard"), clip;
        jclass cc = (*env)->FindClass(env, "android/content/ClipData");
        clip = (*env)->CallStaticObjectMethod(env, cc, (*env)->GetStaticMethodID(env, cc, "newPlainText",
            "(Ljava/lang/CharSequence;Ljava/lang/CharSequence;)Landroid/content/ClipData;"),
            (*env)->NewStringUTF(env, "Borg"), (*env)->NewStringUTF(env, copy));
        if (!threw(env) && board && clip) {
            (*env)->CallVoidMethod(env, board, (*env)->GetMethodID(env, (*env)->GetObjectClass(env, board),
                "setPrimaryClip", "(Landroid/content/ClipData;)V"), clip);
            ok = threw(env) ? -1 : 0;
        }
        (*env)->PopLocalFrame(env, NULL);
    }
    free(copy);
    return ok;
}

size_t gui_wl_take_link(gui_wl *w, char *out, size_t cap)
{
    JNIEnv *env = env_of(w);
    size_t n = 0;
    if (cap) out[0] = 0;
    if ((*env)->PushLocalFrame(env, 16) != 0) return 0;
    {
        jobject activity = w->app->activity->clazz;
        jclass ac = (*env)->GetObjectClass(env, activity), ic = (*env)->FindClass(env, "android/content/Intent");
        jobject intent = (*env)->CallObjectMethod(env, activity, (*env)->GetMethodID(env, ac, "getIntent", "()Landroid/content/Intent;"));
        if (!threw(env) && intent) {
            n = copy_out(env, (*env)->CallObjectMethod(env, intent, (*env)->GetMethodID(env, ic, "getDataString", "()Ljava/lang/String;")), out, cap);
            if (n) /* once: a restart must not pair again */
                (*env)->CallVoidMethod(env, activity, (*env)->GetMethodID(env, ac, "setIntent", "(Landroid/content/Intent;)V"),
                    (*env)->NewObject(env, ic, (*env)->GetMethodID(env, ic, "<init>", "()V")));
        }
        threw(env);
    }
    (*env)->PopLocalFrame(env, NULL);
    return n;
}

int gui_wl_open_url(gui_wl *w, const char *url)
{
    JNIEnv *env = env_of(w);
    int ok = -1;
    if ((*env)->PushLocalFrame(env, 16) != 0) return -1;
    {
        jobject activity = w->app->activity->clazz, uri, intent;
        jclass uc = (*env)->FindClass(env, "android/net/Uri"), ic = (*env)->FindClass(env, "android/content/Intent");
        uri = (*env)->CallStaticObjectMethod(env, uc, (*env)->GetStaticMethodID(env, uc, "parse", "(Ljava/lang/String;)Landroid/net/Uri;"),
            (*env)->NewStringUTF(env, url));
        intent = (*env)->NewObject(env, ic, (*env)->GetMethodID(env, ic, "<init>", "(Ljava/lang/String;Landroid/net/Uri;)V"),
            (*env)->NewStringUTF(env, "android.intent.action.VIEW"), uri);
        if (!threw(env)) {
            (*env)->CallVoidMethod(env, activity, (*env)->GetMethodID(env, (*env)->GetObjectClass(env, activity),
                "startActivity", "(Landroid/content/Intent;)V"), intent);
            ok = threw(env) ? -1 : 0;
        }
    }
    (*env)->PopLocalFrame(env, NULL);
    return ok;
}

/* Not offered yet: the callers treat these as no image and no picker. */
int gui_wl_clipboard_has_image(const gui_wl *w) { (void)w; return 0; }
size_t gui_wl_clipboard_get_image(gui_wl *w, uint8_t *out, size_t cap, int *jpeg) { (void)w; (void)out; (void)cap; (void)jpeg; return 0; }
int gui_wl_open_file_dialog(gui_wl *w) { (void)w; return -1; }
int gui_wl_poll_file_dialog(gui_wl *w, char *out, size_t cap) { (void)w; (void)out; (void)cap; return 1; }
uint64_t gui_wl_exe_stamp(void) { return 0; }
void gui_wl_reexec(const char *path) { (void)path; }

/* stderr goes to the log, where a renderer error or a Grail failure can be read. */
static void *log_stderr(void *arg)
{
    char line[512];
    FILE *in = fdopen((int)(intptr_t)arg, "r");
    while (in && fgets(line, sizeof(line), in)) __android_log_write(ANDROID_LOG_INFO, "grail", line);
    return NULL;
}

void android_main(struct android_app *app)
{
    int ends[2];
    pthread_t thread;
    if (pipe(ends) == 0) {
        dup2(ends[1], STDERR_FILENO);
        setvbuf(stderr, NULL, _IOLBF, 0);
        if (pthread_create(&thread, NULL, log_stderr, (void *)(intptr_t)ends[0]) == 0) pthread_detach(thread);
    }
    memset(&g_window, 0, sizeof(g_window));
    g_window.app = app;
    g_window.scale = (float)AConfiguration_getDensity(app->config) / 160.0f;
    if (!(g_window.scale > 0.0f)) g_window.scale = 1.0f;
    app->userData = &g_window;
    app->onAppCmd = on_command;
    app->onInputEvent = on_input;
    setenv("HOME", app->activity->internalDataPath, 1);
    setenv("XDG_CONFIG_HOME", app->activity->internalDataPath, 1);
    setenv("XDG_DATA_HOME", app->activity->internalDataPath, 1);
    setenv("XDG_RUNTIME_DIR", app->activity->internalDataPath, 1);
    app_main_v1();
    ANativeActivity_finish(app->activity);
    while (!app->destroyRequested) pump(&g_window, -1);
}
