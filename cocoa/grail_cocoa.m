/* grail_cocoa.m - Pure native macOS Cocoa + CAMetalLayer platform layer for grail-ui (zero SDL).
 * Implements the exact gui_wl_* ABI from wayland/grail_wl.h on macOS under ARC (-fobjc-arc). */
#import <Cocoa/Cocoa.h>
#import <QuartzCore/CAMetalLayer.h>
#import <Metal/Metal.h>
#import <Carbon/Carbon.h>
#include <mach/mach_time.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#include "../wayland/grail_wl.h"

#define EVQ_CAP 512u

@class GrailWindowDelegate;

@interface GrailMetalView : NSView <NSTextInputClient>
@property (nonatomic, assign) gui_wl *owner;
@property (nonatomic, strong) NSTrackingArea *trackingArea;
@end

@interface GrailObjState : NSObject
@property (nonatomic, strong) NSWindow *window;
@property (nonatomic, strong) GrailMetalView *view;
@property (nonatomic, strong) GrailWindowDelegate *delegate;
@property (nonatomic, strong) NSVisualEffectView *vibrancy;
@property (nonatomic, strong) CAMetalLayer *metalLayer;
@property (nonatomic, copy) NSString *markedText;
@end

@implementation GrailObjState
@end

struct gui_wl {
    void *objc; /* CFBridgingRetain(GrailObjState *) */

    int transparent;
    int focused;
    int closing;

    uint32_t logical_w, logical_h;
    uint32_t pixel_w, pixel_h;
    float scale;

    float ptr_x, ptr_y;
    uint32_t ptr_buttons;
    uint32_t mods;
    gui_wl_cursor cursor_shape;

    int ime_enabled;
    int32_t ime_x, ime_y, ime_w, ime_h;
    NSRange marked_range;
    NSRange selected_range;

    gui_wl_event evq[EVQ_CAP];
    uint32_t ev_head, ev_tail;
    char last_text[512];

    int dlg_state; /* 0 = idle, 1 = open, 2 = done */
    char dlg_path[16384];
};

static inline GrailObjState *wl_obj(const gui_wl *w)
{
    return (w && w->objc) ? (__bridge GrailObjState *)w->objc : nil;
}

static gui_wl *g_active = NULL;
static mach_timebase_info_data_t g_tb = {0, 0};

uint64_t gui_wl_ticks_ns(void)
{
    uint64_t t;
    if (g_tb.denom == 0)
        mach_timebase_info(&g_tb);
    t = mach_absolute_time();
    if (g_tb.numer == g_tb.denom)
        return t;
    return (uint64_t)((__uint128_t)t * g_tb.numer / g_tb.denom);
}

static uint32_t cocoa_mods_to_wl(NSEventModifierFlags flags)
{
    uint32_t m = 0;
    if (flags & NSEventModifierFlagShift)   m |= GUI_WL_MOD_LSHIFT;
    if (flags & NSEventModifierFlagControl) m |= GUI_WL_MOD_LCTRL;
    if (flags & NSEventModifierFlagOption)  m |= GUI_WL_MOD_LALT;
    if (flags & NSEventModifierFlagCommand) m |= GUI_WL_MOD_LCTRL;
    return m;
}

