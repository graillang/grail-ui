/* grail_win32.c - Pure native Win32 platform layer for grail-ui (zero SDL).
 * Implements the exact gui_wl_* ABI from wayland/grail_wl.h on Windows. */
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "../wayland/grail_wl.h"

#include <windows.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <imm.h>
#include <commdlg.h>
#include <shellapi.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
#ifndef DWMWA_CAPTION_COLOR
#define DWMWA_CAPTION_COLOR 35
#endif
#ifndef WM_DPICHANGED
#define WM_DPICHANGED 0x02E0
#endif
#ifndef WM_MOUSEHWHEEL
#define WM_MOUSEHWHEEL 0x020E
#endif

#define EVQ_CAP 512u
#define WM_GRAIL_WAKE (WM_APP + 1)

struct gui_wl {
    HINSTANCE hinst;
    HWND hwnd;
    int transparent;
    int focused;
    int closing;
    int tracking_mouse;
    int alert_shown;

    uint32_t logical_w, logical_h;
    uint32_t pixel_w, pixel_h;
    uint32_t min_w, min_h;
    float scale;

    float ptr_x, ptr_y;
    uint32_t ptr_buttons;
    uint64_t last_click_ns;
    uint32_t last_click_btn;
    uint32_t click_count;
    float last_click_x, last_click_y;

    gui_wl_cursor cursor_shape;
    HCURSOR hcur_default;
    HCURSOR hcur_text;
    HCURSOR hcur_hand;
    HCURSOR hcur_split;

    int ime_enabled;
    int32_t ime_x, ime_y, ime_w, ime_h;
    uint16_t high_surrogate;

    gui_wl_event evq[EVQ_CAP];
    uint32_t ev_head, ev_tail;
    char last_text[512];

    /* Non-blocking native file picker state */
    CRITICAL_SECTION dlg_lock;
    HANDLE dlg_thread;
    int dlg_state; /* 0 = idle, 1 = open, 2 = done */
    char dlg_path[16384];
};

static gui_wl *g_active = NULL;
static LARGE_INTEGER g_qpc_freq;
static int g_qpc_init = 0;

uint64_t gui_wl_ticks_ns(void)
{
    LARGE_INTEGER now;
    if (!g_qpc_init) {
        QueryPerformanceFrequency(&g_qpc_freq);
        g_qpc_init = 1;
    }
    QueryPerformanceCounter(&now);
    if (g_qpc_freq.QuadPart <= 0)
        return 0;
    /* Split into seconds + remainder to avoid 64-bit overflow. */
    uint64_t sec = (uint64_t)(now.QuadPart / g_qpc_freq.QuadPart);
    uint64_t rem = (uint64_t)(now.QuadPart % g_qpc_freq.QuadPart);
    return sec * 1000000000ULL + (rem * 1000000000ULL) / (uint64_t)g_qpc_freq.QuadPart;
}

static size_t utf16_to_utf8(const wchar_t *src, int src_len, char *dst, size_t dst_cap)
{
    int n;
    if (!dst || dst_cap == 0)
        return 0;
    dst[0] = '\0';
    if (!src || src_len == 0)
        return 0;
    n = WideCharToMultiByte(CP_UTF8, 0, src, src_len, dst, (int)(dst_cap - 1u), NULL, NULL);
    if (n <= 0)
        return 0;
    if (src_len < 0 && n > 0 && dst[n - 1] == '\0')
        n--;
    dst[n] = '\0';
    return (size_t)n;
}

static wchar_t *utf8_to_utf16_alloc(const char *src, size_t len)
{
    int need;
    wchar_t *out;
    if (!src)
        return NULL;
    need = MultiByteToWideChar(CP_UTF8, 0, src, (int)len, NULL, 0);
    if (need < 0)
        return NULL;
    out = (wchar_t *)calloc((size_t)need + 1u, sizeof(wchar_t));
    if (!out)
        return NULL;
    if (need > 0)
        MultiByteToWideChar(CP_UTF8, 0, src, (int)len, out, need);
    out[need] = L'\0';
    return out;
}

static void alert_clear(gui_wl *w)
{
    NOTIFYICONDATAW n;
    if (!w->alert_shown)
        return;
    memset(&n, 0, sizeof(n));
    n.cbSize = sizeof(n);
    n.hWnd = w->hwnd;
    n.uID = 1;
    Shell_NotifyIconW(NIM_DELETE, &n);
    w->alert_shown = 0;
}

static void copy_wide(wchar_t *dst, size_t cap, const char *utf8)
{
    wchar_t *s = utf8_to_utf16_alloc(utf8, strlen(utf8));
    size_t n = 0;
    while (s && s[n] && n + 1u < cap) {
        dst[n] = s[n];
        n++;
    }
    dst[n] = L'\0';
    free(s);
}

static HICON load_app_icon(HINSTANCE hinst, int small_icon)
{
    static HICON cached_big = NULL;
    static HICON cached_small = NULL;
    HICON *slot = small_icon ? &cached_small : &cached_big;
    if (*slot)
        return *slot;

    int cx = GetSystemMetrics(small_icon ? SM_CXSMICON : SM_CXICON);
    int cy = GetSystemMetrics(small_icon ? SM_CYSMICON : SM_CYICON);
    HICON ic = (HICON)LoadImageW(hinst, MAKEINTRESOURCEW(1), IMAGE_ICON, cx, cy, 0);
    if (!ic) {
        wchar_t exe[MAX_PATH];
        DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH);
        if (n > 0 && n < MAX_PATH) {
            wchar_t *slash = wcsrchr(exe, L'\\');
            if (slash) {
                *slash = L'\0';
                const wchar_t *rels[2] = {
                    L"\\..\\share\\borg\\borg.ico",
                    L"\\..\\..\\assets\\borg-logo.ico"
                };
                wchar_t ico_path[MAX_PATH];
                for (int k = 0; k < 2; k++) {
                    if (wcslen(exe) + wcslen(rels[k]) + 1u < MAX_PATH) {
                        wcscpy(ico_path, exe);
                        wcscat(ico_path, rels[k]);
                        ic = (HICON)LoadImageW(NULL, ico_path, IMAGE_ICON, cx, cy, LR_LOADFROMFILE);
                        if (ic)
                            break;
                    }
                }
            }
        }
    }
    if (!ic)
        ic = LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION);
    *slot = ic;
    return ic;
}

/* A desktop notification (skipped when the title is empty) and the system chime. */
void gui_wl_alert(gui_wl *w, const char *title, const char *body, int sound)
{
    if (!w)
        return;
    if (sound)
        MessageBeep(MB_ICONASTERISK);
    if (title && title[0]) {
        NOTIFYICONDATAW n;
        alert_clear(w);
        memset(&n, 0, sizeof(n));
        n.cbSize = sizeof(n);
        n.hWnd = w->hwnd;
        n.uID = 1;
        n.uFlags = NIF_ICON | NIF_TIP | NIF_INFO;
        n.hIcon = load_app_icon(w->hinst, 1);
        n.dwInfoFlags = NIIF_NOSOUND;
        copy_wide(n.szTip, sizeof(n.szTip) / sizeof(n.szTip[0]), "Borg");
        copy_wide(n.szInfoTitle, sizeof(n.szInfoTitle) / sizeof(n.szInfoTitle[0]), title);
        copy_wide(n.szInfo, sizeof(n.szInfo) / sizeof(n.szInfo[0]), body ? body : "");
        w->alert_shown = Shell_NotifyIconW(NIM_ADD, &n) ? 1 : 0;
    }
}

