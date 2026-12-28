/* grail_ios.m - the grail_wl.h platform layer on UIKit, drawing to a CAMetalLayer.
 *
 * UIKit keeps the main thread; the application's app_main_v1 runs on its own. What it shares with
 * Android - events, gestures, waiting - is in phone/. */
#import <AVFoundation/AVFoundation.h>
#import <AVKit/AVKit.h>
#import <Network/Network.h>
#import <PhotosUI/PhotosUI.h>
#import <Security/Security.h>
#import <Speech/Speech.h>
#import <QuartzCore/CAMetalLayer.h>
#import <UIKit/UIKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <UserNotifications/UserNotifications.h>

#include "grail_phone.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>

extern int32_t app_main_v1(void);

static pthread_mutex_t wait_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t woken = PTHREAD_COND_INITIALIZER, parked = PTHREAD_COND_INITIALIZER;
static int wakes, waiting; /* events since the UI thread last waited; whether it waits without a surface */
static uint32_t pixel_w, pixel_h;
static NSString *opened_link;
static int was_backgrounded;
static uint64_t bg_at_ms;
static nw_path_monitor_t net_monitor;
static int net_seen_initial;
static uint32_t last_path_sig;

static uint32_t ios_path_signature(nw_path_t path)
{
    if (!path) return 0u;
    uint32_t sig = (uint32_t)nw_path_get_status(path) & 0xfu;
    if (nw_path_uses_interface_type(path, nw_interface_type_wifi)) sig |= 1u << 4;
    if (nw_path_uses_interface_type(path, nw_interface_type_cellular)) sig |= 1u << 5;
    if (nw_path_uses_interface_type(path, nw_interface_type_wired)) sig |= 1u << 6;
    if (nw_path_uses_interface_type(path, nw_interface_type_other)) sig |= 1u << 7;
    if (nw_path_is_expensive(path)) sig |= 1u << 8;
    if (nw_path_is_constrained(path)) sig |= 1u << 9;
    if (nw_path_has_ipv4(path)) sig |= 1u << 10;
    if (nw_path_has_ipv6(path)) sig |= 1u << 11;
    return sig;
}

void phone_wake(gui_wl *w)
{
    (void)w;
    pthread_mutex_lock(&wait_lock);
    wakes = 1;
    pthread_cond_signal(&woken);
    pthread_mutex_unlock(&wait_lock);
}

void phone_pump(gui_wl *w, int timeout_ms)
{
    pthread_mutex_lock(&wait_lock);
    waiting = w->surface == NULL;
    if (waiting) pthread_cond_signal(&parked);
    if (!wakes && timeout_ms != 0) {
        if (timeout_ms < 0) {
            pthread_cond_wait(&woken, &wait_lock);
        } else {
            struct timespec left = { timeout_ms / 1000, (long)(timeout_ms % 1000) * 1000000l };
            pthread_cond_timedwait_relative_np(&woken, &wait_lock, &left);
        }
    }
    wakes = 0;
    waiting = 0;
    pthread_mutex_unlock(&wait_lock);
}

/* The keyboard's text field: autocorrection, dictation and composing scripts work on its text, and
 * each change reaches the UI as the backspaces and text that make the same edit at its caret. */
@interface GrailField : UITextView <UITextViewDelegate>
@property(nonatomic, copy) NSString *sent;
- (void)forget;
@end

@implementation GrailField
- (instancetype)init
{
    self = [super initWithFrame:CGRectMake(0, -100, 10, 40) textContainer:nil];
    self.delegate = self;
    self.sent = @"";
    self.returnKeyType = UIReturnKeySend;
    self.keyboardAppearance = UIKeyboardAppearanceDark;
    self.isAccessibilityElement = NO;
    return self;
}

- (void)forget
{
    if (!self.sent.length && !self.text.length) return;
    self.sent = @"";
    self.text = @"";
}

- (void)textViewDidChange:(UITextView *)view
{
    NSString *now = self.text;
    NSUInteger same = 0, most = MIN(now.length, self.sent.length);
    while (same < most && [now characterAtIndex:same] == [self.sent characterAtIndex:same]) ++same;
    if (same > 0 && CFStringIsSurrogateHighCharacter([now characterAtIndex:same - 1])) --same;
    NSString *gone = [self.sent substringFromIndex:same];
    int back = (int)([gone lengthOfBytesUsingEncoding:NSUTF32LittleEndianStringEncoding] / 4);
    NSString *add = [now substringFromIndex:same];
    (void)view;
    self.sent = now;
    if (back || add.length) phone_edit(&phone_window, back, add.UTF8String);
}

- (BOOL)textView:(UITextView *)view shouldChangeTextInRange:(NSRange)range replacementText:(NSString *)text
{
    (void)view;
    (void)range;
    if (![text isEqualToString:@"\n"]) return YES;
    phone_key(&phone_window, 40);
    [self forget];
    return NO;
}

- (void)deleteBackward
{
    if (self.text.length) [super deleteBackward];
    else phone_edit(&phone_window, 1, ""); /* text from before the field's memory */
}
@end

@interface GrailView : UIView
@property(nonatomic, strong) GrailField *field;
@property(nonatomic) CGFloat keyboard;
@property(nonatomic, strong) UITouch *finger, *second;
@end

@implementation GrailView
+ (Class)layerClass { return CAMetalLayer.class; }