static uint32_t mac_keycode_to_hid(unsigned short kc)
{
    switch (kc) {
    case kVK_ANSI_A: return 4;
    case kVK_ANSI_B: return 5;
    case kVK_ANSI_C: return 6;
    case kVK_ANSI_D: return 7;
    case kVK_ANSI_E: return 8;
    case kVK_ANSI_F: return 9;
    case kVK_ANSI_G: return 10;
    case kVK_ANSI_H: return 11;
    case kVK_ANSI_I: return 12;
    case kVK_ANSI_J: return 13;
    case kVK_ANSI_K: return 14;
    case kVK_ANSI_L: return 15;
    case kVK_ANSI_M: return 16;
    case kVK_ANSI_N: return 17;
    case kVK_ANSI_O: return 18;
    case kVK_ANSI_P: return 19;
    case kVK_ANSI_Q: return 20;
    case kVK_ANSI_R: return 21;
    case kVK_ANSI_S: return 22;
    case kVK_ANSI_T: return 23;
    case kVK_ANSI_U: return 24;
    case kVK_ANSI_V: return 25;
    case kVK_ANSI_W: return 26;
    case kVK_ANSI_X: return 27;
    case kVK_ANSI_Y: return 28;
    case kVK_ANSI_Z: return 29;
    case kVK_ANSI_1: return 30;
    case kVK_ANSI_2: return 31;
    case kVK_ANSI_3: return 32;
    case kVK_ANSI_4: return 33;
    case kVK_ANSI_5: return 34;
    case kVK_ANSI_6: return 35;
    case kVK_ANSI_7: return 36;
    case kVK_ANSI_8: return 37;
    case kVK_ANSI_9: return 38;
    case kVK_ANSI_0: return 39;
    case kVK_Return: return 40;
    case kVK_Escape: return 41;
    case kVK_Delete: return 42;        /* Backspace */
    case kVK_Tab: return 43;
    case kVK_Space: return 44;
    case kVK_ANSI_Minus: return 45;
    case kVK_ANSI_Equal: return 46;
    case kVK_ANSI_LeftBracket: return 47;
    case kVK_ANSI_RightBracket: return 48;
    case kVK_ANSI_Backslash: return 49;
    case kVK_ANSI_Semicolon: return 51;
    case kVK_ANSI_Quote: return 52;
    case kVK_ANSI_Grave: return 53;
    case kVK_ANSI_Comma: return 54;
    case kVK_ANSI_Period: return 55;
    case kVK_ANSI_Slash: return 56;
    case kVK_CapsLock: return 57;
    case kVK_F1: return 58;
    case kVK_F2: return 59;
    case kVK_F3: return 60;
    case kVK_F4: return 61;
    case kVK_F5: return 62;
    case kVK_F6: return 63;
    case kVK_F7: return 64;
    case kVK_F8: return 65;
    case kVK_F9: return 66;
    case kVK_F10: return 67;
    case kVK_F11: return 68;
    case kVK_F12: return 69;
    case kVK_Home: return 74;
    case kVK_PageUp: return 75;
    case kVK_ForwardDelete: return 76; /* Delete */
    case kVK_End: return 77;
    case kVK_PageDown: return 78;
    case kVK_RightArrow: return 79;
    case kVK_LeftArrow: return 80;
    case kVK_DownArrow: return 81;
    case kVK_UpArrow: return 82;
    case kVK_ANSI_KeypadDivide: return 84;
    case kVK_ANSI_KeypadMultiply: return 85;
    case kVK_ANSI_KeypadMinus: return 86;
    case kVK_ANSI_KeypadPlus: return 87;
    case kVK_ANSI_KeypadEnter: return 88;
    case kVK_ANSI_Keypad1: return 89;
    case kVK_ANSI_Keypad2: return 90;
    case kVK_ANSI_Keypad3: return 91;
    case kVK_ANSI_Keypad4: return 92;
    case kVK_ANSI_Keypad5: return 93;
    case kVK_ANSI_Keypad6: return 94;
    case kVK_ANSI_Keypad7: return 95;
    case kVK_ANSI_Keypad8: return 96;
    case kVK_ANSI_Keypad9: return 97;
    case kVK_ANSI_Keypad0: return 98;
    case kVK_ANSI_KeypadDecimal: return 99;
    case kVK_ISO_Section: return 100;
    case kVK_Control: return 224;
    case kVK_Shift: return 225;
    case kVK_Option: return 226;
    case kVK_Command: return 227;
    case kVK_RightControl: return 228;
    case kVK_RightShift: return 229;
    case kVK_RightOption: return 230;
    case kVK_RightCommand: return 231;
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

static void sync_drawable_size(gui_wl *w, int emit_resize)
{
    GrailObjState *st = wl_obj(w);
    NSRect bounds;
    CGFloat sc;
    uint32_t lw, lh, pw, ph;
    if (!w || !st || !st.view || !st.window)
        return;
    bounds = [st.view bounds];
    sc = [st.window backingScaleFactor];
    if (sc < 0.5) sc = 1.0;
    lw = (bounds.size.width > 1.0) ? (uint32_t)(bounds.size.width + 0.5) : 1u;
    lh = (bounds.size.height > 1.0) ? (uint32_t)(bounds.size.height + 0.5) : 1u;
    pw = (uint32_t)(bounds.size.width * sc + 0.5);
    ph = (uint32_t)(bounds.size.height * sc + 0.5);
    if (pw < 1u) pw = 1u;
    if (ph < 1u) ph = 1u;

    w->scale = (float)sc;
    w->logical_w = lw;
    w->logical_h = lh;
    w->pixel_w = pw;
    w->pixel_h = ph;
    if (st.metalLayer) {
        st.metalLayer.contentsScale = sc;
        st.metalLayer.drawableSize = CGSizeMake((CGFloat)pw, (CGFloat)ph);
    }
    if (emit_resize) {
        gui_wl_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.kind = GUI_WL_RESIZE;
        ev.x = (float)lw;
        ev.y = (float)lh;
        ev.timestamp_ns = gui_wl_ticks_ns();
        push_ev(w, &ev);
    }
}

@interface GrailWindowDelegate : NSObject <NSWindowDelegate>
@property (nonatomic, assign) gui_wl *owner;
@end

@implementation GrailWindowDelegate
- (BOOL)windowShouldClose:(NSWindow *)sender
{
    (void)sender;
    if (self.owner) {
        gui_wl_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.kind = GUI_WL_CLOSE;
        ev.timestamp_ns = gui_wl_ticks_ns();
        self.owner->closing = 1;
        push_ev(self.owner, &ev);
    }
    return NO;
}

- (void)windowDidResize:(NSNotification *)note
{
    (void)note;
    if (self.owner)
        sync_drawable_size(self.owner, 1);
}

- (void)windowDidChangeBackingProperties:(NSNotification *)note
{
    (void)note;
    if (self.owner)
        sync_drawable_size(self.owner, 1);
}

- (void)windowDidBecomeKey:(NSNotification *)note
{
    (void)note;
    if (self.owner) {
        gui_wl_event ev;
        self.owner->focused = 1;
        memset(&ev, 0, sizeof(ev));
        ev.kind = GUI_WL_FOCUS;
        ev.flags = 1u;
        ev.timestamp_ns = gui_wl_ticks_ns();
        push_ev(self.owner, &ev);
    }
}

- (void)windowDidResignKey:(NSNotification *)note
{
    (void)note;
    if (self.owner) {
        gui_wl_event ev;
        self.owner->focused = 0;
        memset(&ev, 0, sizeof(ev));
        ev.kind = GUI_WL_FOCUS;
        ev.flags = 0u;
        ev.timestamp_ns = gui_wl_ticks_ns();
        push_ev(self.owner, &ev);
    }
}
@end

@implementation GrailMetalView

- (CALayer *)makeBackingLayer
{
    CAMetalLayer *layer = [CAMetalLayer layer];
    layer.device = MTLCreateSystemDefaultDevice();
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.framebufferOnly = NO;
    return layer;
}

- (BOOL)wantsUpdateLayer { return YES; }
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)canBecomeKeyView { return YES; }

- (void)updateTrackingAreas
{
    [super updateTrackingAreas];
    if (self.trackingArea)
        [self removeTrackingArea:self.trackingArea];
    self.trackingArea = [[NSTrackingArea alloc]
        initWithRect:self.bounds
             options:(NSTrackingMouseMoved | NSTrackingMouseEnteredAndExited |
                      NSTrackingActiveAlways | NSTrackingInVisibleRect)
               owner:self
            userInfo:nil];
    [self addTrackingArea:self.trackingArea];
}

- (NSPoint)logicalPointFromEvent:(NSEvent *)event
{
    NSPoint p = [self convertPoint:[event locationInWindow] fromView:nil];
    CGFloat h = self.bounds.size.height;
    return NSMakePoint(p.x, h - p.y);
}

- (void)emitPointerMove:(NSEvent *)event
{
    gui_wl *w = self.owner;
    if (!w) return;
    NSPoint p = [self logicalPointFromEvent:event];
    w->ptr_x = (float)p.x;
    w->ptr_y = (float)p.y;
    w->mods = cocoa_mods_to_wl([event modifierFlags]);
    gui_wl_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = GUI_WL_POINTER_MOVE;
    ev.code = w->ptr_buttons;
    ev.mods = w->mods;
    ev.x = w->ptr_x;
    ev.y = w->ptr_y;
    ev.timestamp_ns = gui_wl_ticks_ns();
    push_ev(w, &ev);
}

- (void)emitPointerButton:(NSEvent *)event button:(uint32_t)btn down:(int)down
{
    gui_wl *w = self.owner;
    if (!w) return;
    NSPoint p = [self logicalPointFromEvent:event];
    uint32_t clicks = down ? (uint32_t)([event clickCount] > 0 ? [event clickCount] : 1) : 1u;
    if (clicks > 3u) clicks = 3u;
    w->ptr_x = (float)p.x;
    w->ptr_y = (float)p.y;
    w->mods = cocoa_mods_to_wl([event modifierFlags]);
    if (down) w->ptr_buttons |= (1u << (btn - 1u));
    else w->ptr_buttons &= ~(1u << (btn - 1u));
    gui_wl_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = GUI_WL_POINTER_BUTTON;
    ev.code = btn | (clicks << 16);
    ev.mods = w->mods;
    ev.flags = down ? 1u : 0u;
    ev.x = w->ptr_x;
    ev.y = w->ptr_y;
    ev.timestamp_ns = gui_wl_ticks_ns();
    push_ev(w, &ev);
}

- (void)mouseMoved:(NSEvent *)event        { [self emitPointerMove:event]; }
- (void)mouseDragged:(NSEvent *)event      { [self emitPointerMove:event]; }
- (void)rightMouseDragged:(NSEvent *)event { [self emitPointerMove:event]; }
- (void)otherMouseDragged:(NSEvent *)event { [self emitPointerMove:event]; }

- (void)mouseDown:(NSEvent *)event      { [self emitPointerButton:event button:1u down:1]; }
- (void)mouseUp:(NSEvent *)event        { [self emitPointerButton:event button:1u down:0]; }
- (void)rightMouseDown:(NSEvent *)event { [self emitPointerButton:event button:3u down:1]; }
- (void)rightMouseUp:(NSEvent *)event   { [self emitPointerButton:event button:3u down:0]; }
- (void)otherMouseDown:(NSEvent *)event { [self emitPointerButton:event button:2u down:1]; }
- (void)otherMouseUp:(NSEvent *)event   { [self emitPointerButton:event button:2u down:0]; }

- (void)mouseExited:(NSEvent *)event
{
    (void)event;
    gui_wl *w = self.owner;
    if (!w) return;
    gui_wl_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = GUI_WL_POINTER_LEAVE;
    ev.timestamp_ns = gui_wl_ticks_ns();
    push_ev(w, &ev);
}

- (void)scrollWheel:(NSEvent *)event
{
    gui_wl *w = self.owner;
    if (!w) return;
    gui_wl_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = GUI_WL_POINTER_SCROLL;
    if ([event hasPreciseScrollingDeltas]) {
        ev.x = -(float)[event scrollingDeltaX];
        ev.y = -(float)[event scrollingDeltaY];
        ev.flags = 4u; /* is_finger */
    } else {
        ev.x = -(float)[event scrollingDeltaX] * 15.0f;
        ev.y = -(float)[event scrollingDeltaY] * 15.0f;
        ev.flags = 0u;
    }
    if ([event phase] == NSEventPhaseEnded || [event momentumPhase] == NSEventPhaseEnded)
        ev.flags |= 8u;
    ev.timestamp_ns = gui_wl_ticks_ns();
    if (ev.x != 0.0f || ev.y != 0.0f)
        push_ev(w, &ev);
}

- (void)flagsChanged:(NSEvent *)event
{
    gui_wl *w = self.owner;
    if (!w) return;
    w->mods = cocoa_mods_to_wl([event modifierFlags]);
}

- (void)keyDown:(NSEvent *)event
{
    gui_wl *w = self.owner;
    if (!w) return;
    uint32_t hid = mac_keycode_to_hid([event keyCode]);
    w->mods = cocoa_mods_to_wl([event modifierFlags]);
    if (([event modifierFlags] & NSEventModifierFlagCommand) &&
        ([event keyCode] == kVK_ANSI_Q || [event keyCode] == kVK_ANSI_W)) {
        [[self window] performClose:nil];
        return;
    }
    /* While composing, keys belong to the input method. */
    if (hid != 0u && ![self hasMarkedText]) {
        gui_wl_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.kind = GUI_WL_KEY;
        ev.code = hid;
        ev.mods = w->mods;
        ev.flags = 1u | ([event isARepeat] ? 2u : 0u);
        ev.timestamp_ns = gui_wl_ticks_ns();
        push_ev(w, &ev);
    }
    if ((w->mods & (GUI_WL_MOD_LCTRL | GUI_WL_MOD_RCTRL | GUI_WL_MOD_LSUPER | GUI_WL_MOD_RSUPER)) == 0u) {
        [self interpretKeyEvents:@[event]];
    }
}

- (void)keyUp:(NSEvent *)event
{
    gui_wl *w = self.owner;
    if (!w) return;
    uint32_t hid = mac_keycode_to_hid([event keyCode]);
    w->mods = cocoa_mods_to_wl([event modifierFlags]);
    if (hid != 0u) {
        gui_wl_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.kind = GUI_WL_KEY;
        ev.code = hid;
        ev.mods = w->mods;
        ev.flags = 0u;
        ev.timestamp_ns = gui_wl_ticks_ns();
        push_ev(w, &ev);
    }
}

/* NSTextInputClient */
- (void)doCommandBySelector:(SEL)selector { (void)selector; }

- (void)insertText:(id)string replacementRange:(NSRange)replacementRange
{
    (void)replacementRange;
    gui_wl *w = self.owner;
    GrailObjState *st = wl_obj(w);
    if (!w || !st) return;
    NSString *s = [string isKindOfClass:[NSAttributedString class]] ? [(NSAttributedString *)string string] : (NSString *)string;
    st.markedText = nil;
    w->marked_range = NSMakeRange(NSNotFound, 0);
    if (!s || [s length] == 0) return;
    const char *utf8 = [s UTF8String];
    if (!utf8 || (unsigned char)utf8[0] < 0x20u || (unsigned char)utf8[0] == 0x7Fu)
        return;
    gui_wl_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = GUI_WL_TEXT;
    ev.timestamp_ns = gui_wl_ticks_ns();
    snprintf(ev.text, sizeof(ev.text), "%s", utf8);
    push_ev(w, &ev);
}

- (void)setMarkedText:(id)string selectedRange:(NSRange)selectedRange replacementRange:(NSRange)replacementRange
{
    (void)replacementRange;
    gui_wl *w = self.owner;
    GrailObjState *st = wl_obj(w);
    if (!w || !st) return;
    NSString *s = [string isKindOfClass:[NSAttributedString class]] ? [(NSAttributedString *)string string] : (NSString *)string;
    st.markedText = s ? [s copy] : nil;
    w->marked_range = (s && [s length] > 0) ? NSMakeRange(0, [s length]) : NSMakeRange(NSNotFound, 0);
    w->selected_range = selectedRange;
    gui_wl_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = GUI_WL_PREEDIT;
    ev.timestamp_ns = gui_wl_ticks_ns();
    if (s && [s length] > 0) {
        const char *utf8 = [s UTF8String];
        if (utf8) {
            snprintf(ev.text, sizeof(ev.text), "%s", utf8);
            ev.preedit_start = 0;
            ev.preedit_end = (int32_t)strlen(ev.text);
        }
    }
    push_ev(w, &ev);
}

- (void)unmarkText
{
    gui_wl *w = self.owner;
    GrailObjState *st = wl_obj(w);
    if (!w || !st) return;
    st.markedText = nil;
    w->marked_range = NSMakeRange(NSNotFound, 0);
    gui_wl_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = GUI_WL_PREEDIT;
    ev.timestamp_ns = gui_wl_ticks_ns();
    push_ev(w, &ev);
}

- (BOOL)hasMarkedText
{
    GrailObjState *st = wl_obj(self.owner);
    return st && st.markedText != nil && [st.markedText length] > 0;
}

- (NSRange)markedRange
{
    return self.owner ? self.owner->marked_range : NSMakeRange(NSNotFound, 0);
}

- (NSRange)selectedRange
{
    return self.owner ? self.owner->selected_range : NSMakeRange(0, 0);
}

- (NSArray<NSAttributedStringKey> *)validAttributesForMarkedText { return @[]; }

- (nullable NSAttributedString *)attributedSubstringForProposedRange:(NSRange)range actualRange:(nullable NSRangePointer)actualRange
{
    (void)range; (void)actualRange;
    return nil;
}

- (NSUInteger)characterIndexForPoint:(NSPoint)point { (void)point; return 0; }

- (NSRect)firstRectForCharacterRange:(NSRange)range actualRange:(nullable NSRangePointer)actualRange
{
    (void)range; (void)actualRange;
    gui_wl *w = self.owner;
    GrailObjState *st = wl_obj(w);
    if (!w || !st || !st.window) return NSZeroRect;
    CGFloat h = self.bounds.size.height;
    NSRect local = NSMakeRect((CGFloat)w->ime_x, h - (CGFloat)(w->ime_y + w->ime_h),
                              (CGFloat)(w->ime_w > 1 ? w->ime_w : 2),
                              (CGFloat)(w->ime_h > 1 ? w->ime_h : 20));
    NSRect win_rect = [self convertRect:local toView:nil];
    return [st.window convertRectToScreen:win_rect];
}

/* Drag and drop files */
- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)sender
{
    (void)sender;
    return NSDragOperationCopy;
}

