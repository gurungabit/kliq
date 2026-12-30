// Events, hotkeys, clipboard, dialogs, folders and login item.
#import "kliq_mac.h"
#import <Carbon/Carbon.h>
#import <ServiceManagement/ServiceManagement.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include <fcntl.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>

#define QUEUE_CAP 64u
static KliqEvent g_queue[QUEUE_CAP];
static uint32_t g_head, g_count;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_pipe[2] = { -1, -1 };

uint64_t kliq_now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

void kliq_mac_push(uint32_t kind, uint32_t id, uint64_t t_ns) {
    pthread_mutex_lock(&g_mu);
    if (g_count < QUEUE_CAP) {
        g_queue[(g_head + g_count) % QUEUE_CAP] = (KliqEvent){ .kind = kind, .id = id, .t_ns = t_ns };
        g_count++;
    }
    pthread_mutex_unlock(&g_mu);
    if (g_pipe[1] >= 0) (void)!write(g_pipe[1], "k", 1);
}

void kliq_mac_forget(uint32_t kind) {
    pthread_mutex_lock(&g_mu);
    uint32_t kept = 0;
    for (uint32_t i = 0; i < g_count; i++) {
        KliqEvent e = g_queue[(g_head + i) % QUEUE_CAP];
        if (e.kind != kind) g_queue[(g_head + kept++) % QUEUE_CAP] = e;
    }
    g_count = kept;
    pthread_mutex_unlock(&g_mu);
}

uint32_t kliq_next_event(KliqEvent *out) {
    pthread_mutex_lock(&g_mu);
    bool got = g_count > 0 && out;
    if (got) {
        *out = g_queue[g_head];
        g_head = (g_head + 1) % QUEUE_CAP;
        g_count--;
    }
    pthread_mutex_unlock(&g_mu);
    return got ? 1u : 0u;
}

int32_t kliq_wake_fd(void) { return g_pipe[0]; }
void kliq_wake_drain(void) {
    char buf[64];
    while (g_pipe[0] >= 0 && read(g_pipe[0], buf, sizeof buf) > 0) {}
}

// The app the user was in before Kliq.
static NSRunningApplication *g_before;

// Opening the app again, from Finder or Spotlight, only sends the running one an event.
@interface KliqReopen : NSObject
@end
@implementation KliqReopen
- (void)open:(NSAppleEventDescriptor *)event reply:(NSAppleEventDescriptor *)reply {
    (void)event;
    (void)reply;
    kliq_mac_push(KLIQ_EVENT_OPEN, 0, kliq_now_ns());
}
@end

int32_t kliq_start(void) {
    if (g_pipe[0] >= 0) return KLIQ_OK;
    g_before = NSWorkspace.sharedWorkspace.frontmostApplication;
    if ([g_before isEqual:NSRunningApplication.currentApplication]) g_before = nil;
    [NSWorkspace.sharedWorkspace.notificationCenter addObserverForName:NSWorkspaceDidActivateApplicationNotification
        object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *note) {
            NSRunningApplication *app = note.userInfo[NSWorkspaceApplicationKey];
            if (app && ![app isEqual:NSRunningApplication.currentApplication]) g_before = app;
        }];
    if (pipe(g_pipe) != 0) return KLIQ_ERR_FAILED;
    for (int i = 0; i < 2; i++) {
        fcntl(g_pipe[i], F_SETFL, O_NONBLOCK);
        fcntl(g_pipe[i], F_SETFD, FD_CLOEXEC);
    }
    // Later, because AppKit puts its own handler there while the app launches.
    dispatch_async(dispatch_get_main_queue(), ^{
        static KliqReopen *again;
        again = [KliqReopen new];
        [NSAppleEventManager.sharedAppleEventManager setEventHandler:again andSelector:@selector(open:reply:)
            forEventClass:kCoreEventClass andEventID:kAEReopenApplication];
    });
    [NSNotificationCenter.defaultCenter addObserverForName:NSApplicationDidChangeScreenParametersNotification
        object:nil queue:nil usingBlock:^(NSNotification *note) {
            (void)note;
            kliq_mac_push(KLIQ_EVENT_DISPLAYS, 0, kliq_now_ns());
        }];
    [NSDistributedNotificationCenter.defaultCenter addObserverForName:@"AppleInterfaceThemeChangedNotification"
        object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *note) {
            (void)note;
            kliq_mac_push(KLIQ_EVENT_LOOK, 0, kliq_now_ns());
        }];
    kliq_mac_warm_up();
    return KLIQ_OK;
}