/* The UI's window is what the system leaves free, so the keyboard shrinks it like any resize. */
- (void)measure
{
    gui_wl *w = &phone_window;
    CGFloat scale = self.window.screen.nativeScale ?: UIScreen.mainScreen.nativeScale;
    UIEdgeInsets safe = self.safeAreaInsets;
    CAMetalLayer *layer = (CAMetalLayer *)self.layer;
    CGSize size = self.bounds.size;
    if (size.width < 1 || size.height < 1) return;
    self.contentScaleFactor = scale;
    layer.contentsScale = scale;
    layer.drawableSize = CGSizeMake(round(size.width * scale), round(size.height * scale));
    pixel_w = (uint32_t)layer.drawableSize.width;
    pixel_h = (uint32_t)layer.drawableSize.height;
    w->scale = (float)scale;
    w->inset[0] = (float)(safe.left * scale);
    w->inset[1] = (float)(safe.top * scale);
    w->inset[2] = (float)(safe.right * scale);
    w->inset[3] = (float)(MAX(safe.bottom, self.keyboard) * scale);
    phone_event(w, GUI_WL_RESIZE, 0, 0, 0.0f, 0.0f, NULL);
}

- (void)layoutSubviews
{
    [super layoutSubviews];
    [self measure];
}

- (void)safeAreaInsetsDidChange
{
    [super safeAreaInsetsDidChange];
    [self measure];
}

- (void)keyboardMoved:(NSNotification *)note
{
    CGRect frame = [self convertRect:[note.userInfo[UIKeyboardFrameEndUserInfoKey] CGRectValue] fromView:nil];
    self.keyboard = MAX(0, CGRectGetMaxY(self.bounds) - CGRectGetMinY(frame));
    [self measure];
}

- (void)touch:(UITouch *)touch phase:(int)phase
{
    gui_wl *w = &phone_window;
    CGPoint p = [touch locationInView:self];
    float x = (float)p.x - w->inset[0] / w->scale, y = (float)p.y - w->inset[1] / w->scale;
    uint64_t at = (uint64_t)(touch.timestamp * 1e9);
    if (phase == 0) phone_down(w, x, y, at);
    else phone_move(w, x, y, at, phase == 2);
}

- (void)pinch:(int)phase
{
    gui_wl *w = &phone_window;
    CGPoint a = [self.finger locationInView:self], b = [self.second locationInView:self];
    phone_pinch(w, (float)(a.x + b.x) / 2.0f - w->inset[0] / w->scale, (float)(a.y + b.y) / 2.0f - w->inset[1] / w->scale,
                (float)hypot(a.x - b.x, a.y - b.y), phase);
}

- (void)touchesBegan:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event
{
    (void)event;
    for (UITouch *touch in touches) {
        if (!self.finger) {
            self.finger = touch;
            [self touch:touch phase:0];
        } else if (!self.second) {
            self.second = touch;
            [self pinch:0];
        }
    }
}

- (void)touchesMoved:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event
{
    if (self.second) {
        if ([touches containsObject:self.finger] || [touches containsObject:self.second]) [self pinch:1];
        return;
    }
    if (!self.finger || ![touches containsObject:self.finger]) return;
    for (UITouch *part in [event coalescedTouchesForTouch:self.finger]) {
        gui_wl *w = &phone_window;
        CGPoint p = [part locationInView:self];
        phone_history(w, (float)p.x - w->inset[0] / w->scale, (float)p.y - w->inset[1] / w->scale, (uint64_t)(part.timestamp * 1e9));
    }
    [self touch:self.finger phase:1];
}

/* After a pinch the finger left behind does nothing: phone_pinch let go of it. */
- (void)lift:(NSSet<UITouch *> *)touches cancelled:(BOOL)cancelled
{
    if (self.second && ([touches containsObject:self.second] || [touches containsObject:self.finger])) {
        [self pinch:2];
        if ([touches containsObject:self.finger]) self.finger = [touches containsObject:self.second] ? nil : self.second;
        self.second = nil;
        return;
    }
    if (!self.finger || ![touches containsObject:self.finger]) return;
    if (cancelled) phone_cancel(&phone_window);
    else [self touch:self.finger phase:2];
    self.finger = nil;
}

- (void)touchesEnded:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event
{
    (void)event;
    [self lift:touches cancelled:NO];
}

- (void)touchesCancelled:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event
{
    (void)event;
    [self lift:touches cancelled:YES];
}
@end

@interface GrailController : UIViewController <PHPickerViewControllerDelegate, UIDocumentPickerDelegate>
@end

@implementation GrailController
- (void)loadView
{
    GrailView *view = [[GrailView alloc] init];
    view.multipleTouchEnabled = YES;
    view.backgroundColor = [UIColor colorWithRed:0x12 / 255.0 green:0x0f / 255.0 blue:0x10 / 255.0 alpha:1];
    view.opaque = YES;
    view.field = [[GrailField alloc] init];
    [view addSubview:view.field];
    self.view = view;
    [NSNotificationCenter.defaultCenter addObserver:view selector:@selector(keyboardMoved:)
                                               name:UIKeyboardWillChangeFrameNotification object:nil];
}