static float query_window_scale(HWND hwnd)
{
    typedef UINT (WINAPI *pfn_get_dpi_for_window)(HWND);
    static pfn_get_dpi_for_window fn = NULL;
    static int resolved = 0;
    if (!resolved) {
        HMODULE u32 = GetModuleHandleW(L"user32.dll");
        if (u32) {
            FARPROC p = GetProcAddress(u32, "GetDpiForWindow");
            if (p && sizeof(p) == sizeof(fn))
                memcpy(&fn, &p, sizeof(fn));
        }
        resolved = 1;
    }
    if (fn && hwnd) {
        UINT dpi = fn(hwnd);
        if (dpi >= 48u && dpi <= 960u)
            return (float)dpi / 96.0f;
    }
    {
        HDC hdc = GetDC(hwnd);
        float s = 1.0f;
        if (hdc) {
            int dpi = GetDeviceCaps(hdc, LOGPIXELSX);
            if (dpi >= 48 && dpi <= 960)
                s = (float)dpi / 96.0f;
            ReleaseDC(hwnd, hdc);
        }
        return s;
    }
}

static void enable_dpi_awareness(void)
{
    typedef BOOL (WINAPI *pfn_set_dpi_ctx)(HANDLE);
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (u32) {
        FARPROC p = GetProcAddress(u32, "SetProcessDpiAwarenessContext");
        pfn_set_dpi_ctx fn = NULL;
        if (p && sizeof(p) == sizeof(fn)) {
            memcpy(&fn, &p, sizeof(fn));
            /* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 = (HANDLE)-4 */
            if (fn((HANDLE)(intptr_t)-4))
                return;
        }
    }
    SetProcessDPIAware();
}

static uint32_t current_mods(void)
{
    uint32_t m = 0;
    if (GetKeyState(VK_LSHIFT) & 0x8000)   m |= GUI_WL_MOD_LSHIFT;
    if (GetKeyState(VK_RSHIFT) & 0x8000)   m |= GUI_WL_MOD_RSHIFT;
    if (GetKeyState(VK_LCONTROL) & 0x8000) m |= GUI_WL_MOD_LCTRL;
    if (GetKeyState(VK_RCONTROL) & 0x8000) m |= GUI_WL_MOD_RCTRL;
    if (GetKeyState(VK_LMENU) & 0x8000)    m |= GUI_WL_MOD_LALT;
    if (GetKeyState(VK_RMENU) & 0x8000)    m |= GUI_WL_MOD_RALT;
    if (GetKeyState(VK_LWIN) & 0x8000)     m |= GUI_WL_MOD_LSUPER;
    if (GetKeyState(VK_RWIN) & 0x8000)     m |= GUI_WL_MOD_RSUPER;
    return m;
}

/* Windows PS/2 Set-1 scancode (+ extended flag) -> USB HID Usage Page 0x07. */
static uint32_t win_scancode_to_hid(uint32_t sc, int extended, WPARAM vk)
{
    if (extended) {
        switch (sc) {
        case 0x1C: return 88;  /* KP Enter */
        case 0x1D: return 228; /* RCtrl */
        case 0x35: return 84;  /* KP / */
        case 0x37: return 70;  /* PrintScreen */
        case 0x38: return 230; /* RAlt */
        case 0x47: return 74;  /* Home */
        case 0x48: return 82;  /* Up */
        case 0x49: return 75;  /* PageUp */
        case 0x4B: return 80;  /* Left */
        case 0x4D: return 79;  /* Right */
        case 0x4F: return 77;  /* End */
        case 0x50: return 81;  /* Down */
        case 0x51: return 78;  /* PageDown */
        case 0x52: return 73;  /* Insert */
        case 0x53: return 76;  /* Delete */
        case 0x5B: return 227; /* LSuper */
        case 0x5C: return 231; /* RSuper */
        case 0x5D: return 101; /* Application */
        default: break;
        }
    }
    switch (sc) {
    case 0x01: return 41;  /* Escape */
    case 0x02: return 30;  /* 1 */
    case 0x03: return 31;  /* 2 */
    case 0x04: return 32;  /* 3 */
    case 0x05: return 33;  /* 4 */
    case 0x06: return 34;  /* 5 */
    case 0x07: return 35;  /* 6 */
    case 0x08: return 36;  /* 7 */
    case 0x09: return 37;  /* 8 */
    case 0x0A: return 38;  /* 9 */
    case 0x0B: return 39;  /* 0 */
    case 0x0C: return 45;  /* - */
    case 0x0D: return 46;  /* = */
    case 0x0E: return 42;  /* Backspace */
    case 0x0F: return 43;  /* Tab */
    case 0x10: return 20;  /* Q */
    case 0x11: return 26;  /* W */
    case 0x12: return 8;   /* E */
    case 0x13: return 21;  /* R */
    case 0x14: return 23;  /* T */
    case 0x15: return 28;  /* Y */
    case 0x16: return 24;  /* U */
    case 0x17: return 12;  /* I */
    case 0x18: return 18;  /* O */
    case 0x19: return 19;  /* P */
    case 0x1A: return 47;  /* [ */
    case 0x1B: return 48;  /* ] */
    case 0x1C: return 40;  /* Enter */
    case 0x1D: return 224; /* LCtrl */
    case 0x1E: return 4;   /* A */
    case 0x1F: return 22;  /* S */
    case 0x20: return 7;   /* D */
    case 0x21: return 9;   /* F */
    case 0x22: return 10;  /* G */
    case 0x23: return 11;  /* H */
    case 0x24: return 13;  /* J */
    case 0x25: return 14;  /* K */
    case 0x26: return 15;  /* L */
    case 0x27: return 51;  /* ; */
    case 0x28: return 52;  /* ' */
    case 0x29: return 53;  /* ` */
    case 0x2A: return 225; /* LShift */
    case 0x2B: return 49;  /* \ */
    case 0x2C: return 29;  /* Z */
    case 0x2D: return 27;  /* X */
    case 0x2E: return 6;   /* C */
    case 0x2F: return 25;  /* V */
    case 0x30: return 5;   /* B */
    case 0x31: return 17;  /* N */
    case 0x32: return 16;  /* M */
    case 0x33: return 54;  /* , */
    case 0x34: return 55;  /* . */
    case 0x35: return 56;  /* / */
    case 0x36: return 229; /* RShift */
    case 0x37: return 85;  /* KP * */
    case 0x38: return 226; /* LAlt */
    case 0x39: return 44;  /* Space */
    case 0x3A: return 57;  /* CapsLock */
    case 0x3B: return 58;  /* F1 */
    case 0x3C: return 59;  /* F2 */
    case 0x3D: return 60;  /* F3 */
    case 0x3E: return 61;  /* F4 */
    case 0x3F: return 62;  /* F5 */
    case 0x40: return 63;  /* F6 */
    case 0x41: return 64;  /* F7 */
    case 0x42: return 65;  /* F8 */
    case 0x43: return 66;  /* F9 */
    case 0x44: return 67;  /* F10 */
    case 0x45: return 83;  /* NumLock */
    case 0x46: return 71;  /* ScrollLock */
    case 0x47: return 95;  /* KP 7 */
    case 0x48: return 96;  /* KP 8 */
    case 0x49: return 97;  /* KP 9 */
    case 0x4A: return 86;  /* KP - */
    case 0x4B: return 92;  /* KP 4 */
    case 0x4C: return 93;  /* KP 5 */
    case 0x4D: return 94;  /* KP 6 */
    case 0x4E: return 87;  /* KP + */
    case 0x4F: return 89;  /* KP 1 */
    case 0x50: return 90;  /* KP 2 */
    case 0x51: return 91;  /* KP 3 */
    case 0x52: return 98;  /* KP 0 */
    case 0x53: return 99;  /* KP . */
    case 0x56: return 100; /* Non-US \ */
    case 0x57: return 68;  /* F11 */
    case 0x58: return 69;  /* F12 */
    default: break;
    }
    /* Virtual-key fallback for synthetic/remote input with zero scancode. */
    if (vk >= 'A' && vk <= 'Z') return (uint32_t)(4 + (vk - 'A'));
    if (vk >= '1' && vk <= '9') return (uint32_t)(30 + (vk - '1'));
    if (vk == '0') return 39;
    switch (vk) {
    case VK_RETURN: return 40;
    case VK_ESCAPE: return 41;
    case VK_BACK:   return 42;
    case VK_TAB:    return 43;
    case VK_SPACE:  return 44;
    case VK_LEFT:   return 80;
    case VK_RIGHT:  return 79;
    case VK_UP:     return 82;
    case VK_DOWN:   return 81;
    case VK_HOME:   return 74;
    case VK_END:    return 77;
    case VK_PRIOR:  return 75;
    case VK_NEXT:   return 78;
    case VK_DELETE: return 76;
    case VK_INSERT: return 73;
    default: return 0;
    }
}