size_t kliq_mac_copy_text(NSString *s, uint8_t *out, size_t cap) {
    NSData *d = [s dataUsingEncoding:NSUTF8StringEncoding allowLossyConversion:YES];
    if (out && d.length > 0 && d.length <= cap) memcpy(out, d.bytes, d.length);
    return d.length;
}

NSString *kliq_mac_text(const uint8_t *bytes, size_t len) {
    if (!bytes || len == 0) return @"";
    return [[NSString alloc] initWithBytes:bytes length:len encoding:NSUTF8StringEncoding] ?: @"";
}

// Hotkeys

#define MAX_HOTKEYS 32u
static EventHotKeyRef g_hotkeys[MAX_HOTKEYS];
static const OSType HOTKEY_SIGNATURE = 'KLIQ';

uint32_t kliq_mac_key_code(uint32_t key) {
    static const uint32_t fkeys[] = {
        kVK_F1, kVK_F2, kVK_F3, kVK_F4, kVK_F5, kVK_F6, kVK_F7, kVK_F8, kVK_F9, kVK_F10,
        kVK_F11, kVK_F12, kVK_F13, kVK_F14, kVK_F15, kVK_F16, kVK_F17, kVK_F18, kVK_F19, kVK_F20,
    };
    if (key > 0x100u && key <= 0x100u + 20u) return fkeys[key - 0x101u];
    TISInputSourceRef src = TISCopyCurrentASCIICapableKeyboardLayoutInputSource();
    CFDataRef data = src ? TISGetInputSourceProperty(src, kTISPropertyUnicodeKeyLayoutData) : NULL;
    uint32_t found = UINT32_MAX;
    for (uint16_t code = 0; data && code < 127 && found == UINT32_MAX; code++) {
        // The keypad types digits too; hotkeys mean the main row.
        if (code >= kVK_ANSI_KeypadDecimal && code <= kVK_ANSI_Keypad9) continue;
        UInt32 dead = 0;
        UniChar chars[4];
        UniCharCount n = 0;
        if (UCKeyTranslate((const UCKeyboardLayout *)CFDataGetBytePtr(data), code, kUCKeyActionDown, 0,
                LMGetKbdType(), kUCKeyTranslateNoDeadKeysMask, &dead, 4, &n, chars) != noErr || n != 1) continue;
        uint32_t c = chars[0];
        if (c >= 'a' && c <= 'z') c -= 32;
        if (c == key) found = code;
    }
    if (src) CFRelease(src);
    return found;
}

static OSStatus on_hotkey(EventHandlerCallRef next, EventRef ev, void *ctx) {
    (void)next;
    (void)ctx;
    EventHotKeyID hk = { 0 };
    if (GetEventParameter(ev, kEventParamDirectObject, typeEventHotKeyID, NULL, sizeof hk, NULL, &hk) != noErr
        || hk.signature != HOTKEY_SIGNATURE) return eventNotHandledErr;
    // The event carries the moment the key went down, which is when the wait starts for the user.
    kliq_mac_push(KLIQ_EVENT_HOTKEY, hk.id, (uint64_t)(GetEventTime(ev) * 1e9));
    return noErr;
}

void kliq_hotkey_clear(uint32_t id) {
    if (id >= MAX_HOTKEYS || !g_hotkeys[id]) return;
    UnregisterEventHotKey(g_hotkeys[id]);
    g_hotkeys[id] = NULL;
}

uint32_t kliq_hotkeys_elsewhere(void) { return 0; }