/* Let the user pick multiple photos or any files via the system pickers (no library permission needed). */
- (void)pick
{
    UIAlertController *sheet = [UIAlertController alertControllerWithTitle:nil message:nil preferredStyle:UIAlertControllerStyleActionSheet];
    __weak typeof(self) weakSelf = self;
    [sheet addAction:[UIAlertAction actionWithTitle:@"Photos" style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
        (void)a;
        GrailController *strongSelf = weakSelf;
        if (!strongSelf) { phone_picked(&phone_window, NULL); return; }
        PHPickerConfiguration *config = [[PHPickerConfiguration alloc] init];
        config.filter = PHPickerFilter.imagesFilter;
        config.selectionLimit = 16;
        PHPickerViewController *picker = [[PHPickerViewController alloc] initWithConfiguration:config];
        picker.modalPresentationStyle = UIModalPresentationFullScreen; /* a sheet's swipe reports nothing */
        picker.delegate = strongSelf;
        [strongSelf presentViewController:picker animated:YES completion:nil];
    }]];
    [sheet addAction:[UIAlertAction actionWithTitle:@"Files" style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
        (void)a;
        GrailController *strongSelf = weakSelf;
        if (!strongSelf) { phone_picked(&phone_window, NULL); return; }
        UIDocumentPickerViewController *dp = [[UIDocumentPickerViewController alloc] initForOpeningContentTypes:@[UTTypeItem] asCopy:YES];
        dp.allowsMultipleSelection = YES;
        dp.modalPresentationStyle = UIModalPresentationFullScreen;
        dp.delegate = strongSelf;
        [strongSelf presentViewController:dp animated:YES completion:nil];
    }]];
    [sheet addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:^(UIAlertAction *a) {
        (void)a;
        phone_picked(&phone_window, NULL);
    }]];
    if (sheet.popoverPresentationController) {
        sheet.popoverPresentationController.sourceView = self.view;
        sheet.popoverPresentationController.sourceRect = CGRectMake(24, self.view.bounds.size.height - 80, 44, 44);
    }
    [self presentViewController:sheet animated:YES completion:nil];
}

- (void)picker:(PHPickerViewController *)picker didFinishPicking:(NSArray<PHPickerResult *> *)results
{
    [picker dismissViewControllerAnimated:YES completion:nil];
    NSUInteger count = MIN(results.count, (NSUInteger)16);
    if (count == 0) {
        phone_picked(&phone_window, NULL);
        return;
    }
    NSString *root = [NSTemporaryDirectory() stringByAppendingPathComponent:@"picked"];
    [NSFileManager.defaultManager removeItemAtPath:root error:nil];
    [NSFileManager.defaultManager createDirectoryAtPath:root withIntermediateDirectories:YES attributes:nil error:nil];
    NSMutableArray<NSString *> *slots = [NSMutableArray arrayWithCapacity:count];
    for (NSUInteger i = 0; i < count; i++) [slots addObject:@""];
    dispatch_group_t grp = dispatch_group_create();
    for (NSUInteger i = 0; i < count; i++) {
        NSItemProvider *item = results[i].itemProvider;
        if (![item canLoadObjectOfClass:UIImage.class]) continue;
        dispatch_group_enter(grp);
        [item loadObjectOfClass:UIImage.class completionHandler:^(__kindof id<NSItemProviderReading> object, NSError *error) {
            UIImage *image = object;
            (void)error;
            if (image) {
                NSString *file = [root stringByAppendingPathComponent:[NSString stringWithFormat:@"photo_%lu.jpg", (unsigned long)i]];
                CGFloat side = MAX(image.size.width, image.size.height) * image.scale, scale = MIN(1, 4096 / MAX(side, 1));
                CGSize size = CGSizeMake(image.size.width * image.scale * scale, image.size.height * image.scale * scale);
                UIGraphicsImageRendererFormat *format = [UIGraphicsImageRendererFormat preferredFormat];
                format.scale = 1;
                format.opaque = YES;
                NSData *jpeg = [[[UIGraphicsImageRenderer alloc] initWithSize:size format:format]
                    JPEGDataWithCompressionQuality:0.9 actions:^(UIGraphicsImageRendererContext *context) {
                        [UIColor.whiteColor setFill];
                        [context fillRect:(CGRect){ CGPointZero, size }];
                        [image drawInRect:(CGRect){ CGPointZero, size }];
                    }];
                if ([jpeg writeToFile:file atomically:YES]) {
                    @synchronized(slots) { slots[i] = file; }
                }
            }
            dispatch_group_leave(grp);
        }];
    }
    dispatch_group_notify(grp, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSMutableArray<NSString *> *out = [NSMutableArray array];
        for (NSString *s in slots) if (s.length > 0) [out addObject:s];
        NSString *joined = [out componentsJoinedByString:@"\n"];
        phone_picked(&phone_window, joined.length > 0 ? joined.UTF8String : NULL);
    });
}