- (BOOL)performDragOperation:(id<NSDraggingInfo>)sender
{
    gui_wl *w = self.owner;
    if (!w) return NO;
    NSPasteboard *pb = [sender draggingPasteboard];
    NSArray<NSURL *> *urls = [pb readObjectsForClasses:@[[NSURL class]]
                                               options:@{NSPasteboardURLReadingFileURLsOnlyKey: @YES}];
    for (NSURL *url in urls) {
        const char *p = [[url path] UTF8String];
        if (p && p[0]) {
            gui_wl_event ev;
            memset(&ev, 0, sizeof(ev));
            ev.kind = GUI_WL_DROP_FILE;
            ev.timestamp_ns = gui_wl_ticks_ns();
            snprintf(ev.text, sizeof(ev.text), "%s", p);
            push_ev(w, &ev);
        }
    }
    return [urls count] > 0;
}
@end

static void grail_cocoa_apply_app_icon(void)
{
    static int applied = 0;
    if (applied) return;
    applied = 1;
    NSImage *img = nil;
    unsigned long sect_sz = 0;
    uint8_t *sect = getsectiondata(&_mh_execute_header, "__DATA", "__app_icon", &sect_sz);
    if (sect && sect_sz > 0) {
        NSData *data = [NSData dataWithBytesNoCopy:sect length:(NSUInteger)sect_sz freeWhenDone:NO];
        if (data) img = [[NSImage alloc] initWithData:data];
    }
    if (!img) {
        NSBundle *mb = [NSBundle mainBundle];
        NSString *res = [mb pathForResource:@"Borg" ofType:@"icns"];
        if (!res) res = [mb pathForResource:@"borg-icon" ofType:@"png"];
        if (res) img = [[NSImage alloc] initWithContentsOfFile:res];
    }
    if (!img) {
        char exe_buf[4096];
        uint32_t exe_sz = (uint32_t)sizeof(exe_buf);
        if (_NSGetExecutablePath(exe_buf, &exe_sz) == 0) {
            NSString *exe_path = [[NSString stringWithUTF8String:exe_buf] stringByResolvingSymlinksInPath];
            NSString *dir = [exe_path stringByDeletingLastPathComponent];
            NSArray<NSString *> *cands = @[
                [dir stringByAppendingPathComponent:@"../share/borg/Borg.icns"],
                [dir stringByAppendingPathComponent:@"../share/borg/borg-icon.png"],
                [dir stringByAppendingPathComponent:@"../../assets/borg-logo-macos.png"],
                [dir stringByAppendingPathComponent:@"../../assets/borg-logo-solid.png"],
            ];
            for (NSString *cand in cands) {
                NSString *p = [cand stringByStandardizingPath];
                if ([[NSFileManager defaultManager] fileExistsAtPath:p]) {
                    img = [[NSImage alloc] initWithContentsOfFile:p];
                    if (img) break;
                }
            }
        }
    }
    if (img) {
        [NSApp setApplicationIconImage:img];
    }
}

