/* grail_android.c - the grail_wl.h platform layer on an Android NativeActivity (GrailActivity).
 *
 * android_main runs on the activity's native thread and calls the application's app_main_v1. What
 * it shares with iOS - events, gestures, waiting - is in phone/. */
#include "grail_phone.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <android/configuration.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android_native_app_glue.h>
#include <jni.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern int32_t app_main_v1(void);

static struct android_app *app_of(const gui_wl *w) { return w->platform; }

static JNIEnv *env_of(gui_wl *w)
{
    JNIEnv *env = NULL;
    struct android_app *app = w ? app_of(w) : NULL;
    JavaVM *vm = (app && app->activity) ? app->activity->vm : NULL;
    if (!vm) return NULL;
    if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK)
        if ((*vm)->AttachCurrentThread(vm, &env, NULL) != JNI_OK) return NULL;
    return env;
}

/* A failed Java call leaves an exception that would abort the next one. */
static int threw(JNIEnv *env)
{
    if (!(*env)->ExceptionCheck(env)) return 0;
    (*env)->ExceptionClear(env);
    return 1;
}

/* Converts standard UTF-8 (including 4-byte emoji) to a Java String via UTF-16 NewString,
 * avoiding JNI NewStringUTF's Modified-UTF-8 abort on supplementary codepoints. */
static jstring jstring_from_utf8(JNIEnv *env, const char *s, size_t len)
{
    jchar *u16;
    size_t i = 0, out = 0;
    jstring res;
    if (!env) return NULL;
    if (!s || len == 0) return (*env)->NewString(env, (const jchar *)"", 0);
    u16 = (jchar *)malloc((len * 2u + 1u) * sizeof(jchar));
    if (!u16) return NULL;
    while (i < len) {
        unsigned char c = (unsigned char)s[i];
        uint32_t cp;
        if (c < 0x80u) {
            cp = c;
            i += 1;
        } else if ((c & 0xe0u) == 0xc0u && i + 1 < len &&
                   ((unsigned char)s[i + 1] & 0xc0u) == 0x80u) {
            cp = ((uint32_t)(c & 0x1fu) << 6) | ((unsigned char)s[i + 1] & 0x3fu);
            if (cp < 0x80u) cp = 0xfffdu;
            i += 2;
        } else if ((c & 0xf0u) == 0xe0u && i + 2 < len &&
                   ((unsigned char)s[i + 1] & 0xc0u) == 0x80u &&
                   ((unsigned char)s[i + 2] & 0xc0u) == 0x80u) {
            cp = ((uint32_t)(c & 0x0fu) << 12) |
                 ((uint32_t)((unsigned char)s[i + 1] & 0x3fu) << 6) |
                 ((unsigned char)s[i + 2] & 0x3fu);
            if (cp < 0x800u || (cp >= 0xd800u && cp <= 0xdfffu)) cp = 0xfffdu;
            i += 3;
        } else if ((c & 0xf8u) == 0xf0u && i + 3 < len &&
                   ((unsigned char)s[i + 1] & 0xc0u) == 0x80u &&
                   ((unsigned char)s[i + 2] & 0xc0u) == 0x80u &&
                   ((unsigned char)s[i + 3] & 0xc0u) == 0x80u) {
            cp = ((uint32_t)(c & 0x07u) << 18) |
                 ((uint32_t)((unsigned char)s[i + 1] & 0x3fu) << 12) |
                 ((uint32_t)((unsigned char)s[i + 2] & 0x3fu) << 6) |
                 ((unsigned char)s[i + 3] & 0x3fu);
            if (cp < 0x10000u || cp > 0x10ffffu) cp = 0xfffdu;
            i += 4;
        } else {
            cp = 0xfffdu;
            i += 1;
        }
        if (cp <= 0xffffu) {
            u16[out++] = (jchar)cp;
        } else {
            cp -= 0x10000u;
            u16[out++] = (jchar)(0xd800u | (cp >> 10));
            u16[out++] = (jchar)(0xdc00u | (cp & 0x3ffu));
        }
    }
    res = (*env)->NewString(env, u16, (jsize)out);
    free(u16);
    return res;
}