- (void)documentPicker:(UIDocumentPickerViewController *)controller didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls
{
    (void)controller;
    NSUInteger count = MIN(urls.count, (NSUInteger)16);
    if (count == 0) {
        phone_picked(&phone_window, NULL);
        return;
    }
    NSString *root = [NSTemporaryDirectory() stringByAppendingPathComponent:@"picked"];
    [NSFileManager.defaultManager removeItemAtPath:root error:nil];
    [NSFileManager.defaultManager createDirectoryAtPath:root withIntermediateDirectories:YES attributes:nil error:nil];
    NSMutableArray<NSString *> *out = [NSMutableArray array];
    for (NSUInteger i = 0; i < count; i++) {
        NSURL *u = urls[i];
        NSString *name = u.lastPathComponent.length > 0 ? u.lastPathComponent : [NSString stringWithFormat:@"file_%lu", (unsigned long)i];
        NSString *slot = [root stringByAppendingPathComponent:[NSString stringWithFormat:@"%lu", (unsigned long)i]];
        [NSFileManager.defaultManager createDirectoryAtPath:slot withIntermediateDirectories:YES attributes:nil error:nil];
        NSString *dst = [slot stringByAppendingPathComponent:name];
        if ([NSFileManager.defaultManager copyItemAtPath:u.path toPath:dst error:nil]) {
            [out addObject:dst];
        } else if (u.path.length > 0) {
            [out addObject:u.path];
        }
    }
    NSString *joined = [out componentsJoinedByString:@"\n"];
    phone_picked(&phone_window, joined.length > 0 ? joined.UTF8String : NULL);
}

- (void)documentPickerWasCancelled:(UIDocumentPickerViewController *)controller
{
    (void)controller;
    phone_picked(&phone_window, NULL);
}

- (UIStatusBarStyle)preferredStatusBarStyle { return UIStatusBarStyleLightContent; }
@end

static GrailView *view_of(void) { return (__bridge GrailView *)phone_window.platform; }

void phone_pick(gui_wl *w)
{
    (void)w;
    dispatch_async(dispatch_get_main_queue(), ^{ [(GrailController *)view_of().window.rootViewController pick]; });
}

/* Native iOS voice dictation via AVAudioEngine + SFSpeechRecognizer (main queue). */
static AVAudioEngine *dict_engine;
static SFSpeechAudioBufferRecognitionRequest *dict_req;
static SFSpeechRecognitionTask *dict_task;
static NSString *dict_best;
static uint64_t dict_gen;
static int dict_active;

static void ios_dictate_cleanup(void)
{
    if (dict_engine) {
        if (dict_engine.isRunning) [dict_engine stop];
        [dict_engine.inputNode removeTapOnBus:0];
        dict_engine = nil;
    }
    if (dict_req) {
        [dict_req endAudio];
        dict_req = nil;
    }
    if (dict_task) {
        [dict_task cancel];
        dict_task = nil;
    }
    dict_best = nil;
    dict_active = 0;
    [[AVAudioSession sharedInstance] setActive:NO withOptions:AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation error:nil];
}