gui_wl *gui_wl_open(const char *title, const char *app_id,
                    uint32_t width, uint32_t height,
                    uint32_t min_width, uint32_t min_height,
                    int transparent, uint32_t initial_bg_rgb)
{
    (void)app_id;
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        grail_cocoa_apply_app_icon();

        gui_wl *w = (gui_wl *)calloc(1, sizeof(*w));
        if (!w) return NULL;
        w->transparent = transparent;
        w->marked_range = NSMakeRange(NSNotFound, 0);

        NSRect frame = NSMakeRect(0, 0, width ? width : 960u, height ? height : 640u);
        NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                  NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;
        NSWindow *win = [[NSWindow alloc] initWithContentRect:frame
                                                    styleMask:style
                                                      backing:NSBackingStoreBuffered
                                                        defer:NO];
        if (!win) {
            free(w);
            return NULL;
        }
        [win setReleasedWhenClosed:NO]; /* ARC owns it */
        [win setAppearance:[NSAppearance appearanceNamed:NSAppearanceNameDarkAqua]];
        [win setTitle:[NSString stringWithUTF8String:(title && title[0]) ? title : "Borg"]];
        [win setMinSize:NSMakeSize(min_width ? min_width : 480u, min_height ? min_height : 360u)];
        [win setAcceptsMouseMovedEvents:YES];

        CGFloat r = (CGFloat)((initial_bg_rgb >> 16) & 255u) / 255.0;
        CGFloat g = (CGFloat)((initial_bg_rgb >> 8) & 255u) / 255.0;
        CGFloat b = (CGFloat)(initial_bg_rgb & 255u) / 255.0;
        if (transparent) {
            [win setOpaque:NO];
            [win setBackgroundColor:[NSColor clearColor]];
        } else {
            [win setOpaque:YES];
            [win setBackgroundColor:[NSColor colorWithSRGBRed:r green:g blue:b alpha:1.0]];
        }

        GrailMetalView *view = [[GrailMetalView alloc] initWithFrame:frame];
        view.owner = w;
        view.wantsLayer = YES;
        view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        [view registerForDraggedTypes:@[NSPasteboardTypeFileURL]];

        CAMetalLayer *ml = (CAMetalLayer *)view.layer;
        ml.opaque = transparent ? NO : YES;

        GrailObjState *st = [[GrailObjState alloc] init];
        st.window = win;
        st.view = view;
        st.metalLayer = ml;

        if (transparent) {
            NSVisualEffectView *vev = [[NSVisualEffectView alloc] initWithFrame:frame];
            vev.material = NSVisualEffectMaterialUnderWindowBackground;
            vev.blendingMode = NSVisualEffectBlendingModeBehindWindow;
            vev.state = NSVisualEffectStateActive;
            vev.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
            [vev addSubview:view];
            [win setContentView:vev];
            st.vibrancy = vev;
        } else {
            [win setContentView:view];
        }

        GrailWindowDelegate *del = [[GrailWindowDelegate alloc] init];
        del.owner = w;
        st.delegate = del;
        [win setDelegate:del];
        [win center];
        [win makeFirstResponder:view];
        [win makeKeyAndOrderFront:nil];

        if (![NSApp isRunning])
            [NSApp finishLaunching];
        [NSApp activateIgnoringOtherApps:YES];

        w->objc = (void *)CFBridgingRetain(st);
        w->focused = [win isKeyWindow] ? 1 : 0;
        sync_drawable_size(w, 0);

        g_active = w;
        return w;
    }
}