/* Android ART relies on its SIGBUS handler for userfaultfd Concurrent Mark-Compact GC and its
 * SIGSEGV handler for FaultManager checks. The Grail Linux runtime installs raw rt_sigaction
 * stack-guard handlers (bypassing libsigchain) on startup and thread init; save ART's kernel
 * dispositions before app_main_v1 and restore them immediately if overwritten. */
struct grail_k_sigaction {
    void (*sa_handler_)(int);
    unsigned long sa_flags;
    void (*sa_restorer)(void);
    uint64_t sa_mask;
};

static struct grail_k_sigaction g_art_sigsegv;
static struct grail_k_sigaction g_art_sigbus;
static stack_t g_art_altstack;
static int g_art_sigsegv_saved;
static int g_art_sigbus_saved;
static int g_art_altstack_saved;

static void save_art_signals(void)
{
    if (syscall(SYS_rt_sigaction, SIGSEGV, NULL, &g_art_sigsegv, (size_t)8) == 0 &&
        g_art_sigsegv.sa_handler_ != SIG_DFL && g_art_sigsegv.sa_handler_ != SIG_IGN)
        g_art_sigsegv_saved = 1;
    if (syscall(SYS_rt_sigaction, SIGBUS, NULL, &g_art_sigbus, (size_t)8) == 0 &&
        g_art_sigbus.sa_handler_ != SIG_DFL && g_art_sigbus.sa_handler_ != SIG_IGN)
        g_art_sigbus_saved = 1;
    if (sigaltstack(NULL, &g_art_altstack) == 0)
        g_art_altstack_saved = 1;
}

static void restore_art_signals(void)
{
    struct grail_k_sigaction cur;
    int restored = 0;
    if (g_art_sigsegv_saved &&
        syscall(SYS_rt_sigaction, SIGSEGV, NULL, &cur, (size_t)8) == 0 &&
        cur.sa_handler_ != g_art_sigsegv.sa_handler_) {
        syscall(SYS_rt_sigaction, SIGSEGV, &g_art_sigsegv, NULL, (size_t)8);
        restored = 1;
    }
    if (g_art_sigbus_saved &&
        syscall(SYS_rt_sigaction, SIGBUS, NULL, &cur, (size_t)8) == 0 &&
        cur.sa_handler_ != g_art_sigbus.sa_handler_) {
        syscall(SYS_rt_sigaction, SIGBUS, &g_art_sigbus, NULL, (size_t)8);
        restored = 1;
    }
    if (restored && g_art_altstack_saved)
        sigaltstack(&g_art_altstack, NULL);
}

static jobject decor_view(JNIEnv *env, jobject activity)
{
    jclass ac, wc;
    jmethodID gm, dm;
    jobject win, view;
    if (!activity) return NULL;
    ac = (*env)->GetObjectClass(env, activity);
    if (threw(env) || !ac) return NULL;
    gm = (*env)->GetMethodID(env, ac, "getWindow", "()Landroid/view/Window;");
    if (threw(env) || !gm) return NULL;
    win = (*env)->CallObjectMethod(env, activity, gm);
    if (threw(env) || !win) return NULL;
    wc = (*env)->GetObjectClass(env, win);
    if (threw(env) || !wc) return NULL;
    dm = (*env)->GetMethodID(env, wc, "getDecorView", "()Landroid/view/View;");
    if (threw(env) || !dm) return NULL;
    view = (*env)->CallObjectMethod(env, win, dm);
    if (threw(env)) return NULL;
    return view;
}