static void push_ev(gui_wl *w, const gui_wl_event *ev)
{
    uint32_t count;
    if (!w || !ev)
        return;
    count = (w->ev_tail - w->ev_head) & (EVQ_CAP - 1u);
    if (count > 0u) {
        uint32_t prev = (w->ev_tail - 1u) & (EVQ_CAP - 1u);
        if (ev->kind == GUI_WL_POINTER_MOVE && w->evq[prev].kind == GUI_WL_POINTER_MOVE) {
            w->evq[prev] = *ev;
            return;
        }
        if (ev->kind == GUI_WL_POINTER_SCROLL && w->evq[prev].kind == GUI_WL_POINTER_SCROLL &&
            w->evq[prev].flags == ev->flags) {
            w->evq[prev].x += ev->x;
            w->evq[prev].y += ev->y;
            w->evq[prev].timestamp_ns = ev->timestamp_ns;
            return;
        }
        if (ev->kind == GUI_WL_RESIZE && w->evq[prev].kind == GUI_WL_RESIZE) {
            w->evq[prev] = *ev;
            return;
        }
    }
    if (count >= EVQ_CAP - 1u)
        w->ev_head = (w->ev_head + 1u) & (EVQ_CAP - 1u);
    w->evq[w->ev_tail] = *ev;
    w->ev_tail = (w->ev_tail + 1u) & (EVQ_CAP - 1u);
}

static void push_button(gui_wl *w, uint32_t btn, int down, LPARAM lp)
{
    gui_wl_event ev;
    uint64_t now_ns = gui_wl_ticks_ns();
    uint32_t clicks = 1u;
    float lx = (float)GET_X_LPARAM(lp) / w->scale;
    float ly = (float)GET_Y_LPARAM(lp) / w->scale;
    w->ptr_x = lx;
    w->ptr_y = ly;
    if (down) {
        w->ptr_buttons |= (1u << (btn - 1u));
        if (w->last_click_btn == btn &&
            (now_ns - w->last_click_ns) < 400000000ULL &&
            (lx - w->last_click_x) * (lx - w->last_click_x) +
            (ly - w->last_click_y) * (ly - w->last_click_y) < 36.0f) {
            w->click_count = (w->click_count < 3u) ? (w->click_count + 1u) : 1u;
        } else {
            w->click_count = 1u;
        }
        w->last_click_ns = now_ns;
        w->last_click_btn = btn;
        w->last_click_x = lx;
        w->last_click_y = ly;
        clicks = w->click_count;
        SetCapture(w->hwnd);
    } else {
        w->ptr_buttons &= ~(1u << (btn - 1u));
        if (w->ptr_buttons == 0u && GetCapture() == w->hwnd)
            ReleaseCapture();
    }
    memset(&ev, 0, sizeof(ev));
    ev.kind = GUI_WL_POINTER_BUTTON;
    ev.code = btn | (clicks << 16);
    ev.mods = current_mods();
    ev.flags = down ? 1u : 0u;
    ev.x = lx;
    ev.y = ly;
    ev.timestamp_ns = now_ns;
    push_ev(w, &ev);
}

static void update_ime_pos(gui_wl *w)
{
    HIMC himc;
    COMPOSITIONFORM cf;
    if (!w || !w->hwnd || !w->ime_enabled)
        return;
    himc = ImmGetContext(w->hwnd);
    if (!himc)
        return;
    memset(&cf, 0, sizeof(cf));
    cf.dwStyle = CFS_POINT;
    cf.ptCurrentPos.x = (LONG)(w->ime_x * w->scale);
    cf.ptCurrentPos.y = (LONG)((w->ime_y + w->ime_h) * w->scale);
    ImmSetCompositionWindow(himc, &cf);
    ImmReleaseContext(w->hwnd, himc);
}