void gui_wl_close(gui_wl *w)
{
    if (!w) return;
    @autoreleasepool {
        if (g_active == w)
            g_active = NULL;
        if (w->objc) {
            GrailObjState *st = (GrailObjState *)CFBridgingRelease(w->objc);
            w->objc = NULL;
            if (st.view)
                st.view.owner = NULL;
            if (st.delegate)
                st.delegate.owner = NULL;
            if (st.window) {
                [st.window setDelegate:nil];
                [st.window close];
            }
        }
        free(w);
    }
}

void *gui_wl_display(const gui_wl *w)
{
    GrailObjState *st = wl_obj(w);
    return st ? (__bridge void *)st.window : NULL;
}

void *gui_wl_surface(const gui_wl *w)
{
    GrailObjState *st = wl_obj(w);
    return st ? (__bridge void *)st.metalLayer : NULL;
}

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
    GrailObjState *st = wl_obj(w);
    if (!st || !st.window || !title) return;
    @autoreleasepool {
        [st.window setTitle:[NSString stringWithUTF8String:title]];
    }
}

void gui_wl_set_transparent(gui_wl *w, int transparent)
{
    GrailObjState *st = wl_obj(w);
    if (!w || !st || !st.window) return;
    w->transparent = transparent;
    if (st.metalLayer)
        st.metalLayer.opaque = transparent ? NO : YES;
    [st.window setOpaque:transparent ? NO : YES];
}