static void ios_dictate_begin(uint64_t gen)
{
    SFSpeechRecognizer *rec;
    AVAudioSession *session;
    AVAudioInputNode *input;
    AVAudioFormat *fmt;
    NSError *err = nil;

    if (gen != dict_gen) return;
    rec = [[SFSpeechRecognizer alloc] init];
    if (!rec || !rec.isAvailable) {
        ios_dictate_cleanup();
        phone_dictate_done(&phone_window, NULL, "Speech recognition unavailable");
        return;
    }
    session = [AVAudioSession sharedInstance];
    if (![session setCategory:AVAudioSessionCategoryRecord
                         mode:AVAudioSessionModeMeasurement
                      options:AVAudioSessionCategoryOptionDuckOthers
                        error:&err]
        || ![session setActive:YES withOptions:AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation error:&err]) {
        ios_dictate_cleanup();
        phone_dictate_done(&phone_window, NULL, "Could not open microphone");
        return;
    }
    dict_engine = [[AVAudioEngine alloc] init];
    input = dict_engine.inputNode;
    fmt = [input outputFormatForBus:0];
    if (!fmt || fmt.sampleRate <= 0.0 || fmt.channelCount == 0) {
        ios_dictate_cleanup();
        phone_dictate_done(&phone_window, NULL, "No microphone input available");
        return;
    }
    dict_req = [[SFSpeechAudioBufferRecognitionRequest alloc] init];
    dict_req.shouldReportPartialResults = YES;
    if (@available(iOS 16.0, *)) dict_req.addsPunctuation = YES;
    dict_best = @"";
    dict_active = 1;

    SFSpeechAudioBufferRecognitionRequest *req = dict_req;
    [input installTapOnBus:0 bufferSize:1024 format:fmt block:^(AVAudioPCMBuffer *buffer, AVAudioTime *when) {
        (void)when;
        [req appendAudioPCMBuffer:buffer];
    }];
    [dict_engine prepare];
    if (![dict_engine startAndReturnError:&err]) {
        ios_dictate_cleanup();
        phone_dictate_done(&phone_window, NULL, "Could not start audio engine");
        return;
    }
    phone_dictate_state(&phone_window, 1);
    dict_task = [rec recognitionTaskWithRequest:dict_req resultHandler:^(SFSpeechRecognitionResult *result, NSError *taskErr) {
        dispatch_async(dispatch_get_main_queue(), ^{
            if (gen != dict_gen || !dict_active) return;
            if (result && result.bestTranscription.formattedString.length > 0) {
                dict_best = [result.bestTranscription.formattedString copy];
            }
            if ((result && result.isFinal) || taskErr) {
                NSString *text = [dict_best stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
                ios_dictate_cleanup();
                if (text.length > 0) {
                    phone_dictate_done(&phone_window, text.UTF8String, NULL);
                } else {
                    phone_dictate_done(&phone_window, NULL, "No speech detected");
                }
            }
        });
    }];
}

static void ios_request_mic_and_begin(uint64_t gen)
{
    void (^after_mic)(BOOL) = ^(BOOL granted) {
        dispatch_async(dispatch_get_main_queue(), ^{
            if (gen != dict_gen) return;
            if (!granted) {
                ios_dictate_cleanup();
                phone_dictate_done(&phone_window, NULL, "Microphone permission denied");
                return;
            }
            ios_dictate_begin(gen);
        });
    };
#if defined(__IPHONE_17_0) && __IPHONE_OS_VERSION_MAX_ALLOWED >= __IPHONE_17_0
    if (@available(iOS 17.0, *)) {
        [AVAudioApplication requestRecordPermissionWithCompletionHandler:after_mic];
        return;
    }
#endif
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    [[AVAudioSession sharedInstance] requestRecordPermission:after_mic];
#pragma clang diagnostic pop
}

void phone_dictate_start(gui_wl *w)
{
    (void)w;
    dispatch_async(dispatch_get_main_queue(), ^{
        ios_dictate_cleanup();
        dict_gen++;
        uint64_t gen = dict_gen;
        SFSpeechRecognizerAuthorizationStatus status = [SFSpeechRecognizer authorizationStatus];
        if (status == SFSpeechRecognizerAuthorizationStatusAuthorized) {
            ios_request_mic_and_begin(gen);
        } else if (status == SFSpeechRecognizerAuthorizationStatusNotDetermined) {
            [SFSpeechRecognizer requestAuthorization:^(SFSpeechRecognizerAuthorizationStatus next) {
                dispatch_async(dispatch_get_main_queue(), ^{
                    if (gen != dict_gen) return;
                    if (next == SFSpeechRecognizerAuthorizationStatusAuthorized) ios_request_mic_and_begin(gen);
                    else phone_dictate_done(&phone_window, NULL, "Speech recognition permission denied");
                });
            }];
        } else {
            phone_dictate_done(&phone_window, NULL, "Speech recognition permission denied");
        }
    });
}

void phone_dictate_stop(gui_wl *w)
{
    (void)w;
    dispatch_async(dispatch_get_main_queue(), ^{
        if (!dict_active) {
            dict_gen++;
            ios_dictate_cleanup();
            phone_dictate_state(&phone_window, 0);
            return;
        }
        uint64_t gen = dict_gen;
        phone_dictate_state(&phone_window, 2);
        if (dict_engine) {
            if (dict_engine.isRunning) [dict_engine stop];
            [dict_engine.inputNode removeTapOnBus:0];
            dict_engine = nil;
        }
        if (dict_req) [dict_req endAudio];
        [[AVAudioSession sharedInstance] setActive:NO withOptions:AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation error:nil];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1800 * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
            if (gen != dict_gen || !dict_active) return;
            NSString *text = [dict_best stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
            ios_dictate_cleanup();
            if (text.length > 0) phone_dictate_done(&phone_window, text.UTF8String, NULL);
            else phone_dictate_done(&phone_window, NULL, "No speech detected");
        });
    });
}

void phone_dictate_cancel(gui_wl *w)
{
    (void)w;
    dispatch_async(dispatch_get_main_queue(), ^{
        dict_gen++;
        ios_dictate_cleanup();
        phone_dictate_state(&phone_window, 0);
    });
}

static void *run_app(void *arg)
{
    (void)arg;
    @autoreleasepool {
        app_main_v1();
    }
    exit(0);
}

@interface GrailScene : UIResponder <UIWindowSceneDelegate>
@property(nonatomic, strong) UIWindow *window;
@end

@implementation GrailScene
- (void)open:(NSSet<UIOpenURLContext *> *)links
{
    NSString *link = links.anyObject.URL.absoluteString;
    if (!link) return;
    @synchronized(GrailScene.class) { opened_link = link; }
    phone_event(&phone_window, GUI_WL_FOCUS, 0, 1u, 0.0f, 0.0f, NULL); /* when the UI looks for one */
}

- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)options
{
    static dispatch_once_t once;
    (void)session;
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
    self.window.rootViewController = [[GrailController alloc] init];
    [self.window makeKeyAndVisible];
    phone_window.platform = (__bridge void *)self.window.rootViewController.view;
    [self.window layoutIfNeeded];
    [self open:options.URLContexts];
    dispatch_once(&once, ^{
        net_monitor = nw_path_monitor_create();
        if (net_monitor) {
            nw_path_monitor_set_queue(net_monitor, dispatch_queue_create("ml.grail.net", DISPATCH_QUEUE_SERIAL));
            nw_path_monitor_set_update_handler(net_monitor, ^(nw_path_t path) {
                uint32_t sig = ios_path_signature(path);
                if (!net_seen_initial) {
                    net_seen_initial = 1;
                    last_path_sig = sig;
                    return;
                }
                if (sig == last_path_sig) return;
                last_path_sig = sig;
                phone_net_changed(&phone_window);
            });
            nw_path_monitor_start(net_monitor);
        }
        pthread_t thread;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 8u << 20);
        pthread_attr_set_qos_class_np(&attr, QOS_CLASS_USER_INTERACTIVE, 0);
        pthread_create(&thread, &attr, run_app, NULL);
        pthread_detach(thread);
    });
}