static uint32_t unicode_of(gui_wl *w, const AInputEvent *in)
{
    JNIEnv *env = env_of(w);
    jclass kc;
    jobject key;
    jint ch;
    if (!env || (*env)->PushLocalFrame(env, 8) != 0) return 0;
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
            phone_event(w, GUI_WL_KEY, code, (down ? 1u : 0u) | (AKeyEvent_getRepeatCount(in) > 0 ? 2u : 0u), 0.0f, 0.0f, NULL);
            return 1;
        }
        if (down) {
            uint32_t ch = unicode_of(w, in);
            if (ch >= 32u) {
                char text[5];
                utf8(text, ch);
                phone_event(w, GUI_WL_TEXT, 0, 0, 0.0f, 0.0f, text);
                return 1;
            }
        }
        return 0;
    }
    if (AInputEvent_getType(in) != AINPUT_EVENT_TYPE_MOTION) return 0;
    {
        int32_t action = AMotionEvent_getAction(in) & AMOTION_EVENT_ACTION_MASK;
        float scale = w->scale > 0.0f ? w->scale : 1.0f;
        float x = (AMotionEvent_getX(in, 0) - w->inset[0]) / scale;
        float y = (AMotionEvent_getY(in, 0) - w->inset[1]) / scale;
        uint64_t at = (uint64_t)AMotionEvent_getEventTime(in);
        size_t fingers = AMotionEvent_getPointerCount(in), h;
        if (fingers >= 2) {
            float x2 = (AMotionEvent_getX(in, 1) - w->inset[0]) / scale;
            float y2 = (AMotionEvent_getY(in, 1) - w->inset[1]) / scale;
            int phase = action == AMOTION_EVENT_ACTION_POINTER_DOWN ? (fingers == 2 ? 0 : 1) : action == AMOTION_EVENT_ACTION_MOVE ? 1 : 2;
            phone_pinch(w, (x + x2) / 2.0f, (y + y2) / 2.0f, hypotf(x2 - x, y2 - y), phase);
            return 1;
        }
        for (h = 0; action == AMOTION_EVENT_ACTION_MOVE && h < AMotionEvent_getHistorySize(in); ++h)
            phone_history(w, (AMotionEvent_getHistoricalX(in, 0, h) - w->inset[0]) / scale,
                          (AMotionEvent_getHistoricalY(in, 0, h) - w->inset[1]) / scale,
                          (uint64_t)AMotionEvent_getHistoricalEventTime(in, h));
        if (action == AMOTION_EVENT_ACTION_DOWN) phone_down(w, x, y, at);
        else if (action == AMOTION_EVENT_ACTION_MOVE) phone_move(w, x, y, at, 0);
        else if (action == AMOTION_EVENT_ACTION_UP) phone_move(w, x, y, at, 1);
        else if (action == AMOTION_EVENT_ACTION_CANCEL) phone_cancel(w);
    }
    return 1;
}

static void smooth(ANativeWindow *surface)
{
    /* From API 30, past the level the libraries are linked at. */
    int32_t (*rate)(ANativeWindow *, float, int8_t) = (int32_t (*)(ANativeWindow *, float, int8_t))dlsym(RTLD_DEFAULT, "ANativeWindow_setFrameRate");
    if (rate) rate(surface, 120.0f, 0);
}

static void read_insets(gui_wl *w, float out[4]);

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
        w->surface = app->window;
        /* As smooth as the screen goes; nothing is drawn while nothing moves. */
        if (w->surface && command == APP_CMD_INIT_WINDOW)
            smooth(w->surface);
        if (w->surface) {
            float now[4];
            read_insets(w, now);
            memcpy(w->inset, now, sizeof(now));
        }
        phone_event(w, GUI_WL_RESIZE, 0, 0, 0.0f, 0.0f, NULL);
        break;
    case APP_CMD_TERM_WINDOW: /* the surface is gone once this returns: see gui_wl_surface */
        w->surface = NULL;
        phone_event(w, GUI_WL_RESIZE, 0, 0, 0.0f, 0.0f, NULL);
        break;
    case APP_CMD_RESUME:
        phone_resumed(w);
        break;
    case APP_CMD_GAINED_FOCUS:
    case APP_CMD_LOST_FOCUS:
        w->focused = command == APP_CMD_GAINED_FOCUS;
        phone_event(w, GUI_WL_FOCUS, 0, (uint32_t)w->focused, 0.0f, 0.0f, NULL);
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
    if (!env || app_of(w)->activity->sdkVersion < 30 || (*env)->PushLocalFrame(env, 24) != 0) return;
    {
        jobject view = decor_view(env, app_of(w)->activity->clazz), insets = NULL, box = NULL;
        jclass vc, type, ic, bc;
        if (!view) { (*env)->PopLocalFrame(env, NULL); return; }
        vc = (*env)->GetObjectClass(env, view);
        if (!threw(env) && vc) {
            jmethodID rm = (*env)->GetMethodID(env, vc, "getRootWindowInsets", "()Landroid/view/WindowInsets;");
            if (!threw(env) && rm) insets = (*env)->CallObjectMethod(env, view, rm);
        }
        if (!threw(env) && insets) {
            static const char *const names[4] = { "left", "top", "right", "bottom" };
            type = (*env)->FindClass(env, "android/view/WindowInsets$Type");
            if (!threw(env) && type) {
                jmethodID m_sys = (*env)->GetStaticMethodID(env, type, "systemBars", "()I");
                jmethodID m_cut = !threw(env) ? (*env)->GetStaticMethodID(env, type, "displayCutout", "()I") : NULL;
                jmethodID m_ime = !threw(env) ? (*env)->GetStaticMethodID(env, type, "ime", "()I") : NULL;
                if (!threw(env) && m_sys && m_cut && m_ime) {
                    jint mask = (*env)->CallStaticIntMethod(env, type, m_sys) |
                                (*env)->CallStaticIntMethod(env, type, m_cut) |
                                (*env)->CallStaticIntMethod(env, type, m_ime);
                    if (!threw(env)) {
                        ic = (*env)->GetObjectClass(env, insets);
                        if (!threw(env) && ic) {
                            jmethodID m_get = (*env)->GetMethodID(env, ic, "getInsets", "(I)Landroid/graphics/Insets;");
                            if (!threw(env) && m_get)
                                box = (*env)->CallObjectMethod(env, insets, m_get, mask);
                        }
                    }
                }
            }
            if (!threw(env) && box) {
                bc = (*env)->GetObjectClass(env, box);
                if (!threw(env) && bc) {
                    for (int i = 0; i < 4; ++i) {
                        jfieldID fid = (*env)->GetFieldID(env, bc, names[i], "I");
                        if (threw(env) || !fid) break;
                        out[i] = (float)(*env)->GetIntField(env, box, fid);
                        if (threw(env)) break;
                    }
                }
            }
        }
        threw(env);
    }
    (*env)->PopLocalFrame(env, NULL);
}