void gui_wl_set_cursor(gui_wl *w, gui_wl_cursor shape)
{
    if (!w) return;
    w->cursor_shape = shape;
    @autoreleasepool {
        NSCursor *cur = [NSCursor arrowCursor];
        if (shape == GUI_WL_CURSOR_TEXT) cur = [NSCursor IBeamCursor];
        else if (shape == GUI_WL_CURSOR_HAND) cur = [NSCursor pointingHandCursor];
        else if (shape == GUI_WL_CURSOR_SPLIT) cur = [NSCursor resizeLeftRightCursor];
        [cur set];
    }
}

void gui_wl_set_text_input(gui_wl *w, int enabled,
                           int32_t x, int32_t y, int32_t width, int32_t height)
{
    if (!w) return;
    w->ime_enabled = enabled;
    w->ime_x = x;
    w->ime_y = y;
    w->ime_w = width;
    w->ime_h = height;
}

size_t gui_wl_clipboard_get(gui_wl *w, char *out_buf, size_t cap)
{
    (void)w;
    if (!out_buf || cap == 0) return 0;
    out_buf[0] = '\0';
    @autoreleasepool {
        NSString *s = [[NSPasteboard generalPasteboard] stringForType:NSPasteboardTypeString];
        if (!s) return 0;
        const char *u = [s UTF8String];
        if (!u) return 0;
        size_t len = strlen(u);
        size_t cp = (len < cap - 1u) ? len : (cap - 1u);
        memcpy(out_buf, u, cp);
        out_buf[cp] = '\0';
        return cp;
    }
}