uint32_t kliq_hotkey_set(uint32_t id, uint32_t key, uint32_t mods) {
    static bool installed;
    if (id >= MAX_HOTKEYS) return 0;
    kliq_hotkey_clear(id);
    uint32_t code = kliq_mac_key_code(key);
    if (code == UINT32_MAX) return 0;
    if (!installed) {
        EventTypeSpec spec = { kEventClassKeyboard, kEventHotKeyPressed };
        if (InstallApplicationEventHandler(on_hotkey, 1, &spec, NULL, NULL) != noErr) return 0;
        installed = true;
    }
    UInt32 carbon = 0;
    if (mods & KLIQ_MOD_CMD) carbon |= cmdKey;
    if (mods & KLIQ_MOD_SHIFT) carbon |= shiftKey;
    if (mods & KLIQ_MOD_ALT) carbon |= optionKey;
    if (mods & KLIQ_MOD_CTRL) carbon |= controlKey;
    EventHotKeyID hk = { HOTKEY_SIGNATURE, id };
    return RegisterEventHotKey(code, carbon, hk, GetApplicationEventTarget(), 0, &g_hotkeys[id]) == noErr;
}

// Clipboard and files

uint32_t kliq_clipboard_png(const uint8_t *png, size_t len) {
    @autoreleasepool {
        if (!png || len == 0) return 0;
        NSPasteboard *board = NSPasteboard.generalPasteboard;
        [board clearContents];
        return [board setData:[NSData dataWithBytes:png length:len] forType:NSPasteboardTypePNG] ? 1u : 0u;
    }
}

uint32_t kliq_clipboard_text(const uint8_t *text, size_t len) {
    @autoreleasepool {
        NSPasteboard *board = NSPasteboard.generalPasteboard;
        [board clearContents];
        return [board setString:kliq_mac_text(text, len) forType:NSPasteboardTypeString] ? 1u : 0u;
    }
}

uint32_t kliq_clipboard_file(const uint8_t *path, size_t len) {
    @autoreleasepool {
        NSURL *url = [NSURL fileURLWithPath:kliq_mac_text(path, len)];
        if (![url checkResourceIsReachableAndReturnError:nil]) return 0;
        NSPasteboard *board = NSPasteboard.generalPasteboard;
        [board clearContents];
        return [board writeObjects:@[ url ]] ? 1u : 0u;
    }
}

uint32_t kliq_dark(void) {
    @autoreleasepool {
        // The setting itself: NSApp's appearance can lag behind the notification.
        NSString *style = [NSUserDefaults.standardUserDefaults persistentDomainForName:NSGlobalDomain][@"AppleInterfaceStyle"];
        return [style isEqualToString:@"Dark"] ? 1u : 0u;
    }
}

void kliq_app_activate(void) { [NSApp activateIgnoringOtherApps:YES]; }
void kliq_app_listed(uint32_t on) {
    @autoreleasepool {
        NSApplicationActivationPolicy want = on ? NSApplicationActivationPolicyRegular : NSApplicationActivationPolicyAccessory;
        if (NSApp.activationPolicy == want) return;
        [NSApp setActivationPolicy:want];
        // The menu bar only changes to Kliq's when it becomes active after this.
        if (on) {
            kliq_app_activate();
        } else if (NSApp.active && g_before && !g_before.terminated) {
            // The last window closed: the keyboard goes back to where the user was.
            [NSApp yieldActivationToApplication:g_before];
            [g_before activateFromApplication:NSRunningApplication.currentApplication options:0];
        }
    }
}

size_t kliq_save_dialog(const uint8_t *name, size_t name_len, const uint8_t *dir, size_t dir_len, uint8_t *out, size_t cap) {
    @autoreleasepool {
        NSSavePanel *panel = [NSSavePanel savePanel];
        panel.nameFieldStringValue = kliq_mac_text(name, name_len);
        panel.allowedContentTypes = @[ UTTypePNG, UTTypeJPEG ];
        panel.canCreateDirectories = YES;
        if (dir_len > 0) panel.directoryURL = [NSURL fileURLWithPath:kliq_mac_text(dir, dir_len) isDirectory:YES];
        kliq_app_activate();
        return [panel runModal] == NSModalResponseOK ? kliq_mac_copy_text(panel.URL.path, out, cap) : 0;
    }
}