/* The UI's window is what the system leaves free, so the keyboard shrinks it like any resize. */
static pthread_mutex_t g_inset_mu = PTHREAD_MUTEX_INITIALIZER;
static float g_pending_inset[4];
static int g_insets_dirty;

static void apply_pending_insets(gui_wl *w)
{
    float now[4];
    if (!__atomic_exchange_n(&g_insets_dirty, 0, __ATOMIC_ACQ_REL)) return;
    pthread_mutex_lock(&g_inset_mu);
    memcpy(now, g_pending_inset, sizeof(now));
    pthread_mutex_unlock(&g_inset_mu);
    if (memcmp(now, w->inset, sizeof(now)) == 0) return;
    memcpy(w->inset, now, sizeof(now));
    phone_event(w, GUI_WL_RESIZE, 0, 0, 0.0f, 0.0f, NULL);
}

JNIEXPORT void JNICALL Java_ml_grail_ui_GrailActivity_insets(JNIEnv *env, jclass c, jfloat l, jfloat t, jfloat r, jfloat b)
{
    (void)env; (void)c;
    pthread_mutex_lock(&g_inset_mu);
    g_pending_inset[0] = l;
    g_pending_inset[1] = t;
    g_pending_inset[2] = r;
    g_pending_inset[3] = b;
    pthread_mutex_unlock(&g_inset_mu);
    __atomic_store_n(&g_insets_dirty, 1, __ATOMIC_RELEASE);
    phone_wake(&phone_window);
}

void phone_pump(gui_wl *w, int timeout_ms)
{
    int events, id;
    restore_art_signals();
    do {
        struct android_poll_source *source = NULL;
        id = ALooper_pollOnce(timeout_ms, NULL, &events, (void **)&source);
        if (id >= 0 && source) source->process(app_of(w), source);
        timeout_ms = 0;
    } while (id >= 0);
    if (app_of(w)->destroyRequested && !w->closed) {
        w->closed = 1;
        phone_event(w, GUI_WL_CLOSE, 0, 0, 0.0f, 0.0f, NULL);
    }
    apply_pending_insets(w);
}