- (void)scene:(UIScene *)scene openURLContexts:(NSSet<UIOpenURLContext *> *)links
{
    (void)scene;
    [self open:links];
}

- (void)sceneWillEnterForeground:(UIScene *)scene
{
    (void)scene;
    phone_window.surface = (__bridge void *)view_of().layer;
    if (!phone_window.generation) phone_window.generation = 1; /* the layer outlives the background */
    [view_of() measure];
    if (was_backgrounded) {
        uint64_t now = phone_boottime_ms();
        uint64_t bg = (bg_at_ms && now >= bg_at_ms) ? (now - bg_at_ms) : 0ull;
        was_backgrounded = 0;
        bg_at_ms = 0ull;
        phone_resumed_ms(&phone_window, bg);
    }
}

/* The GPU is off limits once this returns, so wait for the UI thread to stop drawing. */
- (void)sceneDidEnterBackground:(UIScene *)scene
{
    struct timespec most = { 2, 0 };
    (void)scene;
    was_backgrounded = 1;
    bg_at_ms = phone_boottime_ms();
    phone_window.surface = NULL;
    phone_event(&phone_window, GUI_WL_RESIZE, 0, 0, 0.0f, 0.0f, NULL);
    pthread_mutex_lock(&wait_lock);
    while (!waiting && pthread_cond_timedwait_relative_np(&parked, &wait_lock, &most) == 0) {}
    pthread_mutex_unlock(&wait_lock);
}

- (void)sceneDidBecomeActive:(UIScene *)scene
{
    (void)scene;
    phone_window.focused = 1;
    if (@available(iOS 16.0, *)) {
        [UNUserNotificationCenter.currentNotificationCenter setBadgeCount:0 withCompletionHandler:nil];
    }
    phone_event(&phone_window, GUI_WL_FOCUS, 0, 1u, 0.0f, 0.0f, NULL);
}

- (void)sceneWillResignActive:(UIScene *)scene
{
    (void)scene;
    AVPlayerViewController *media = (AVPlayerViewController *)self.window.rootViewController.presentedViewController;
    if ([media isKindOfClass:AVPlayerViewController.class]) [media.player pause];
    if (dict_active) phone_dictate_cancel(&phone_window);
    phone_window.focused = 0;
    phone_event(&phone_window, GUI_WL_FOCUS, 0, 0u, 0.0f, 0.0f, NULL);
}
@end

@interface GrailApp : UIResponder <UIApplicationDelegate, UNUserNotificationCenterDelegate>
@end

@implementation GrailApp
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)launchOptions
{
    (void)launchOptions;
    UNUserNotificationCenter *center = [UNUserNotificationCenter currentNotificationCenter];
    center.delegate = self;
    [center requestAuthorizationWithOptions:(UNAuthorizationOptionAlert | UNAuthorizationOptionSound | UNAuthorizationOptionBadge)
                          completionHandler:^(BOOL granted, NSError *err) {
                              (void)granted;
                              (void)err;
                          }];
    [application registerForRemoteNotifications];
    return YES;
}

- (void)userNotificationCenter:(UNUserNotificationCenter *)center
       willPresentNotification:(UNNotification *)notification
         withCompletionHandler:(void (^)(UNNotificationPresentationOptions))completionHandler
{
    (void)center;
    (void)notification;
    completionHandler(UNNotificationPresentationOptionBanner | UNNotificationPresentationOptionSound | UNNotificationPresentationOptionList);
}

- (void)userNotificationCenter:(UNUserNotificationCenter *)center
didReceiveNotificationResponse:(UNNotificationResponse *)response
         withCompletionHandler:(void (^)(void))completionHandler
{
    (void)center;
    (void)response;
    phone_resumed(&phone_window);
    completionHandler();
}

- (void)application:(UIApplication *)application didRegisterForRemoteNotificationsWithDeviceToken:(NSData *)deviceToken
{
    const uint8_t *bytes = (const uint8_t *)deviceToken.bytes;
    NSMutableString *hex = [NSMutableString stringWithCapacity:deviceToken.length * 2];
    (void)application;
    for (NSUInteger i = 0; i < deviceToken.length; i++)
        [hex appendFormat:@"%02x", bytes[i]];
    phone_push_token(&phone_window, 1, hex.UTF8String);
}

- (UISceneConfiguration *)application:(UIApplication *)application
    configurationForConnectingSceneSession:(UISceneSession *)session options:(UISceneConnectionOptions *)options
{
    UISceneConfiguration *config = [UISceneConfiguration configurationWithName:nil sessionRole:session.role];
    (void)application;
    (void)options;
    config.delegateClass = GrailScene.class;
    return config;
}
@end

void gui_wl_close(gui_wl *w) { (void)w; } /* iOS apps do not close themselves */
void *gui_wl_display(const gui_wl *w) { return w->platform; }
uint32_t gui_wl_pixel_width(const gui_wl *w) { (void)w; return pixel_w; }
uint32_t gui_wl_pixel_height(const gui_wl *w) { (void)w; return pixel_h; }