int gui_wl_clipboard_has_image(const gui_wl *w)
{
    (void)w;
    @autoreleasepool {
        NSPasteboard *pb = [NSPasteboard generalPasteboard];
        NSPasteboardType best = [pb availableTypeFromArray:@[NSPasteboardTypePNG, NSPasteboardTypeTIFF]];
        return best != nil ? 1 : 0;
    }
}

size_t gui_wl_clipboard_get_image(gui_wl *w, uint8_t *out_buf, size_t cap, int *out_is_jpeg)
{
    (void)w;
    if (out_is_jpeg) *out_is_jpeg = 0;
    if (!out_buf || cap == 0) return 0;
    @autoreleasepool {
        NSPasteboard *pb = [NSPasteboard generalPasteboard];
        NSData *png = [pb dataForType:NSPasteboardTypePNG];
        if (!png) {
            NSData *tiff = [pb dataForType:NSPasteboardTypeTIFF];
            if (tiff) {
                NSBitmapImageRep *rep = [NSBitmapImageRep imageRepWithData:tiff];
                if (rep)
                    png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
            }
        }
        if (!png) return 0;
        NSUInteger len = [png length];
        if (len == 0 || len > cap) return 0;
        memcpy(out_buf, [png bytes], len);
        return (size_t)len;
    }
}

int gui_wl_clipboard_set(gui_wl *w, const char *utf8, size_t len)
{
    (void)w;
    if (!utf8) return -1;
    @autoreleasepool {
        NSString *s = [[NSString alloc] initWithBytes:utf8 length:len encoding:NSUTF8StringEncoding];
        if (!s) return -1;
        NSPasteboard *pb = [NSPasteboard generalPasteboard];
        [pb clearContents];
        return [pb setString:s forType:NSPasteboardTypeString] ? 0 : -1;
    }
}

int gui_wl_clipboard_set_image(gui_wl *w, const uint8_t *img, size_t img_len,
                               const char *utf8, size_t utf8_len)
{
    (void)w;
    if (!img || img_len == 0) return -1;
    @autoreleasepool {
        NSData *raw = [NSData dataWithBytes:img length:img_len];
        if (!raw) return -1;
        NSData *png = nil;
        if (img_len >= 8 && img[0] == 0x89 && img[1] == 'P' && img[2] == 'N' && img[3] == 'G') {
            png = raw;
        } else {
            NSBitmapImageRep *rep = [NSBitmapImageRep imageRepWithData:raw];
            if (rep)
                png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
        }
        NSPasteboard *pb = [NSPasteboard generalPasteboard];
        [pb clearContents];
        NSMutableArray<NSPasteboardType> *types = [NSMutableArray array];
        if (png) [types addObject:NSPasteboardTypePNG];
        else [types addObject:(NSPasteboardType)@"public.jpeg"];
        NSString *s = (utf8 && utf8_len > 0)
            ? [[NSString alloc] initWithBytes:utf8 length:utf8_len encoding:NSUTF8StringEncoding]
            : nil;
        if (s) [types addObject:NSPasteboardTypeString];
        [pb declareTypes:types owner:nil];
        BOOL ok = [pb setData:(png ? png : raw) forType:(png ? NSPasteboardTypePNG : (NSPasteboardType)@"public.jpeg")];
        if (s) [pb setString:s forType:NSPasteboardTypeString];
        return ok ? 0 : -1;
    }
}