static LRESULT CALLBACK grail_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    gui_wl *w = (gui_wl *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    if (msg == WM_NCCREATE) {
        CREATESTRUCTW *cs = (CREATESTRUCTW *)lp;
        w = (gui_wl *)cs->lpCreateParams;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)w);
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    if (!w)
        return DefWindowProcW(hwnd, msg, wp, lp);

    switch (msg) {
    case WM_CLOSE: {
        gui_wl_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.kind = GUI_WL_CLOSE;
        ev.timestamp_ns = gui_wl_ticks_ns();
        w->closing = 1;
        push_ev(w, &ev);
        return 0;
    }
    case WM_GETMINMAXINFO: {
        MINMAXINFO *mmi = (MINMAXINFO *)lp;
        RECT rc = { 0, 0, (LONG)(w->min_w * w->scale + 0.5f), (LONG)(w->min_h * w->scale + 0.5f) };
        DWORD style = (DWORD)GetWindowLongW(hwnd, GWL_STYLE);
        DWORD ex = (DWORD)GetWindowLongW(hwnd, GWL_EXSTYLE);
        AdjustWindowRectEx(&rc, style, FALSE, ex);
        mmi->ptMinTrackSize.x = rc.right - rc.left;
        mmi->ptMinTrackSize.y = rc.bottom - rc.top;
        return 0;
    }
    case WM_DPICHANGED: {
        RECT *suggested = (RECT *)lp;
        UINT dpi = HIWORD(wp);
        if (dpi >= 48u && dpi <= 960u)
            w->scale = (float)dpi / 96.0f;
        if (suggested) {
            SetWindowPos(hwnd, NULL, suggested->left, suggested->top,
                         suggested->right - suggested->left,
                         suggested->bottom - suggested->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }
        return 0;
    }
    case WM_SIZE: {
        uint32_t pw = (uint32_t)LOWORD(lp);
        uint32_t ph = (uint32_t)HIWORD(lp);
        if (pw > 0u && ph > 0u) {
            gui_wl_event ev;
            w->scale = query_window_scale(hwnd);
            w->pixel_w = pw;
            w->pixel_h = ph;
            w->logical_w = (uint32_t)((float)pw / w->scale + 0.5f);
            w->logical_h = (uint32_t)((float)ph / w->scale + 0.5f);
            if (w->logical_w < 1u) w->logical_w = 1u;
            if (w->logical_h < 1u) w->logical_h = 1u;
            memset(&ev, 0, sizeof(ev));
            ev.kind = GUI_WL_RESIZE;
            ev.x = (float)w->logical_w;
            ev.y = (float)w->logical_h;
            ev.timestamp_ns = gui_wl_ticks_ns();
            push_ev(w, &ev);
        }
        return 0;
    }
    case WM_SETFOCUS:
    case WM_KILLFOCUS: {
        gui_wl_event ev;
        if (msg == WM_SETFOCUS)
            alert_clear(w);
        w->focused = (msg == WM_SETFOCUS) ? 1 : 0;
        memset(&ev, 0, sizeof(ev));
        ev.kind = GUI_WL_FOCUS;
        ev.flags = w->focused ? 1u : 0u;
        ev.timestamp_ns = gui_wl_ticks_ns();
        push_ev(w, &ev);
        return 0;
    }
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYUP: {
        int down = (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN);
        int repeat = down && ((lp & (1LL << 30)) != 0);
        uint32_t sc = (uint32_t)((lp >> 16) & 0xFF);
        int extended = ((lp >> 24) & 1) != 0;
        uint32_t hid = win_scancode_to_hid(sc, extended, wp);
        /* Let Alt+F4 close the window via DefWindowProc. */
        if (msg == WM_SYSKEYDOWN && wp == VK_F4)
            return DefWindowProcW(hwnd, msg, wp, lp);
        if (hid != 0u) {
            gui_wl_event ev;
            memset(&ev, 0, sizeof(ev));
            ev.kind = GUI_WL_KEY;
            ev.code = hid;
            ev.mods = current_mods();
            ev.flags = (down ? 1u : 0u) | (repeat ? 2u : 0u);
            ev.timestamp_ns = gui_wl_ticks_ns();
            push_ev(w, &ev);
        }
        return 0;
    }
    case WM_CHAR: {
        uint32_t ch = (uint32_t)wp;
        wchar_t units[2];
        int count = 0;
        if (ch < 0x20u || ch == 0x7Fu)
            return 0;
        if ((current_mods() & (GUI_WL_MOD_LCTRL | GUI_WL_MOD_RCTRL | GUI_WL_MOD_LSUPER | GUI_WL_MOD_RSUPER)) != 0u)
            return 0;
        if (ch >= 0xD800u && ch <= 0xDBFFu) {
            w->high_surrogate = (uint16_t)ch;
            return 0;
        }
        if (ch >= 0xDC00u && ch <= 0xDFFFu) {
            if (w->high_surrogate) {
                units[0] = (wchar_t)w->high_surrogate;
                units[1] = (wchar_t)ch;
                w->high_surrogate = 0;
                count = 2;
            } else {
                return 0;
            }
        } else {
            w->high_surrogate = 0;
            units[0] = (wchar_t)ch;
            count = 1;
        }
        {
            gui_wl_event ev;
            memset(&ev, 0, sizeof(ev));
            ev.kind = GUI_WL_TEXT;
            ev.timestamp_ns = gui_wl_ticks_ns();
            if (utf16_to_utf8(units, count, ev.text, sizeof(ev.text)) > 0u)
                push_ev(w, &ev);
        }
        return 0;
    }
    case WM_IME_STARTCOMPOSITION:
        update_ime_pos(w);
        return 0;
    case WM_IME_COMPOSITION: {
        HIMC himc = ImmGetContext(hwnd);
        if (himc) {
            if (lp & GCS_RESULTSTR) {
                LONG bytes = ImmGetCompositionStringW(himc, GCS_RESULTSTR, NULL, 0);
                if (bytes > 0) {
                    wchar_t *buf = (wchar_t *)calloc((size_t)bytes / sizeof(wchar_t) + 1u, sizeof(wchar_t));
                    if (buf) {
                        ImmGetCompositionStringW(himc, GCS_RESULTSTR, buf, (DWORD)bytes);
                        gui_wl_event ev;
                        memset(&ev, 0, sizeof(ev));
                        ev.kind = GUI_WL_TEXT;
                        ev.timestamp_ns = gui_wl_ticks_ns();
                        if (utf16_to_utf8(buf, (int)(bytes / (LONG)sizeof(wchar_t)), ev.text, sizeof(ev.text)) > 0u)
                            push_ev(w, &ev);
                        free(buf);
                    }
                }
            }
            if (lp & GCS_COMPSTR) {
                LONG bytes = ImmGetCompositionStringW(himc, GCS_COMPSTR, NULL, 0);
                gui_wl_event ev;
                memset(&ev, 0, sizeof(ev));
                ev.kind = GUI_WL_PREEDIT;
                ev.timestamp_ns = gui_wl_ticks_ns();
                if (bytes > 0) {
                    wchar_t *buf = (wchar_t *)calloc((size_t)bytes / sizeof(wchar_t) + 1u, sizeof(wchar_t));
                    if (buf) {
                        ImmGetCompositionStringW(himc, GCS_COMPSTR, buf, (DWORD)bytes);
                        size_t n = utf16_to_utf8(buf, (int)(bytes / (LONG)sizeof(wchar_t)), ev.text, sizeof(ev.text));
                        ev.preedit_start = 0;
                        ev.preedit_end = (int32_t)n;
                        free(buf);
                    }
                }
                push_ev(w, &ev);
            }
            ImmReleaseContext(hwnd, himc);
        }
        return 0;
    }
    case WM_IME_ENDCOMPOSITION: {
        gui_wl_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.kind = GUI_WL_PREEDIT;
        ev.timestamp_ns = gui_wl_ticks_ns();
        push_ev(w, &ev);
        return 0;
    }
    case WM_MOUSEMOVE: {
        gui_wl_event ev;
        if (!w->tracking_mouse) {
            TRACKMOUSEEVENT tme;
            memset(&tme, 0, sizeof(tme));
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = hwnd;
            TrackMouseEvent(&tme);
            w->tracking_mouse = 1;
        }
        w->ptr_x = (float)GET_X_LPARAM(lp) / w->scale;
        w->ptr_y = (float)GET_Y_LPARAM(lp) / w->scale;
        memset(&ev, 0, sizeof(ev));
        ev.kind = GUI_WL_POINTER_MOVE;
        ev.code = w->ptr_buttons;
        ev.mods = current_mods();
        ev.x = w->ptr_x;
        ev.y = w->ptr_y;
        ev.timestamp_ns = gui_wl_ticks_ns();
        push_ev(w, &ev);
        return 0;
    }
    case WM_MOUSELEAVE: {
        gui_wl_event ev;
        w->tracking_mouse = 0;
        memset(&ev, 0, sizeof(ev));
        ev.kind = GUI_WL_POINTER_LEAVE;
        ev.timestamp_ns = gui_wl_ticks_ns();
        push_ev(w, &ev);
        return 0;
    }
    case WM_LBUTTONDOWN: push_button(w, 1u, 1, lp); return 0;
    case WM_LBUTTONUP:   push_button(w, 1u, 0, lp); return 0;
    case WM_MBUTTONDOWN: push_button(w, 2u, 1, lp); return 0;
    case WM_MBUTTONUP:   push_button(w, 2u, 0, lp); return 0;
    case WM_RBUTTONDOWN: push_button(w, 3u, 1, lp); return 0;
    case WM_RBUTTONUP:   push_button(w, 3u, 0, lp); return 0;
    case WM_MOUSEWHEEL: {
        gui_wl_event ev;
        int16_t delta = GET_WHEEL_DELTA_WPARAM(wp);
        memset(&ev, 0, sizeof(ev));
        ev.kind = GUI_WL_POINTER_SCROLL;
        /* Wayland convention: positive y scrolls down; Win32 delta > 0 scrolls up. */
        ev.y = -(float)delta * (15.0f / (float)WHEEL_DELTA);
        ev.timestamp_ns = gui_wl_ticks_ns();
        push_ev(w, &ev);
        return 0;
    }
    case WM_MOUSEHWHEEL: {
        gui_wl_event ev;
        int16_t delta = GET_WHEEL_DELTA_WPARAM(wp);
        memset(&ev, 0, sizeof(ev));
        ev.kind = GUI_WL_POINTER_SCROLL;
        ev.x = (float)delta * (15.0f / (float)WHEEL_DELTA);
        ev.timestamp_ns = gui_wl_ticks_ns();
        push_ev(w, &ev);
        return 0;
    }
    case WM_DROPFILES: {
        HDROP drop = (HDROP)wp;
        UINT count = DragQueryFileW(drop, 0xFFFFFFFFu, NULL, 0);
        UINT i;
        for (i = 0; i < count; ++i) {
            wchar_t wpath[2048];
            if (DragQueryFileW(drop, i, wpath, (UINT)(sizeof(wpath) / sizeof(wpath[0]))) > 0u) {
                gui_wl_event ev;
                memset(&ev, 0, sizeof(ev));
                ev.kind = GUI_WL_DROP_FILE;
                ev.timestamp_ns = gui_wl_ticks_ns();
                if (utf16_to_utf8(wpath, -1, ev.text, sizeof(ev.text)) > 0u)
                    push_ev(w, &ev);
            }
        }
        DragFinish(drop);
        return 0;
    }
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            HCURSOR cur = w->hcur_default;
            if (w->cursor_shape == GUI_WL_CURSOR_TEXT) cur = w->hcur_text;
            else if (w->cursor_shape == GUI_WL_CURSOR_HAND) cur = w->hcur_hand;
            else if (w->cursor_shape == GUI_WL_CURSOR_SPLIT) cur = w->hcur_split;
            SetCursor(cur);
            return TRUE;
        }
        break;
    case WM_ERASEBKGND:
        return 1;
    case WM_GRAIL_WAKE:
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

gui_wl *gui_wl_open(const char *title, const char *app_id,
                    uint32_t width, uint32_t height,
                    uint32_t min_width, uint32_t min_height,
                    int transparent, uint32_t initial_bg_rgb)
{
    static int class_reg = 0;
    const wchar_t *cls_name = L"BorgGrailUIWindow";
    gui_wl *w;
    wchar_t *wtitle;
    RECT rc;
    DWORD style = WS_OVERLAPPEDWINDOW;
    DWORD ex_style = WS_EX_ACCEPTFILES;
    BOOL dark = TRUE;
    COLORREF cap_col;
    (void)app_id;

    enable_dpi_awareness();

    w = (gui_wl *)calloc(1, sizeof(*w));
    if (!w)
        return NULL;
    w->hinst = GetModuleHandleW(NULL);
    w->transparent = transparent;
    w->min_w = min_width ? min_width : 480u;
    w->min_h = min_height ? min_height : 360u;
    w->hcur_default = LoadCursorW(NULL, IDC_ARROW);
    w->hcur_text = LoadCursorW(NULL, IDC_IBEAM);
    w->hcur_hand = LoadCursorW(NULL, IDC_HAND);
    w->hcur_split = LoadCursorW(NULL, IDC_SIZEWE);
    InitializeCriticalSection(&w->dlg_lock);

    if (!class_reg) {
        WNDCLASSEXW wc;
        memset(&wc, 0, sizeof(wc));
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW | CS_OWNDC;
        wc.lpfnWndProc = grail_wndproc;
        wc.hInstance = w->hinst;
        wc.hIcon = load_app_icon(w->hinst, 0);
        wc.hIconSm = load_app_icon(w->hinst, 1);
        wc.hCursor = w->hcur_default;
        wc.hbrBackground = CreateSolidBrush(RGB((initial_bg_rgb >> 16) & 255u,
                                                (initial_bg_rgb >> 8) & 255u,
                                                initial_bg_rgb & 255u));
        wc.lpszClassName = cls_name;
        if (!RegisterClassExW(&wc)) {
            DeleteCriticalSection(&w->dlg_lock);
            free(w);
            return NULL;
        }
        class_reg = 1;
    }

    w->scale = query_window_scale(NULL);
    if (w->scale < 0.5f) w->scale = 1.0f;
    w->logical_w = width ? width : 960u;
    w->logical_h = height ? height : 640u;
    rc.left = 0;
    rc.top = 0;
    rc.right = (LONG)((float)w->logical_w * w->scale + 0.5f);
    rc.bottom = (LONG)((float)w->logical_h * w->scale + 0.5f);
    AdjustWindowRectEx(&rc, style, FALSE, ex_style);

    wtitle = utf8_to_utf16_alloc(title ? title : "Borg", title ? strlen(title) : 4u);
    w->hwnd = CreateWindowExW(ex_style, cls_name, wtitle ? wtitle : L"Borg", style,
                              CW_USEDEFAULT, CW_USEDEFAULT,
                              rc.right - rc.left, rc.bottom - rc.top,
                              NULL, NULL, w->hinst, w);
    free(wtitle);
    if (!w->hwnd) {
        DeleteCriticalSection(&w->dlg_lock);
        free(w);
        return NULL;
    }

    DwmSetWindowAttribute(w->hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
    cap_col = RGB((initial_bg_rgb >> 16) & 255u, (initial_bg_rgb >> 8) & 255u, initial_bg_rgb & 255u);
    DwmSetWindowAttribute(w->hwnd, DWMWA_CAPTION_COLOR, &cap_col, sizeof(cap_col));
    SendMessageW(w->hwnd, WM_SETICON, ICON_BIG, (LPARAM)load_app_icon(w->hinst, 0));
    SendMessageW(w->hwnd, WM_SETICON, ICON_SMALL, (LPARAM)load_app_icon(w->hinst, 1));

    ShowWindow(w->hwnd, SW_SHOW);
    UpdateWindow(w->hwnd);

    w->scale = query_window_scale(w->hwnd);
    GetClientRect(w->hwnd, &rc);
    w->pixel_w = (rc.right > 0) ? (uint32_t)rc.right : (uint32_t)((float)w->logical_w * w->scale);
    w->pixel_h = (rc.bottom > 0) ? (uint32_t)rc.bottom : (uint32_t)((float)w->logical_h * w->scale);
    w->logical_w = (uint32_t)((float)w->pixel_w / w->scale + 0.5f);
    w->logical_h = (uint32_t)((float)w->pixel_h / w->scale + 0.5f);
    if (w->logical_w < 1u) w->logical_w = 1u;
    if (w->logical_h < 1u) w->logical_h = 1u;
    w->focused = (GetForegroundWindow() == w->hwnd) ? 1 : 0;

    g_active = w;
    return w;
}

void gui_wl_close(gui_wl *w)
{
    if (!w)
        return;
    alert_clear(w);
    if (g_active == w)
        g_active = NULL;
    if (w->dlg_thread) {
        WaitForSingleObject(w->dlg_thread, 250);
        CloseHandle(w->dlg_thread);
        w->dlg_thread = NULL;
    }
    if (w->hwnd) {
        DestroyWindow(w->hwnd);
        w->hwnd = NULL;
    }
    DeleteCriticalSection(&w->dlg_lock);
    free(w);
}

void *gui_wl_display(const gui_wl *w) { return w ? (void *)w->hinst : NULL; }
void *gui_wl_surface(const gui_wl *w) { return w ? (void *)w->hwnd : NULL; }
uint64_t gui_wl_drm_device(const gui_wl *w) { (void)w; return 0; }
uint32_t gui_wl_logical_width(const gui_wl *w) { return w ? w->logical_w : 0u; }
uint32_t gui_wl_logical_height(const gui_wl *w) { return w ? w->logical_h : 0u; }
uint32_t gui_wl_pixel_width(const gui_wl *w) { return w ? w->pixel_w : 0u; }
uint32_t gui_wl_pixel_height(const gui_wl *w) { return w ? w->pixel_h : 0u; }
float gui_wl_scale(const gui_wl *w) { return w ? w->scale : 1.0f; }
int gui_wl_focused(const gui_wl *w) { return w ? w->focused : 0; }
gui_wl *gui_wl_active(void) { return g_active; }
float gui_wl_pointer_x(const gui_wl *w) { return w ? w->ptr_x : 0.0f; }
float gui_wl_pointer_y(const gui_wl *w) { return w ? w->ptr_y : 0.0f; }
const char *gui_wl_last_text(const gui_wl *w) { return w ? w->last_text : ""; }

void gui_wl_set_title(gui_wl *w, const char *title)
{
    wchar_t *wt;
    if (!w || !w->hwnd || !title)
        return;
    wt = utf8_to_utf16_alloc(title, strlen(title));
    if (wt) {
        SetWindowTextW(w->hwnd, wt);
        free(wt);
    }
}

void gui_wl_set_transparent(gui_wl *w, int transparent)
{
    if (w)
        w->transparent = transparent;
}

void gui_wl_set_cursor(gui_wl *w, gui_wl_cursor shape)
{
    if (!w)
        return;
    w->cursor_shape = shape;
    if (w->hwnd) {
        HCURSOR cur = w->hcur_default;
        if (shape == GUI_WL_CURSOR_TEXT) cur = w->hcur_text;
        else if (shape == GUI_WL_CURSOR_HAND) cur = w->hcur_hand;
        else if (shape == GUI_WL_CURSOR_SPLIT) cur = w->hcur_split;
        SetCursor(cur);
    }
}

void gui_wl_set_text_input(gui_wl *w, int enabled,
                           int32_t x, int32_t y, int32_t width, int32_t height)
{
    if (!w)
        return;
    w->ime_enabled = enabled;
    w->ime_x = x;
    w->ime_y = y;
    w->ime_w = width;
    w->ime_h = height;
    if (enabled)
        update_ime_pos(w);
}

size_t gui_wl_clipboard_get(gui_wl *w, char *out_buf, size_t cap)
{
    HANDLE hdata;
    const wchar_t *wstr;
    size_t n = 0;
    if (!out_buf || cap == 0)
        return 0;
    out_buf[0] = '\0';
    if (!OpenClipboard(w ? w->hwnd : NULL))
        return 0;
    hdata = GetClipboardData(CF_UNICODETEXT);
    if (hdata) {
        wstr = (const wchar_t *)GlobalLock(hdata);
        if (wstr) {
            n = utf16_to_utf8(wstr, -1, out_buf, cap);
            GlobalUnlock(hdata);
        }
    }
    CloseClipboard();
    return n;
}

static UINT png_clip_format(void)
{
    static UINT fmt = 0;
    if (!fmt)
        fmt = RegisterClipboardFormatW(L"PNG");
    return fmt;
}

int gui_wl_clipboard_has_image(const gui_wl *w)
{
    UINT pfmt = png_clip_format();
    (void)w;
    if (pfmt && IsClipboardFormatAvailable(pfmt))
        return 1;
    if (IsClipboardFormatAvailable(CF_DIB) || IsClipboardFormatAvailable(CF_DIBV5))
        return 1;
    return 0;
}

size_t gui_wl_clipboard_get_image(gui_wl *w, uint8_t *out_buf, size_t cap, int *out_is_jpeg)
{
    UINT pfmt = png_clip_format();
    size_t written = 0;
    if (out_is_jpeg)
        *out_is_jpeg = 0;
    if (!out_buf || cap < 64u)
        return 0;
    if (!OpenClipboard(w ? w->hwnd : NULL))
        return 0;

    if (pfmt && IsClipboardFormatAvailable(pfmt)) {
        HANDLE h = GetClipboardData(pfmt);
        if (h) {
            SIZE_T sz = GlobalSize(h);
            const void *ptr = GlobalLock(h);
            if (ptr && sz > 0 && sz <= cap) {
                memcpy(out_buf, ptr, sz);
                written = (size_t)sz;
            }
            if (ptr)
                GlobalUnlock(h);
        }
    }

    if (written == 0 && (IsClipboardFormatAvailable(CF_DIB) || IsClipboardFormatAvailable(CF_DIBV5))) {
        HANDLE h = GetClipboardData(CF_DIB);
        if (!h)
            h = GetClipboardData(CF_DIBV5);
        if (h) {
            SIZE_T dib_sz = GlobalSize(h);
            const uint8_t *dib = (const uint8_t *)GlobalLock(h);
            if (dib && dib_sz >= sizeof(BITMAPINFOHEADER) && (14u + dib_sz) <= cap) {
                const BITMAPINFOHEADER *bih = (const BITMAPINFOHEADER *)dib;
                uint32_t hdr_sz = bih->biSize;
                uint32_t palette = 0;
                uint32_t mask_bytes = 0;
                uint32_t bf_size = (uint32_t)(14u + dib_sz);
                uint32_t bf_off;
                if (bih->biBitCount <= 8u) {
                    uint32_t colors = bih->biClrUsed ? bih->biClrUsed : (1u << bih->biBitCount);
                    palette = colors * 4u;
                } else if (hdr_sz == sizeof(BITMAPINFOHEADER) && bih->biCompression == BI_BITFIELDS) {
                    mask_bytes = 12u;
                }
                bf_off = 14u + hdr_sz + palette + mask_bytes;
                if (bf_off <= bf_size) {
                    out_buf[0] = 'B';
                    out_buf[1] = 'M';
                    memcpy(out_buf + 2, &bf_size, 4);
                    memset(out_buf + 6, 0, 4);
                    memcpy(out_buf + 10, &bf_off, 4);
                    memcpy(out_buf + 14, dib, dib_sz);
                    written = (size_t)bf_size;
                }
            }
            if (dib)
                GlobalUnlock(h);
        }
    }

    CloseClipboard();
    return written;
}

int gui_wl_clipboard_set(gui_wl *w, const char *utf8, size_t len)
{
    wchar_t *wstr;
    size_t wlen;
    HGLOBAL hmem;
    void *dst;
    if (!utf8)
        return -1;
    wstr = utf8_to_utf16_alloc(utf8, len);
    if (!wstr)
        return -1;
    wlen = wcslen(wstr) + 1u;
    hmem = GlobalAlloc(GMEM_MOVEABLE, wlen * sizeof(wchar_t));
    if (!hmem) {
        free(wstr);
        return -1;
    }
    dst = GlobalLock(hmem);
    if (!dst) {
        GlobalFree(hmem);
        free(wstr);
        return -1;
    }
    memcpy(dst, wstr, wlen * sizeof(wchar_t));
    GlobalUnlock(hmem);
    free(wstr);

    if (!OpenClipboard(w ? w->hwnd : NULL)) {
        GlobalFree(hmem);
        return -1;
    }
    EmptyClipboard();
    if (!SetClipboardData(CF_UNICODETEXT, hmem)) {
        CloseClipboard();
        GlobalFree(hmem);
        return -1;
    }
    CloseClipboard();
    return 0;
}

int gui_wl_clipboard_set_image(gui_wl *w, const uint8_t *img, size_t img_len,
                               const char *utf8, size_t utf8_len)
{
    UINT pfmt = png_clip_format();
    HGLOBAL himg;
    HGLOBAL htxt = NULL;
    void *dst;
    if (!img || img_len == 0 || !pfmt)
        return -1;
    himg = GlobalAlloc(GMEM_MOVEABLE, img_len);
    if (!himg)
        return -1;
    dst = GlobalLock(himg);
    if (!dst) {
        GlobalFree(himg);
        return -1;
    }
    memcpy(dst, img, img_len);
    GlobalUnlock(himg);
    if (utf8 && utf8_len > 0) {
        wchar_t *wstr = utf8_to_utf16_alloc(utf8, utf8_len);
        if (wstr) {
            size_t wlen = wcslen(wstr) + 1u;
            htxt = GlobalAlloc(GMEM_MOVEABLE, wlen * sizeof(wchar_t));
            if (htxt) {
                void *tdst = GlobalLock(htxt);
                if (tdst) {
                    memcpy(tdst, wstr, wlen * sizeof(wchar_t));
                    GlobalUnlock(htxt);
                } else {
                    GlobalFree(htxt);
                    htxt = NULL;
                }
            }
            free(wstr);
        }
    }
    if (!OpenClipboard(w ? w->hwnd : NULL)) {
        GlobalFree(himg);
        if (htxt) GlobalFree(htxt);
        return -1;
    }
    EmptyClipboard();
    if (!SetClipboardData(pfmt, himg)) {
        CloseClipboard();
        GlobalFree(himg);
        if (htxt) GlobalFree(htxt);
        return -1;
    }
    if (htxt && !SetClipboardData(CF_UNICODETEXT, htxt))
        GlobalFree(htxt);
    CloseClipboard();
    return 0;
}

static void pump_messages(void)
{
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

static int pop_ev(gui_wl *w, gui_wl_event *out)
{
    if (!w || w->ev_head == w->ev_tail)
        return 0;
    *out = w->evq[w->ev_head];
    w->ev_head = (w->ev_head + 1u) & (EVQ_CAP - 1u);
    if (out->kind == GUI_WL_TEXT || out->kind == GUI_WL_PREEDIT || out->kind == GUI_WL_DROP_FILE) {
        memcpy(w->last_text, out->text, sizeof(w->last_text));
        w->last_text[sizeof(w->last_text) - 1u] = '\0';
    }
    return 1;
}

int gui_wl_poll_event(gui_wl *w, gui_wl_event *out)
{
    if (!w || !out)
        return -1;
    pump_messages();
    return pop_ev(w, out);
}

int gui_wl_peek_event(gui_wl *w, gui_wl_event *out)
{
    if (!w || !out)
        return 0;
    pump_messages();
    if (w->ev_head == w->ev_tail)
        return 0;
    *out = w->evq[w->ev_head];
    return 1;
}

int gui_wl_wait_event(gui_wl *w, gui_wl_event *out, int timeout_ms)
{
    uint64_t deadline_ns;
    if (!w || !out)
        return -1;
    pump_messages();
    if (pop_ev(w, out))
        return 1;
    if (timeout_ms == 0)
        return 0;
    deadline_ns = (timeout_ms > 0) ? (gui_wl_ticks_ns() + (uint64_t)timeout_ms * 1000000ULL) : 0ULL;
    for (;;) {
        DWORD wait_ms = INFINITE;
        if (timeout_ms > 0) {
            uint64_t now = gui_wl_ticks_ns();
            if (now >= deadline_ns)
                return 0;
            wait_ms = (DWORD)((deadline_ns - now + 999999ULL) / 1000000ULL);
            if (wait_ms == 0) wait_ms = 1;
        }
        MsgWaitForMultipleObjects(0, NULL, FALSE, wait_ms, QS_ALLINPUT);
        pump_messages();
        if (pop_ev(w, out))
            return 1;
        if (timeout_ms > 0 && gui_wl_ticks_ns() >= deadline_ns)
            return 0;
    }
}

static DWORD WINAPI file_dialog_thread(LPVOID param)
{
    gui_wl *w = (gui_wl *)param;
    wchar_t *file_buf = (wchar_t *)calloc(16384, sizeof(wchar_t));
    OPENFILENAMEW ofn;
    BOOL ok = FALSE;
    memset(&ofn, 0, sizeof(ofn));
    if (file_buf) {
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = w->hwnd;
        ofn.lpstrFilter = L"All Files (*.*)\0*.*\0Images (*.png;*.jpg;*.jpeg;*.webp;*.gif;*.bmp)\0*.png;*.jpg;*.jpeg;*.webp;*.gif;*.bmp\0\0";
        ofn.lpstrFile = file_buf;
        ofn.nMaxFile = 16384;
        ofn.lpstrTitle = L"Attach files";
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_ALLOWMULTISELECT | OFN_EXPLORER;
        ok = GetOpenFileNameW(&ofn);
    }

    EnterCriticalSection(&w->dlg_lock);
    w->dlg_path[0] = '\0';
    if (ok && file_buf && file_buf[0] != L'\0') {
        size_t first_len = wcslen(file_buf);
        if (file_buf[first_len + 1] == L'\0') {
            utf16_to_utf8(file_buf, -1, w->dlg_path, sizeof(w->dlg_path));
        } else {
            char dir_u8[4096];
            char name_u8[2048];
            size_t used = 0;
            utf16_to_utf8(file_buf, -1, dir_u8, sizeof(dir_u8));
            size_t dlen = strlen(dir_u8);
            int has_sep = (dlen > 0 && (dir_u8[dlen - 1] == '\\' || dir_u8[dlen - 1] == '/'));
            const wchar_t *p = file_buf + first_len + 1;
            while (*p) {
                size_t nlen_w = wcslen(p);
                utf16_to_utf8(p, -1, name_u8, sizeof(name_u8));
                size_t nlen = strlen(name_u8);
                size_t need = (used ? 1u : 0u) + dlen + (has_sep ? 0u : 1u) + nlen + 1u;
                if (used + need > sizeof(w->dlg_path)) break;
                if (used > 0) w->dlg_path[used++] = '\n';
                memcpy(w->dlg_path + used, dir_u8, dlen);
                used += dlen;
                if (!has_sep) w->dlg_path[used++] = '\\';
                memcpy(w->dlg_path + used, name_u8, nlen);
                used += nlen;
                w->dlg_path[used] = '\0';
                p += nlen_w + 1;
            }
        }
    }
    w->dlg_state = 2;
    LeaveCriticalSection(&w->dlg_lock);
    free(file_buf);

    if (w->hwnd)
        PostMessageW(w->hwnd, WM_GRAIL_WAKE, 0, 0);
    return 0;
}

int gui_wl_open_file_dialog(gui_wl *w)
{
    HANDLE th;
    if (!w)
        return -1;
    EnterCriticalSection(&w->dlg_lock);
    if (w->dlg_state == 1) {
        LeaveCriticalSection(&w->dlg_lock);
        return 0;
    }
    if (w->dlg_thread) {
        CloseHandle(w->dlg_thread);
        w->dlg_thread = NULL;
    }
    w->dlg_path[0] = '\0';
    w->dlg_state = 1;
    LeaveCriticalSection(&w->dlg_lock);

    th = CreateThread(NULL, 0, file_dialog_thread, w, 0, NULL);
    if (!th) {
        EnterCriticalSection(&w->dlg_lock);
        w->dlg_state = 0;
        LeaveCriticalSection(&w->dlg_lock);
        return -1;
    }
    w->dlg_thread = th;
    return 0;
}

int gui_wl_poll_file_dialog(gui_wl *w, char *out_path, size_t cap)
{
    int ret = 0;
    if (!w)
        return 0;
    EnterCriticalSection(&w->dlg_lock);
    if (w->dlg_state == 2) {
        size_t len = strlen(w->dlg_path);
        w->dlg_state = 0;
        if (len == 0u) {
            if (out_path && cap > 0u) out_path[0] = '\0';
            ret = 1;
        } else if (out_path && cap > 0u) {
            size_t cp = (len < cap - 1u) ? len : (cap - 1u);
            memcpy(out_path, w->dlg_path, cp);
            out_path[cp] = '\0';
            ret = (int)cp + 1;
        } else {
            ret = 1;
        }
    }
    LeaveCriticalSection(&w->dlg_lock);
    if (ret != 0 && w->dlg_thread) {
        CloseHandle(w->dlg_thread);
        w->dlg_thread = NULL;
    }
    return ret;
}

uint64_t gui_wl_exe_stamp(void)
{
    wchar_t path[2048];
    WIN32_FILE_ATTRIBUTE_DATA fad;
    uint64_t h, sz, mt;
    DWORD n = GetModuleFileNameW(NULL, path, (DWORD)(sizeof(path) / sizeof(path[0])));
    if (n == 0u || n >= (DWORD)(sizeof(path) / sizeof(path[0])))
        return 0;
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fad))
        return 0;
    sz = ((uint64_t)fad.nFileSizeHigh << 32) | (uint64_t)fad.nFileSizeLow;
    if (sz < 65536ULL)
        return 0;
    mt = ((uint64_t)fad.ftLastWriteTime.dwHighDateTime << 32) | (uint64_t)fad.ftLastWriteTime.dwLowDateTime;
    h = 14695981039346656037ULL;
    h = (h ^ sz) * 1099511628211ULL;
    h = (h ^ mt) * 1099511628211ULL;
    return h ? h : 1ULL;
}

void gui_wl_reexec(const char *restore_path)
{
    wchar_t path[2048];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    DWORD n = GetModuleFileNameW(NULL, path, (DWORD)(sizeof(path) / sizeof(path[0])));
    if (n == 0u || n >= (DWORD)(sizeof(path) / sizeof(path[0])))
        return;
    if (restore_path && restore_path[0]) {
        wchar_t *wr = utf8_to_utf16_alloc(restore_path, strlen(restore_path));
        if (wr) {
            SetEnvironmentVariableW(L"BORG_UI_RESTORE", wr);
            free(wr);
        }
    }
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    if (CreateProcessW(path, NULL, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        ExitProcess(0);
    }
}