void gui_wl_set_text_input(gui_wl *w, int enabled, int32_t x, int32_t y, int32_t width, int32_t height)
{
    int was = w->text_input;
    (void)x; (void)y; (void)width; (void)height;
    w->text_input = enabled;
    if (!enabled && !was) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        GrailField *field = view_of().field;
        if (enabled) {
            [field forget]; /* the caret is somewhere else */
            [field becomeFirstResponder];
        } else {
            [field resignFirstResponder];
        }
    });
}

static size_t copy_out(NSString *text, char *out, size_t cap)
{
    const char *utf = text.UTF8String;
    size_t n = utf ? strlen(utf) : 0;
    if (n >= cap) n = 0; /* never a clipped value */
    if (n) memcpy(out, utf, n);
    if (cap) out[n] = 0;
    return n;
}

size_t gui_wl_clipboard_get(gui_wl *w, char *out, size_t cap)
{
    __block NSString *text = nil;
    (void)w;
    dispatch_sync(dispatch_get_main_queue(), ^{ text = UIPasteboard.generalPasteboard.string; });
    return copy_out(text, out, cap);
}

int gui_wl_clipboard_set(gui_wl *w, const char *utf8, size_t len)
{
    NSString *text = [[NSString alloc] initWithBytes:utf8 length:len encoding:NSUTF8StringEncoding];
    (void)w;
    if (!text) return -1;
    dispatch_async(dispatch_get_main_queue(), ^{ UIPasteboard.generalPasteboard.string = text; });
    return 0;
}

size_t gui_wl_take_link(gui_wl *w, char *out, size_t cap)
{
    NSString *link;
    (void)w;
    @synchronized(GrailScene.class) {
        link = opened_link;
        opened_link = nil;
    }
    return copy_out(link, out, cap);
}

void gui_wl_alert(gui_wl *w, const char *title, const char *body, int sound)
{
    NSString *t = (title && title[0]) ? @(title) : nil;
    NSString *b = (body && body[0]) ? @(body) : @"";
    int play_sound = sound != 0;
    int focused = w ? w->focused : 0;
    dispatch_async(dispatch_get_main_queue(), ^{
        if (play_sound && focused) {
            UINotificationFeedbackGenerator *gen = [[UINotificationFeedbackGenerator alloc] init];
            [gen prepare];
            [gen notificationOccurred:UINotificationFeedbackTypeSuccess];
        }
        if (t) {
            UNMutableNotificationContent *content = [[UNMutableNotificationContent alloc] init];
            content.title = t;
            content.body = b;
            if (play_sound) content.sound = [UNNotificationSound defaultSound];
            NSString *ident = [NSString stringWithFormat:@"borg-alert-%@", NSUUID.UUID.UUIDString];
            UNNotificationRequest *req = [UNNotificationRequest requestWithIdentifier:ident content:content trigger:nil];
            [UNUserNotificationCenter.currentNotificationCenter addNotificationRequest:req withCompletionHandler:nil];
        }
    });
}

int gui_wl_open_url(gui_wl *w, const char *url)
{
    NSURL *to = [NSURL URLWithString:@(url)];
    (void)w;
    if (!to) return -1;
    dispatch_async(dispatch_get_main_queue(), ^{ [UIApplication.sharedApplication openURL:to options:@{} completionHandler:nil]; });
    return 0;
}

int gui_wl_play_media(gui_wl *w, const char *path)
{
    const char *base = getenv("XDG_CONFIG_HOME");
    if (!w || !base || !path || path[0] != '/') return -1;
    NSString *file = [NSString stringWithUTF8String:path];
    if (!file) return -1;
    NSString *name = file.lastPathComponent;
    NSString *pattern = @"^[0-9a-f]{64}\\.(mp4|m4a|mov|webm|mkv|aac|mp3|ogg|flac|wav)\\z";
    if ([name rangeOfString:pattern options:NSRegularExpressionSearch].location == NSNotFound) return -1;
    NSString *suffix = [@"borg/v2/blob-cache" stringByAppendingPathComponent:name];
    NSString *config = @(base);
    NSString *resolved = [config.stringByResolvingSymlinksInPath stringByAppendingPathComponent:suffix];
    if (![file isEqualToString:[config stringByAppendingPathComponent:suffix]] ||
        ![file.stringByResolvingSymlinksInPath isEqualToString:resolved]) return -1;
    struct stat st;
    if (lstat(path, &st) || !S_ISREG(st.st_mode) || st.st_size > (32 << 20)) return -1;
    unsigned char h[12];
    FILE *in = fopen(path, "rb");
    if (!in) return -1;
    size_t n = fread(h, 1, sizeof(h), in);
    fclose(in);
    if (n != sizeof(h) || !(memcmp(h + 4, "ftyp", 4) == 0 || memcmp(h + 4, "moov", 4) == 0 || memcmp(h + 4, "mdat", 4) == 0 ||
        memcmp(h, "\x1a\x45\xdf\xa3", 4) == 0 || memcmp(h, "OggS", 4) == 0 || memcmp(h, "fLaC", 4) == 0 ||
        (memcmp(h, "RIFF", 4) == 0 && memcmp(h + 8, "WAVE", 4) == 0) || memcmp(h, "ID3", 3) == 0 ||
        (h[0] == 0xff && (h[1] & 0xe0) == 0xe0))) return -1;
    NSURL *url = [NSURL fileURLWithPath:file isDirectory:NO];
    dispatch_async(dispatch_get_main_queue(), ^{
        UIViewController *root = view_of().window.rootViewController;
        if (!root || root.presentedViewController || !phone_window.focused || dict_active) return;
        // Even a local file can contain references to remote or neighboring resources.
        AVURLAsset *asset = [AVURLAsset URLAssetWithURL:url options:@{
            AVURLAssetReferenceRestrictionsKey: @(AVAssetReferenceRestrictionForbidAll)
        }];
        AVPlayerViewController *media = [[AVPlayerViewController alloc] init];
        media.modalPresentationStyle = UIModalPresentationFullScreen;
        media.allowsPictureInPicturePlayback = NO;
        media.updatesNowPlayingInfoCenter = NO;
        media.player = [AVPlayer playerWithPlayerItem:[AVPlayerItem playerItemWithAsset:asset]];
        media.player.allowsExternalPlayback = NO;
        [AVAudioSession.sharedInstance setCategory:AVAudioSessionCategoryPlayback error:nil];
        [root presentViewController:media animated:YES completion:nil];
        [media.player play];
    });
    return 0;
}