/* What the keyboard's field did (GrailActivity), on the Java thread. */
JNIEXPORT void JNICALL Java_ml_grail_ui_GrailActivity_edit(JNIEnv *env, jclass c, jint backspaces, jstring text)
{
    const jchar *u = text ? (*env)->GetStringChars(env, text, NULL) : NULL;
    jsize n = u ? (*env)->GetStringLength(env, text) : 0;
    char *out = malloc((size_t)(n > 0 ? n : 0) * 4u + 1u);
    size_t used = 0;
    (void)c;
    if (backspaces < 0) backspaces = 0;
    for (jsize i = 0; out && i < n; ++i) {
        uint32_t ch = u[i];
        char one[5];
        size_t len;
        if (ch >= 0xd800u && ch < 0xdc00u) {
            if (i + 1 < n && u[i + 1] >= 0xdc00u && u[i + 1] <= 0xdfffu) {
                ch = 0x10000u + ((ch - 0xd800u) << 10) + ((uint32_t)u[++i] - 0xdc00u);
            } else {
                ch = 0xfffdu;
            }
        } else if (ch >= 0xdc00u && ch <= 0xdfffu) {
            ch = 0xfffdu;
        }
        utf8(one, ch);
        len = strlen(one);
        memcpy(out + used, one, len);
        used += len;
    }
    if (out) {
        out[used] = 0;
        phone_edit(&phone_window, backspaces, out);
    }
    free(out);
    if (u) (*env)->ReleaseStringChars(env, text, u);
}

/* A link came in: the focus event is when the UI looks for one (gui_wl_take_link). */
JNIEXPORT void JNICALL Java_ml_grail_ui_GrailActivity_link(JNIEnv *env, jclass c)
{
    (void)env; (void)c;
    phone_event(&phone_window, GUI_WL_FOCUS, 0, 1u, 0.0f, 0.0f, NULL);
}

JNIEXPORT void JNICALL Java_ml_grail_ui_GrailActivity_netChanged(JNIEnv *env, jclass c)
{
    (void)env; (void)c;
    phone_net_changed(&phone_window);
}

JNIEXPORT void JNICALL Java_ml_grail_ui_GrailActivity_resumedWithBgMs(JNIEnv *env, jclass c, jlong bg_ms)
{
    (void)env; (void)c;
    phone_resumed_ms(&phone_window, bg_ms > 0 ? (uint64_t)bg_ms : 0ull);
}

JNIEXPORT void JNICALL Java_ml_grail_ui_GrailActivity_key(JNIEnv *env, jclass c, jint code)
{
    uint32_t mapped = hid(code);
    (void)env; (void)c;
    if (mapped) phone_key(&phone_window, mapped);
}

void phone_wake(gui_wl *w)
{
    struct android_app *app = __atomic_load_n((struct android_app **)&w->platform, __ATOMIC_ACQUIRE);
    if (app && app->looper) ALooper_wake(app->looper);
}

void gui_wl_close(gui_wl *w) { ANativeActivity_finish(app_of(w)->activity); }
void *gui_wl_display(const gui_wl *w) { return app_of(w)->activity; }
uint32_t gui_wl_pixel_width(const gui_wl *w) { return w->surface ? (uint32_t)ANativeWindow_getWidth(w->surface) : 0u; }
uint32_t gui_wl_pixel_height(const gui_wl *w) { return w->surface ? (uint32_t)ANativeWindow_getHeight(w->surface) : 0u; }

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

static void call_activity(gui_wl *w, const char *name, const char *signature, jboolean value)
{
    JNIEnv *env = env_of(w);
    jobject activity;
    jclass c;
    jmethodID method;
    if (!env || !app_of(w) || !app_of(w)->activity || !app_of(w)->activity->clazz) return;
    activity = app_of(w)->activity->clazz;
    if ((*env)->PushLocalFrame(env, 8) != 0) return;
    c = (*env)->GetObjectClass(env, activity);
    if (!threw(env) && c) {
        method = (*env)->GetMethodID(env, c, name, signature);
        if (!threw(env) && method) (*env)->CallVoidMethod(env, activity, method, value);
    }
    threw(env);
    (*env)->PopLocalFrame(env, NULL);
}

void phone_pick(gui_wl *w) { call_activity(w, "pick", "()V", JNI_FALSE); }

JNIEXPORT void JNICALL Java_ml_grail_ui_GrailActivity_picked(JNIEnv *env, jclass c, jstring path)
{
    char out[16384];
    (void)c;
    phone_picked(&phone_window, copy_out(env, path, out, sizeof(out)) ? out : NULL);
}

