/* grail_phone.h - what the Android and iOS window layers share: the event queue, touch as clicks and
 * momentum scrolling, and a system text field's edits as the UI's own keys and text.
 *
 * The UI runs on a thread of its own; the system's thread writes events. */
#ifndef GRAIL_PHONE_H
#define GRAIL_PHONE_H

#include "grail_wl.h"

#include <stddef.h>
#include <stdint.h>

#define PHONE_QUEUE 1024u
#define PHONE_SAMPLES 24u
/* Flags of a finger's GUI_WL_POINTER_SCROLL, and of events that never merge with the one before. */
#define PHONE_END (1u << 3)
#define PHONE_DRAG (1u << 4)
#define PHONE_CANCEL (1u << 5) /* combined with END when the system took the gesture */
#define PHONE_ONCE (1u << 8)

struct gui_wl {
    void *platform;
    void *surface;              /* the native window or layer; NULL without one */
    float scale;
    float inset[4];             /* left, top, right, bottom the system covers, in pixels */
    float pending_inset[4];     /* pushed asynchronously by OS inset listener */
    int insets_dirty;
    uint32_t generation;        /* counts surfaces */
    int focused, closed, resumed, net_changed, text_input;
    uint64_t bg_ms;
    /* The gesture. */
    float x, y, down_x, down_y; /* logical */
    int pressed, scrolling, selecting, caught;
    uint64_t down_ns;
    uint64_t last_tap_ns;
    float last_tap_x, last_tap_y;
    uint32_t tap_count;
    struct { float x, y; uint64_t at; } sample[PHONE_SAMPLES];
    uint32_t samples;
    float fling_s, fling_x, fling_y, fling_done; /* how long, how far, the part travelled */
    uint64_t fling_ns;
    uint64_t fling_step_ns;
    float apart;                /* a pinch's fingers; 0 without one */
    /* The queue. */
    gui_wl_event queue[PHONE_QUEUE];
    uint32_t head, count;
    uint64_t taken_ns;          /* when an event was last handed out */
    char last_text[512];
};

extern struct gui_wl phone_window;

/* The platform: runs the system's work for up to timeout_ms (-1: until there is some), and wakes
 * a UI thread waiting in it. */
void phone_pump(gui_wl *w, int timeout_ms);
void phone_wake(gui_wl *w);
uint64_t phone_boottime_ms(void);
void phone_resumed(gui_wl *w);
void phone_resumed_ms(gui_wl *w, uint64_t bg_ms);
void phone_net_changed(gui_wl *w);
/* The platform: shows its photo picker, then calls phone_picked with a PNG or JPEG file the app may
 * read, or NULL. */
void phone_pick(gui_wl *w);
void phone_picked(gui_wl *w, const char *path);
/* The platform: native speech recognition (SpeechRecognizer on Android, SFSpeechRecognizer on iOS). */
void phone_dictate_start(gui_wl *w);
void phone_dictate_stop(gui_wl *w);
void phone_dictate_cancel(gui_wl *w);
void phone_dictate_state(gui_wl *w, int state);
void phone_dictate_done(gui_wl *w, const char *text, const char *err);
/* The platform: native push token (provider: 1 = APNs, 2 = FCM). */
void phone_push_token(gui_wl *w, int provider, const char *token);

void phone_event(gui_wl *w, uint32_t kind, uint32_t code, uint32_t flags, float x, float y, const char *text);
void phone_down(gui_wl *w, float x, float y, uint64_t at_ns);
void phone_move(gui_wl *w, float x, float y, uint64_t at_ns, int up);
/* A position the system batched into the next move. */
void phone_history(gui_wl *w, float x, float y, uint64_t at_ns);
void phone_cancel(gui_wl *w);
void phone_pinch(gui_wl *w, float x, float y, float apart, int phase);
/* A text field's edit: remove this many characters before the caret, then insert. */
void phone_edit(gui_wl *w, int backspaces, const char *utf8);
/* A key as a USB HID scancode, pressed and released. */
void phone_key(gui_wl *w, uint32_t hid);

#endif