size_t kliq_folder_dialog(const uint8_t *dir, size_t dir_len, uint8_t *out, size_t cap) {
    @autoreleasepool {
        NSOpenPanel *panel = [NSOpenPanel openPanel];
        panel.canChooseDirectories = YES;
        panel.canChooseFiles = NO;
        panel.canCreateDirectories = YES;
        panel.prompt = @"Choose";
        if (dir_len > 0) panel.directoryURL = [NSURL fileURLWithPath:kliq_mac_text(dir, dir_len) isDirectory:YES];
        kliq_app_activate();
        return [panel runModal] == NSModalResponseOK ? kliq_mac_copy_text(panel.URL.path, out, cap) : 0;
    }
}

void kliq_reveal(const uint8_t *path, size_t len) {
    @autoreleasepool {
        NSURL *url = [NSURL fileURLWithPath:kliq_mac_text(path, len)];
        NSNumber *folder = nil;
        [url getResourceValue:&folder forKey:NSURLIsDirectoryKey error:nil];
        if (folder.boolValue) [NSWorkspace.sharedWorkspace openURL:url];
        else [NSWorkspace.sharedWorkspace activateFileViewerSelectingURLs:@[ url ]];
    }
}

static size_t folder(NSSearchPathDirectory which, NSString *child, uint8_t *out, size_t cap) {
    @autoreleasepool {
        NSString *base = NSSearchPathForDirectoriesInDomains(which, NSUserDomainMask, YES).firstObject;
        return kliq_mac_copy_text([base stringByAppendingPathComponent:child], out, cap);
    }
}
uint32_t kliq_lock_folder(const uint8_t *path, size_t len) { return 1; }
size_t kliq_config_dir(uint8_t *out, size_t cap) { return folder(NSApplicationSupportDirectory, @"Kliq", out, cap); }
size_t kliq_pictures_dir(uint8_t *out, size_t cap) { return folder(NSPicturesDirectory, @"Kliq", out, cap); }

size_t kliq_file_stamp(uint8_t *out, size_t cap) {
    char buf[64];
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    size_t n = strftime(buf, sizeof buf, "%Y-%m-%d at %H.%M.%S", &tm);
    if (out && n <= cap) memcpy(out, buf, n);
    return n;
}

size_t kliq_time_text(uint64_t ms, uint8_t *out, size_t cap) {
    @autoreleasepool {
        NSDate *when = [NSDate dateWithTimeIntervalSince1970:(double)ms / 1000.0];
        NSDateFormatter *f = [NSDateFormatter new];
        f.timeStyle = NSDateFormatterShortStyle;
        f.dateStyle = [NSCalendar.currentCalendar isDateInToday:when] ? NSDateFormatterNoStyle : NSDateFormatterMediumStyle;
        f.doesRelativeDateFormatting = YES;  // "Yesterday"
        return kliq_mac_copy_text([f stringFromDate:when], out, cap);
    }
}

// Kept, because the history asks for hundreds of these at once.
static NSDateFormatter *formatter(NSDateFormatterStyle day, NSDateFormatterStyle clock) {
    NSDateFormatter *f = [NSDateFormatter new];
    f.locale = NSLocale.autoupdatingCurrentLocale;
    f.dateStyle = day;
    f.timeStyle = clock;
    f.doesRelativeDateFormatting = clock == NSDateFormatterNoStyle;
    return f;
}

size_t kliq_day_text(uint64_t ms, uint8_t *out, size_t cap) {
    @autoreleasepool {
        static NSDateFormatter *near, *far;
        if (!near) {
            near = formatter(NSDateFormatterMediumStyle, NSDateFormatterNoStyle);
            far = [NSDateFormatter new];
            far.locale = NSLocale.autoupdatingCurrentLocale;
            [far setLocalizedDateFormatFromTemplate:@"EEEMMMd"];
        }
        NSDate *when = [NSDate dateWithTimeIntervalSince1970:(double)ms / 1000.0];
        NSCalendar *days = NSCalendar.currentCalendar;
        bool relative = [days isDateInToday:when] || [days isDateInYesterday:when];
        return kliq_mac_copy_text([relative ? near : far stringFromDate:when], out, cap);
    }
}