static void pump_cocoa(NSDate *until)
{
    @autoreleasepool {
        NSEvent *ev = [NSApp nextEventMatchingMask:NSEventMaskAny
                                         untilDate:until
                                            inMode:NSDefaultRunLoopMode
                                           dequeue:YES];
        if (ev) {
            [NSApp sendEvent:ev];
            while ((ev = [NSApp nextEventMatchingMask:NSEventMaskAny
                                            untilDate:[NSDate distantPast]
                                               inMode:NSDefaultRunLoopMode
                                              dequeue:YES]) != nil) {
                [NSApp sendEvent:ev];
            }
            [NSApp updateWindows];
        }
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
    if (!w || !out) return -1;
    pump_cocoa([NSDate distantPast]);
    return pop_ev(w, out);
}

int gui_wl_peek_event(gui_wl *w, gui_wl_event *out)
{
    if (!w || !out) return 0;
    pump_cocoa([NSDate distantPast]);
    if (w->ev_head == w->ev_tail) return 0;
    *out = w->evq[w->ev_head];
    return 1;
}

int gui_wl_wait_event(gui_wl *w, gui_wl_event *out, int timeout_ms)
{
    uint64_t deadline_ns;
    if (!w || !out) return -1;
    pump_cocoa([NSDate distantPast]);
    if (pop_ev(w, out)) return 1;
    if (timeout_ms == 0) return 0;
    deadline_ns = (timeout_ms > 0) ? (gui_wl_ticks_ns() + (uint64_t)timeout_ms * 1000000ULL) : 0ULL;
    for (;;) {
        NSDate *until = [NSDate distantFuture];
        if (timeout_ms > 0) {
            uint64_t now = gui_wl_ticks_ns();
            if (now >= deadline_ns) return 0;
            until = [NSDate dateWithTimeIntervalSinceNow:(double)(deadline_ns - now) / 1e9];
        }
        pump_cocoa(until);
        if (pop_ev(w, out)) return 1;
        if (timeout_ms > 0 && gui_wl_ticks_ns() >= deadline_ns) return 0;
    }
}

int gui_wl_open_file_dialog(gui_wl *w)
{
    GrailObjState *st = wl_obj(w);
    if (!w || !st || !st.window) return -1;
    if (w->dlg_state == 1) return 0;
    @autoreleasepool {
        NSOpenPanel *panel = [NSOpenPanel openPanel];
        panel.canChooseFiles = YES;
        panel.canChooseDirectories = NO;
        panel.allowsMultipleSelection = YES;
        panel.title = @"Attach files";
        w->dlg_state = 1;
        w->dlg_path[0] = '\0';
        [panel beginSheetModalForWindow:st.window completionHandler:^(NSModalResponse resp) {
            w->dlg_path[0] = '\0';
            if (resp == NSModalResponseOK && panel.URLs.count > 0) {
                size_t used = 0;
                for (NSURL *u in panel.URLs) {
                    const char *p = [[u path] UTF8String];
                    if (!p || !p[0]) continue;
                    size_t plen = strlen(p);
                    if (used + (used ? 1u : 0u) + plen + 1u > sizeof(w->dlg_path)) break;
                    if (used > 0) w->dlg_path[used++] = '\n';
                    memcpy(w->dlg_path + used, p, plen);
                    used += plen;
                    w->dlg_path[used] = '\0';
                }
            }
            w->dlg_state = 2;
        }];
        return 0;
    }
}

int gui_wl_poll_file_dialog(gui_wl *w, char *out_path, size_t cap)
{
    if (!w || w->dlg_state != 2) return 0;
    w->dlg_state = 0;
    size_t len = strlen(w->dlg_path);
    if (len == 0u) {
        if (out_path && cap > 0u) out_path[0] = '\0';
        return 1;
    }
    if (out_path && cap > 0u) {
        size_t cp = (len < cap - 1u) ? len : (cap - 1u);
        memcpy(out_path, w->dlg_path, cp);
        out_path[cp] = '\0';
        return (int)cp + 1;
    }
    return 1;
}

static int resolve_self_exe(char *buf, size_t cap)
{
    uint32_t sz = (uint32_t)cap;
    if (_NSGetExecutablePath(buf, &sz) != 0)
        return 0;
    return buf[0] != '\0';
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
    h = (h ^ (uint64_t)st.st_mtimespec.tv_sec) * 1099511628211ULL;
    h = (h ^ (uint64_t)st.st_mtimespec.tv_nsec) * 1099511628211ULL;
    return h ? h : 1ULL;
}

void gui_wl_reexec(const char *restore_path)
{
    char path[4096];
    char *argv[2];
    if (!resolve_self_exe(path, sizeof(path))) return;
    if (restore_path && restore_path[0])
        setenv("BORG_UI_RESTORE", restore_path, 1);
    argv[0] = path;
    argv[1] = NULL;
    execv(path, argv);
}