int gui_wl_secret_set(gui_wl *w, const char *key, const uint8_t *data, size_t len)
{
    (void)w;
    if (!key || !key[0] || (!data && len > 0)) return -1;
    NSString *acct = @(key);
    NSData *payload = [NSData dataWithBytes:data length:len];
    NSDictionary *q = @{
        (__bridge id)kSecClass: (__bridge id)kSecClassGenericPassword,
        (__bridge id)kSecAttrService: @"ml.borg.secrets",
        (__bridge id)kSecAttrAccount: acct,
    };
    NSDictionary *attrs = @{
        (__bridge id)kSecValueData: payload,
        (__bridge id)kSecAttrAccessible: (__bridge id)kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly,
    };
    OSStatus st = SecItemUpdate((__bridge CFDictionaryRef)q, (__bridge CFDictionaryRef)attrs);
    if (st == errSecSuccess) return 0;
    if (st != errSecItemNotFound) return -1;
    NSDictionary *item = @{
        (__bridge id)kSecClass: (__bridge id)kSecClassGenericPassword,
        (__bridge id)kSecAttrService: @"ml.borg.secrets",
        (__bridge id)kSecAttrAccount: acct,
        (__bridge id)kSecValueData: payload,
        (__bridge id)kSecAttrAccessible: (__bridge id)kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly,
    };
    return SecItemAdd((__bridge CFDictionaryRef)item, NULL) == errSecSuccess ? 0 : -1;
}

int gui_wl_secret_get(gui_wl *w, const char *key, uint8_t *out, size_t cap)
{
    CFTypeRef res = NULL;
    (void)w;
    if (!key || !key[0] || !out || !cap) return -2;
    NSDictionary *q = @{
        (__bridge id)kSecClass: (__bridge id)kSecClassGenericPassword,
        (__bridge id)kSecAttrService: @"ml.borg.secrets",
        (__bridge id)kSecAttrAccount: @(key),
        (__bridge id)kSecReturnData: @YES,
        (__bridge id)kSecMatchLimit: (__bridge id)kSecMatchLimitOne,
    };
    OSStatus st = SecItemCopyMatching((__bridge CFDictionaryRef)q, &res);
    if (st == errSecItemNotFound) return -1;
    if (st != errSecSuccess || !res) return -2;
    NSData *data = CFBridgingRelease(res);
    if (![data isKindOfClass:[NSData class]] || data.length > cap) return -2;
    if (data.length > 0) memcpy(out, data.bytes, data.length);
    return (int)data.length;
}

int gui_wl_secret_del(gui_wl *w, const char *key)
{
    (void)w;
    if (!key || !key[0]) return -1;
    NSDictionary *q = @{
        (__bridge id)kSecClass: (__bridge id)kSecClassGenericPassword,
        (__bridge id)kSecAttrService: @"ml.borg.secrets",
        (__bridge id)kSecAttrAccount: @(key),
    };
    OSStatus st = SecItemDelete((__bridge CFDictionaryRef)q);
    return (st == errSecSuccess || st == errSecItemNotFound) ? 0 : -1;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        NSString *data = NSSearchPathForDirectoriesInDomains(NSApplicationSupportDirectory, NSUserDomainMask, YES).firstObject;
        NSString *app = NSBundle.mainBundle.resourcePath;
        [NSFileManager.defaultManager createDirectoryAtPath:data withIntermediateDirectories:YES attributes:nil error:nil];
        [[NSURL fileURLWithPath:data] setResourceValue:@YES forKey:NSURLIsExcludedFromBackupKey error:nil];
        for (NSString *name in @[ @"HOME", @"XDG_CONFIG_HOME", @"XDG_DATA_HOME", @"XDG_RUNTIME_DIR" ])
            setenv(name.UTF8String, data.fileSystemRepresentation, 1);
        setenv("GRAIL_APP_RESOURCES", app.fileSystemRepresentation, 1);
#if TARGET_OS_SIMULATOR
        setenv("MVK_CONFIG_USE_METAL_ARGUMENT_BUFFERS", "0", 0); /* its GPU process dies on them */
#endif
        phone_window.scale = 1.0f;
        return UIApplicationMain(argc, argv, nil, NSStringFromClass(GrailApp.class));
    }
}