size_t kliq_clock_text(uint64_t ms, uint8_t *out, size_t cap) {
    @autoreleasepool {
        static NSDateFormatter *f;
        if (!f) f = formatter(NSDateFormatterNoStyle, NSDateFormatterShortStyle);
        return kliq_mac_copy_text([f stringFromDate:[NSDate dateWithTimeIntervalSince1970:(double)ms / 1000.0]], out, cap);
    }
}

uint32_t kliq_login_item(void) { return SMAppService.mainAppService.status == SMAppServiceStatusEnabled; }
uint32_t kliq_login_item_set(uint32_t on) {
    @autoreleasepool {
        SMAppService *app = SMAppService.mainAppService;
        NSError *err = nil;
        return (on ? [app registerAndReturnError:&err] : [app unregisterAndReturnError:&err]) ? 1u : 0u;
    }
}

static NSWindow *raise_window(const uint8_t *title, size_t len, NSWindowLevel level) {
    NSString *want = kliq_mac_text(title, len);
    for (NSWindow *w in NSApp.windows) {
        if (![w.title isEqualToString:want]) continue;
        w.level = level;
        w.hasShadow = NO;
        w.animationBehavior = NSWindowAnimationBehaviorNone;
        return w;
    }
    return nil;
}

uint32_t kliq_window_overlay(const uint8_t *title, size_t len) {
    @autoreleasepool { return raise_window(title, len, NSScreenSaverWindowLevel) != nil; }
}

uint32_t kliq_window_panel(const uint8_t *title, size_t len) {
    @autoreleasepool {
        NSWindow *w = raise_window(title, len, NSStatusWindowLevel);
        // The toolkit puts a plain dark view behind what a panel draws, which would show around the
        // round corners as a black box.
        for (NSView *v in w.contentView.subviews)
            if ([v isMemberOfClass:NSView.class]) v.hidden = YES;
        [w makeKeyAndOrderFront:nil];
        return w != nil;
    }
}

uint32_t kliq_window_keyboard(const uint8_t *title, size_t len) {
    @autoreleasepool { return [NSApp.keyWindow.title isEqualToString:kliq_mac_text(title, len)]; }
}

// Dragging a file out

@interface KliqDrag : NSObject <NSDraggingSource>
@property (nonatomic, weak) NSWindow *window;
@end
@implementation KliqDrag
- (NSDragOperation)draggingSession:(NSDraggingSession *)session sourceOperationMaskForDraggingContext:(NSDraggingContext)context {
    // Dropping the picture back on Kliq means nothing.
    return context == NSDraggingContextOutsideApplication ? NSDragOperationCopy : NSDragOperationNone;
}
- (void)draggingSession:(NSDraggingSession *)session endedAtPoint:(NSPoint)at operation:(NSDragOperation)operation {
    // The drag swallowed the release, and the window still believes the button is down.
    NSWindow *w = self.window;
    if (!w) return;
    NSEvent *up = [NSEvent mouseEventWithType:NSEventTypeLeftMouseUp location:[w convertPointFromScreen:at] modifierFlags:0
        timestamp:NSProcessInfo.processInfo.systemUptime windowNumber:w.windowNumber context:nil eventNumber:0 clickCount:1 pressure:0];
    [NSApp postEvent:up atStart:NO];
}
@end

// The window a drag starts from: the one under the pointer, as a card never becomes the key window.
static NSWindow *pressed_window(void) {
    NSInteger n = [NSWindow windowNumberAtPoint:NSEvent.mouseLocation belowWindowWithWindowNumber:0];
    NSWindow *w = [NSApp windowWithWindowNumber:n];
    return w ? w : NSApp.keyWindow;
}