static size_t copy_out_trunc(JNIEnv *env, jstring from, char *out, size_t cap)
{
    const char *utf = from ? (*env)->GetStringUTFChars(env, from, NULL) : NULL;
    size_t n = utf ? strlen(utf) : 0;
    if (cap == 0) {
        if (utf) (*env)->ReleaseStringUTFChars(env, from, utf);
        return 0;
    }
    if (n >= cap) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)utf[n] & 0xc0u) == 0x80u) n--;
    }
    if (utf && n) memcpy(out, utf, n);
    if (utf) (*env)->ReleaseStringUTFChars(env, from, utf);
    out[n] = 0;
    return n;
}

void phone_dictate_start(gui_wl *w) { call_activity(w, "dictateStart", "()V", JNI_FALSE); }
void phone_dictate_stop(gui_wl *w) { call_activity(w, "dictateStop", "()V", JNI_FALSE); }
void phone_dictate_cancel(gui_wl *w) { call_activity(w, "dictateCancel", "()V", JNI_FALSE); }

JNIEXPORT void JNICALL Java_ml_grail_ui_GrailActivity_dictateState(JNIEnv *env, jclass c, jint state)
{
    (void)env; (void)c;
    phone_dictate_state(&phone_window, (int)state);
}

JNIEXPORT void JNICALL Java_ml_grail_ui_GrailActivity_pushToken(JNIEnv *env, jclass c, jstring token)
{
    const char *utf = token ? (*env)->GetStringUTFChars(env, token, NULL) : NULL;
    (void)c;
    if (utf) {
        phone_push_token(&phone_window, 2, utf);
        (*env)->ReleaseStringUTFChars(env, token, utf);
    }
}

JNIEXPORT void JNICALL Java_ml_grail_ui_GrailActivity_dictated(JNIEnv *env, jclass c, jstring text, jstring err)
{
    char tbuf[8192];
    char ebuf[512];
    size_t tn, en;
    (void)c;
    tn = copy_out_trunc(env, text, tbuf, sizeof(tbuf));
    en = copy_out_trunc(env, err, ebuf, sizeof(ebuf));
    phone_dictate_done(&phone_window, tn ? tbuf : NULL, en ? ebuf : NULL);
}

/* Shows or hides the on-screen keyboard. Always calls typing(true) when enabled so tapping
 * back into the composer reopens the keyboard even after system Back/gesture dismissal or dictation
 * (matching iOS gui_wl_set_text_input). */
void gui_wl_set_text_input(gui_wl *w, int enabled, int32_t x, int32_t y, int32_t width, int32_t height)
{
    (void)x; (void)y; (void)width; (void)height;
    if (enabled) call_activity(w, "typing", "(Z)V", JNI_TRUE);
    else if (w->text_input) call_activity(w, "typing", "(Z)V", JNI_FALSE);
    w->text_input = enabled;
}

/* The clipboard's plain text, and what the system asked the app to open (a scanned pairing code). */
static jstring string_of(JNIEnv *env, jobject chars)
{
    jclass c;
    jmethodID m;
    if (!env || !chars) return NULL;
    c = (*env)->FindClass(env, "java/lang/Object");
    if (threw(env) || !c) return NULL;
    m = (*env)->GetMethodID(env, c, "toString", "()Ljava/lang/String;");
    if (threw(env) || !m) return NULL;
    return (*env)->CallObjectMethod(env, chars, m);
}