uint32_t kliq_drag_file(const uint8_t *path, size_t len) {
    @autoreleasepool {
        static KliqDrag *source;
        NSWindow *w = pressed_window();
        NSURL *url = [NSURL fileURLWithPath:kliq_mac_text(path, len)];
        if (![url checkResourceIsReachableAndReturnError:nil]) return 0;
        // A video has no picture of its own, so its icon goes along.
        NSImage *picture = [[NSImage alloc] initWithContentsOfURL:url];
        if (!picture) picture = [NSWorkspace.sharedWorkspace iconForFile:url.path];
        if (!w.contentView || (NSEvent.pressedMouseButtons & 1u) == 0) return 0;
        if (!source) source = [KliqDrag new];
        source.window = w;
        NSPoint at = w.mouseLocationOutsideOfEventStream;
        NSEvent *drag = [NSEvent mouseEventWithType:NSEventTypeLeftMouseDragged location:at modifierFlags:0
            timestamp:NSProcessInfo.processInfo.systemUptime windowNumber:w.windowNumber context:nil eventNumber:0 clickCount:1 pressure:1];
        // Small enough to see where it goes.
        NSSize size = picture.size;
        CGFloat k = MIN(1.0, 160.0 / MAX(MAX(size.width, size.height), 1.0));
        size = NSMakeSize(MAX(size.width * k, 16.0), MAX(size.height * k, 16.0));
        NSPoint p = [w.contentView convertPoint:at fromView:nil];
        NSDraggingItem *item = [[NSDraggingItem alloc] initWithPasteboardWriter:url];
        [item setDraggingFrame:NSMakeRect(p.x - size.width / 2.0, p.y - size.height / 2.0, size.width, size.height) contents:picture];
        return [w.contentView beginDraggingSessionWithItems:@[ item ] event:drag source:source] ? 1u : 0u;
    }
}

// Scrolling other apps

// Points the pointer may wander before the user is taken to want it back.
#define POINTER_SLACK 40.0
static CGPoint g_scroll_at;
static CGFloat g_scroll_scale = 1.0;

uint32_t kliq_scroll_access(void) { return AXIsProcessTrusted() ? KLIQ_SCROLL_READY : KLIQ_SCROLL_ASK; }

void kliq_scroll_ask(void) {
    @autoreleasepool {
        static bool asked;
        if (!asked) {
            asked = true;
            // Also puts Kliq on the list in System Settings.
            (void)AXIsProcessTrustedWithOptions((__bridge CFDictionaryRef)@{ (__bridge NSString *)kAXTrustedCheckOptionPrompt : @YES });
            return;
        }
        [NSWorkspace.sharedWorkspace openURL:[NSURL URLWithString:
            @"x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility"]];
    }
}

void kliq_scroll_begin(uint32_t display, uint32_t x, uint32_t y) {
    CGRect b = CGDisplayBounds(display);
    if (b.size.width <= 0) return;
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(display);
    if (mode) {
        g_scroll_scale = MAX((CGFloat)CGDisplayModeGetPixelWidth(mode) / MAX((CGFloat)CGDisplayModeGetWidth(mode), 1.0), 1.0);
        CGDisplayModeRelease(mode);
    }
    g_scroll_at = CGPointMake(b.origin.x + x / g_scroll_scale, b.origin.y + y / g_scroll_scale);
    CGWarpMouseCursorPosition(g_scroll_at);
    // Without this the mouse stays stuck for a moment after a jump.
    CGAssociateMouseAndMouseCursorPosition(true);
}

uint32_t kliq_scroll(int32_t dx, int32_t dy) {
    CGEventRef here = CGEventCreate(NULL);
    if (!here) return 0;
    CGPoint p = CGEventGetLocation(here);
    CFRelease(here);
    if (hypot(p.x - g_scroll_at.x, p.y - g_scroll_at.y) > POINTER_SLACK) return 0;
    // The wheel's positive direction is back.
    CGEventRef turn = CGEventCreateScrollWheelEvent(NULL, kCGScrollEventUnitPixel, 2,
        -(int32_t)lround(dy / g_scroll_scale), -(int32_t)lround(dx / g_scroll_scale));
    if (!turn) return 0;
    // A key that is still down, such as Command, would turn scrolling into zooming.
    CGEventSetFlags(turn, 0);
    CGEventPost(kCGHIDEventTap, turn);
    CFRelease(turn);
    return 1;
}