static jobject service(JNIEnv *env, gui_wl *w, const char *name)
{
    jobject activity;
    jclass c;
    jmethodID m;
    jstring s;
    if (!env || !w || !app_of(w) || !app_of(w)->activity || !app_of(w)->activity->clazz) return NULL;
    activity = app_of(w)->activity->clazz;
    c = (*env)->GetObjectClass(env, activity);
    if (threw(env) || !c) return NULL;
    m = (*env)->GetMethodID(env, c, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;");
    if (threw(env) || !m) return NULL;
    s = (*env)->NewStringUTF(env, name);
    if (threw(env) || !s) return NULL;
    return (*env)->CallObjectMethod(env, activity, m, s);
}

size_t gui_wl_clipboard_get(gui_wl *w, char *out, size_t cap)
{
    JNIEnv *env = env_of(w);
    size_t n = 0;
    if (cap) out[0] = 0;
    if (!env || (*env)->PushLocalFrame(env, 16) != 0) return 0;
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
    if (env && (*env)->PushLocalFrame(env, 16) == 0) {
        jobject board = service(env, w, "clipboard"), clip = NULL;
        jclass cc = (*env)->FindClass(env, "android/content/ClipData");
        jstring jlabel = (*env)->NewStringUTF(env, "Borg");
        jstring jtext = jstring_from_utf8(env, copy, len);
        if (!threw(env) && cc && jlabel && jtext) {
            clip = (*env)->CallStaticObjectMethod(env, cc, (*env)->GetStaticMethodID(env, cc, "newPlainText",
                "(Ljava/lang/CharSequence;Ljava/lang/CharSequence;)Landroid/content/ClipData;"),
                jlabel, jtext);
        }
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
    if (!env || (*env)->PushLocalFrame(env, 16) != 0) return 0;
    {
        jobject activity = app_of(w)->activity->clazz;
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
    if (!env || !url || (*env)->PushLocalFrame(env, 16) != 0) return -1;
    {
        jobject activity = app_of(w)->activity->clazz, uri, intent;
        jclass uc = (*env)->FindClass(env, "android/net/Uri"), ic = (*env)->FindClass(env, "android/content/Intent");
        uri = (*env)->CallStaticObjectMethod(env, uc, (*env)->GetStaticMethodID(env, uc, "parse", "(Ljava/lang/String;)Landroid/net/Uri;"),
            jstring_from_utf8(env, url, strlen(url)));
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

int gui_wl_play_media(gui_wl *w, const char *path)
{
    JNIEnv *env;
    int ok = -1;
    if (!w || !path || path[0] != '/') return -1;
    env = env_of(w);
    if (!env || (*env)->PushLocalFrame(env, 4) != 0) return -1;
    jobject activity = app_of(w)->activity->clazz;
    jmethodID play = (*env)->GetMethodID(env, (*env)->GetObjectClass(env, activity), "playMedia", "(Ljava/lang/String;)Z");
    if (play) {
        jstring file = jstring_from_utf8(env, path, strlen(path));
        if (file && (*env)->CallBooleanMethod(env, activity, play, file)) ok = 0;
    }
    if (threw(env)) ok = -1;
    (*env)->PopLocalFrame(env, NULL);
    return ok;
}

/* stderr goes to a file: a failing process is gone before a pipe to the system log would be read.
 * The next start logs what the last one left. */
static void keep_stderr(const char *dir)
{
    char path[512], line[512];
    long size;
    FILE *last;
    int fd;
    snprintf(path, sizeof(path), "%s/stderr.log", dir);
    last = fopen(path, "r");
    if (last) {
        if (fseek(last, 0, SEEK_END) == 0 && (size = ftell(last)) > 4096) fseek(last, size - 4096, SEEK_SET);
        else rewind(last);
        while (fgets(line, sizeof(line), last)) __android_log_print(ANDROID_LOG_INFO, "grail", "last run: %s", line);
        fclose(last);
    }
    fd = open(path, O_CREAT | O_TRUNC | O_WRONLY | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0) return;
    dup2(fd, STDERR_FILENO);
    close(fd);
    setvbuf(stderr, NULL, _IOLBF, 0);
}

void gui_wl_alert(gui_wl *w, const char *title, const char *body, int sound)
{
    JNIEnv *env = env_of(w);
    if (!env || (*env)->PushLocalFrame(env, 16) != 0) return;
    {
        jobject activity = app_of(w)->activity->clazz;
        jclass ac = (*env)->GetObjectClass(env, activity);
        jmethodID m = (*env)->GetMethodID(env, ac, "showAlert", "(Ljava/lang/String;Ljava/lang/String;Z)V");
        if (m && !threw(env)) {
            jstring jt = jstring_from_utf8(env, title ? title : "", title ? strlen(title) : 0u);
            jstring jb = jstring_from_utf8(env, body ? body : "", body ? strlen(body) : 0u);
            (*env)->CallVoidMethod(env, activity, m, jt, jb, sound ? JNI_TRUE : JNI_FALSE);
        }
        threw(env);
    }
    (*env)->PopLocalFrame(env, NULL);
}

int gui_wl_secret_set(gui_wl *w, const char *key, const uint8_t *data, size_t len)
{
    JNIEnv *env = env_of(w);
    int ok = -1;
    if (!env || !key || !key[0] || (!data && len > 0)) return -1;
    if ((*env)->PushLocalFrame(env, 16) != 0) return -1;
    {
        jobject activity = app_of(w)->activity->clazz;
        jclass ac = (*env)->GetObjectClass(env, activity);
        jmethodID m = (*env)->GetMethodID(env, ac, "secretSet", "(Ljava/lang/String;[B)Z");
        jbyteArray arr = (*env)->NewByteArray(env, (jsize)len);
        if (arr && len > 0) (*env)->SetByteArrayRegion(env, arr, 0, (jsize)len, (const jbyte *)data);
        if (m && arr && !threw(env)) {
            jboolean res = (*env)->CallBooleanMethod(env, activity, m, (*env)->NewStringUTF(env, key), arr);
            if (!threw(env) && res) ok = 0;
        }
        threw(env);
    }
    (*env)->PopLocalFrame(env, NULL);
    return ok;
}

int gui_wl_secret_get(gui_wl *w, const char *key, uint8_t *out, size_t cap)
{
    JNIEnv *env = env_of(w);
    int got = -2;
    if (!env || !key || !key[0] || !out || !cap) return -2;
    if ((*env)->PushLocalFrame(env, 16) != 0) return -2;
    {
        jobject activity = app_of(w)->activity->clazz;
        jclass ac = (*env)->GetObjectClass(env, activity);
        jmethodID m = (*env)->GetMethodID(env, ac, "secretRead", "(Ljava/lang/String;[B)I");
        jbyteArray arr = (*env)->NewByteArray(env, (jsize)cap);
        if (m && arr && !threw(env)) {
            jint n = (*env)->CallIntMethod(env, activity, m, (*env)->NewStringUTF(env, key), arr);
            if (!threw(env)) {
                if (n >= 0 && (size_t)n <= cap) {
                    if (n > 0) (*env)->GetByteArrayRegion(env, arr, 0, n, (jbyte *)out);
                    got = (int)n;
                } else if (n == -1) {
                    got = -1;
                } else {
                    got = -2;
                }
            }
        }
        threw(env);
    }
    (*env)->PopLocalFrame(env, NULL);
    return got;
}

int gui_wl_secret_del(gui_wl *w, const char *key)
{
    JNIEnv *env = env_of(w);
    int ok = -1;
    if (!env || !key || !key[0]) return -1;
    if ((*env)->PushLocalFrame(env, 16) != 0) return -1;
    {
        jobject activity = app_of(w)->activity->clazz;
        jclass ac = (*env)->GetObjectClass(env, activity);
        jmethodID m = (*env)->GetMethodID(env, ac, "secretDel", "(Ljava/lang/String;)Z");
        if (m && !threw(env)) {
            jboolean res = (*env)->CallBooleanMethod(env, activity, m, (*env)->NewStringUTF(env, key));
            if (!threw(env) && res) ok = 0;
        }
        threw(env);
    }
    (*env)->PopLocalFrame(env, NULL);
    return ok;
}

void android_main(struct android_app *app)
{
    keep_stderr(app->activity->internalDataPath);
    memset(&phone_window, 0, sizeof(phone_window));
    __atomic_store_n((struct android_app **)&phone_window.platform, app, __ATOMIC_RELEASE);
    phone_window.scale = (float)AConfiguration_getDensity(app->config) / 160.0f;
    if (!(phone_window.scale > 0.0f)) phone_window.scale = 1.0f;
    app->userData = &phone_window;
    app->onAppCmd = on_command;
    app->onInputEvent = on_input;
    setenv("HOME", app->activity->internalDataPath, 1);
    setenv("XDG_CONFIG_HOME", app->activity->internalDataPath, 1);
    setenv("XDG_DATA_HOME", app->activity->internalDataPath, 1);
    setenv("XDG_RUNTIME_DIR", app->activity->internalDataPath, 1);
    save_art_signals();
    app_main_v1();
    restore_art_signals();
    ANativeActivity_finish(app->activity);
    while (!app->destroyRequested) phone_pump(&phone_window, -1);
}
