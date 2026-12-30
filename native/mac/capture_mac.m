// Displays, windows and screen capture through ScreenCaptureKit.
#import "kliq_mac.h"
#import <Accelerate/Accelerate.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

#define MAX_FRAMES 16u
static const int64_t CAPTURE_WAIT_NS = 3 * (int64_t)NSEC_PER_SEC;

typedef struct Frame {
    CGDirectDisplayID display;  // 0 for a single window
    CGDirectDisplayID colours;  // the display whose colours the pixels are in
    CVPixelBufferRef pixels;
} Frame;
static Frame g_frames[MAX_FRAMES];
static uint32_t g_frame_count;

static CGDirectDisplayID screen_id(NSScreen *screen) {
    return (CGDirectDisplayID)[screen.deviceDescription[@"NSScreenNumber"] unsignedIntValue];
}

// AppKit measures up from the bottom of the primary screen; everything here measures down from its top.
static CGFloat primary_height(void) {
    return NSScreen.screens.firstObject.frame.size.height;
}

size_t kliq_displays(KliqDisplay *out, size_t cap) {
    @autoreleasepool {
        NSArray<NSScreen *> *screens = NSScreen.screens;
        NSPoint mouse = NSEvent.mouseLocation;
        CGFloat top = primary_height();
        for (NSUInteger i = 0; i < screens.count && i < cap; i++) {
            NSScreen *s = screens[i];
            NSRect f = s.frame;
            uint32_t flags = i == 0 ? KLIQ_DISPLAY_PRIMARY : 0u;
            if (NSMouseInRect(mouse, f, NO)) flags |= KLIQ_DISPLAY_POINTER;
            out[i] = (KliqDisplay){
                .id = screen_id(s),
                .flags = flags,
                .x = (float)f.origin.x,
                .y = (float)(top - NSMaxY(f)),
                .w = (float)f.size.width,
                .h = (float)f.size.height,
                .panel_x = (float)f.origin.x,
                .panel_y = (float)f.origin.y,
                .scale = (float)s.backingScaleFactor,
                .px_w = (uint32_t)lround(f.size.width * s.backingScaleFactor),
                .px_h = (uint32_t)lround(f.size.height * s.backingScaleFactor),
            };
        }
        return screens.count;
    }
}

size_t kliq_windows(KliqWindow *out, size_t cap) {
    @autoreleasepool {
        NSArray *list = CFBridgingRelease(CGWindowListCopyWindowInfo(
            kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID));
        size_t n = 0;
        for (NSDictionary *info in list) {
            CGRect r;
            if ([info[(id)kCGWindowLayer] intValue] != 0) continue;
            if ([info[(id)kCGWindowAlpha] doubleValue] < 0.05) continue;
            if (!CGRectMakeWithDictionaryRepresentation((CFDictionaryRef)info[(id)kCGWindowBounds], &r)) continue;
            if (r.size.width < 40 || r.size.height < 40) continue;
            if (n < cap) {
                out[n] = (KliqWindow){
                    .id = [info[(id)kCGWindowNumber] unsignedLongLongValue],
                    .x = (float)r.origin.x,
                    .y = (float)r.origin.y,
                    .w = (float)r.size.width,
                    .h = (float)r.size.height,
                };
            }
            n++;
        }
        return n;
    }
}

void kliq_mac_warm_up(void) {
    int32_t err = KLIQ_OK;
    if (kliq_capture_allowed()) (void)kliq_mac_shareable(false, &err);
}

uint32_t kliq_see_through(void) { return 1; }

uint32_t kliq_capture_allowed(void) { return CGPreflightScreenCaptureAccess() ? 1u : 0u; }
void kliq_capture_request(void) { (void)CGRequestScreenCaptureAccess(); }
void kliq_capture_open_settings(void) {
    @autoreleasepool {
        [NSWorkspace.sharedWorkspace openURL:[NSURL URLWithString:
            @"x-apple.systempreferences:com.apple.preference.security?Privacy_ScreenCapture"]];
    }
}

static bool wait_for(dispatch_semaphore_t sem) {
    return dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, CAPTURE_WAIT_NS)) == 0;
}

// Listing displays takes tens of milliseconds, so the list is kept until the screens change.
static SCShareableContent *g_content;
static NSString *g_content_key;

static NSString *screens_key(void) {
    NSMutableString *key = [NSMutableString string];
    for (NSScreen *s in NSScreen.screens) [key appendFormat:@"%u:%@;", screen_id(s), NSStringFromRect(s.frame)];
    return key;
}

SCShareableContent *kliq_mac_shareable(bool fresh, int32_t *err) {
    NSString *key = screens_key();
    if (!fresh && g_content && [key isEqualToString:g_content_key]) return g_content;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    __block SCShareableContent *got = nil;
    [SCShareableContent getShareableContentExcludingDesktopWindows:NO onScreenWindowsOnly:YES
        completionHandler:^(SCShareableContent *content, NSError *error) {
            (void)error;
            got = content;
            dispatch_semaphore_signal(sem);
        }];
    if (!wait_for(sem)) { *err = KLIQ_ERR_TIMEOUT; return nil; }
    if (!got) { *err = kliq_capture_allowed() ? KLIQ_ERR_FAILED : KLIQ_ERR_PERMISSION; return nil; }
    g_content = got;
    g_content_key = key;
    return got;
}

// The titles of Kliq's own windows that no frozen screen shows.
static NSArray<NSString *> *g_left_out;

// Those of them that are open; nil when the list is too old to have them all.
static NSArray<SCWindow *> *left_out_in(SCShareableContent *content) {
    NSMutableArray<SCWindow *> *out = [NSMutableArray array];
    for (NSWindow *own in NSApp.windows) {
        if (!own.visible || ![g_left_out containsObject:own.title]) continue;
        NSUInteger before = out.count;
        for (SCWindow *w in content.windows) if (w.windowID == (CGWindowID)own.windowNumber) [out addObject:w];
        if (out.count == before) return nil;
    }
    return out;
}

void kliq_leave_out(const uint8_t *titles, size_t len) {
    @autoreleasepool {
        g_left_out = [kliq_mac_text(titles, len) componentsSeparatedByString:@"\n"];
        // The next capture needs the window in its list, and fetching that then would delay it.
        if (!kliq_capture_allowed()) return;
        NSString *key = screens_key();
        [SCShareableContent getShareableContentExcludingDesktopWindows:NO onScreenWindowsOnly:YES
            completionHandler:^(SCShareableContent *content, NSError *error) {
                (void)error;
                if (!content) return;
                dispatch_async(dispatch_get_main_queue(), ^{
                    g_content = content;
                    g_content_key = key;
                });
            }];
    }
}

static SCStreamConfiguration *config_for(size_t w, size_t h) {
    SCStreamConfiguration *c = [[SCStreamConfiguration alloc] init];
    c.width = w;
    c.height = h;
    c.pixelFormat = kCVPixelFormatType_32BGRA;
    // No colour space here: asking for sRGB makes the system dither the conversion, which adds
    // noise. The pixels come in the display's own colours and copy_rgba converts them exactly.
    c.showsCursor = NO;
    c.captureResolution = SCCaptureResolutionBest;
    c.ignoreShadowsSingleWindow = YES;
    return c;
}

static CVPixelBufferRef copy_pixels(CMSampleBufferRef sample) {
    CVPixelBufferRef px = sample ? CMSampleBufferGetImageBuffer(sample) : NULL;
    return px ? CVPixelBufferRetain(px) : NULL;
}

void kliq_frames_release(void) {
    for (uint32_t i = 0; i < g_frame_count; i++) CVPixelBufferRelease(g_frames[i].pixels);
    g_frame_count = 0;
}

int32_t kliq_capture(void) {
    @autoreleasepool {
        kliq_frames_release();
        if (!kliq_capture_allowed()) return KLIQ_ERR_PERMISSION;
        int32_t err = KLIQ_ERR_FAILED;
        SCShareableContent *content = kliq_mac_shareable(false, &err);
        if (!content) return err;
        NSArray<SCWindow *> *hidden = left_out_in(content);
        if (!hidden) {
            content = kliq_mac_shareable(true, &err);
            if (!content) return err;
            hidden = left_out_in(content) ?: @[];
        }
        NSMutableArray<SCContentFilter *> *filters = [NSMutableArray array];
        NSMutableArray<NSNumber *> *ids = [NSMutableArray array];
        for (NSScreen *screen in NSScreen.screens) {
            for (SCDisplay *d in content.displays) {
                if (d.displayID != screen_id(screen) || filters.count >= MAX_FRAMES) continue;
                [filters addObject:[[SCContentFilter alloc] initWithDisplay:d excludingWindows:hidden]];
                [ids addObject:@(d.displayID)];
            }
        }
        // Every display is asked at once, so the frames belong to the same moment.
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        NSMutableArray *shots = [NSMutableArray array];
        for (NSUInteger i = 0; i < filters.count; i++) [shots addObject:NSNull.null];
        for (NSUInteger i = 0; i < filters.count; i++) {
            SCContentFilter *f = filters[i];
            size_t w = (size_t)lround(f.contentRect.size.width * f.pointPixelScale);
            size_t h = (size_t)lround(f.contentRect.size.height * f.pointPixelScale);
            [SCScreenshotManager captureSampleBufferWithFilter:f configuration:config_for(w, h)
                completionHandler:^(CMSampleBufferRef sample, NSError *error) {
                    (void)error;
                    CVPixelBufferRef px = sample ? CMSampleBufferGetImageBuffer(sample) : NULL;
                    if (px) @synchronized(shots) { shots[i] = (__bridge id)px; }
                    dispatch_semaphore_signal(sem);
                }];
        }
        for (NSUInteger i = 0; i < filters.count; i++) if (!wait_for(sem)) return KLIQ_ERR_TIMEOUT;
        for (NSUInteger i = 0; i < filters.count; i++) {
            id px = shots[i];
            if (px == NSNull.null) continue;
            g_frames[g_frame_count++] = (Frame){
                .display = ids[i].unsignedIntValue,
                .colours = ids[i].unsignedIntValue,
                .pixels = CVPixelBufferRetain((__bridge CVPixelBufferRef)px),
            };
        }
        if (g_frame_count == 0) { g_content = nil; return KLIQ_ERR_FAILED; }
        return (int32_t)g_frame_count;
    }
}

int32_t kliq_capture_window(uint64_t wid) {
    @autoreleasepool {
        kliq_frames_release();
        if (!kliq_capture_allowed()) return KLIQ_ERR_PERMISSION;
        int32_t err = KLIQ_ERR_FAILED;
        SCShareableContent *content = kliq_mac_shareable(true, &err);
        if (!content) return err;
        for (SCWindow *win in content.windows) {
            if (win.windowID != (CGWindowID)wid) continue;
            SCContentFilter *f = [[SCContentFilter alloc] initWithDesktopIndependentWindow:win];
            size_t w = (size_t)lround(f.contentRect.size.width * f.pointPixelScale);
            size_t h = (size_t)lround(f.contentRect.size.height * f.pointPixelScale);
            dispatch_semaphore_t sem = dispatch_semaphore_create(0);
            __block CVPixelBufferRef px = NULL;
            [SCScreenshotManager captureSampleBufferWithFilter:f configuration:config_for(w, h)
                completionHandler:^(CMSampleBufferRef sample, NSError *error) {
                    (void)error;
                    px = copy_pixels(sample);
                    dispatch_semaphore_signal(sem);
                }];
            if (!wait_for(sem)) return KLIQ_ERR_TIMEOUT;
            if (!px) return KLIQ_ERR_FAILED;
            CGDirectDisplayID on = CGMainDisplayID();
            uint32_t found = 0;
            CGPoint mid = CGPointMake(CGRectGetMidX(win.frame), CGRectGetMidY(win.frame));
            if (CGGetDisplaysWithPoint(mid, 1, &on, &found) != kCGErrorSuccess || found == 0) on = CGMainDisplayID();
            g_frames[0] = (Frame){ .display = 0, .colours = on, .pixels = px };
            g_frame_count = 1;
            return 1;
        }
        return KLIQ_ERR_FAILED;
    }
}

// Turns BGRA in `space` into sRGB RGBA without dithering. Converters are kept: making one is slow.
static bool to_srgb(const vImage_Buffer *src, CGColorSpaceRef space, const vImage_Buffer *dst) {
    static CGColorSpaceRef known;
    static vImageConverterRef converter;
    if (!converter || !known || !CFEqual(known, space)) {
        if (converter) vImageConverter_Release(converter);
        if (known) CGColorSpaceRelease(known);
        known = CGColorSpaceRetain(space);
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        vImage_CGImageFormat from = { .bitsPerComponent = 8, .bitsPerPixel = 32, .colorSpace = space,
            .bitmapInfo = (CGBitmapInfo)kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little };
        vImage_CGImageFormat to = { .bitsPerComponent = 8, .bitsPerPixel = 32, .colorSpace = srgb,
            .bitmapInfo = (CGBitmapInfo)kCGImageAlphaLast };
        converter = vImageConverter_CreateWithCGImageFormat(&from, &to, NULL, kvImageNoFlags, NULL);
        CGColorSpaceRelease(srgb);
    }
    return converter && vImageConvert_AnyToAny(converter, src, dst, NULL, kvImageNoFlags) == kvImageNoError;
}

// Writes a pixel buffer as tight sRGB RGBA with straight alpha. The display is named because
// single-window captures are labelled sRGB although their pixels are in the display's colours.
static size_t copy_rgba(CVPixelBufferRef px, CGDirectDisplayID display, uint8_t *out, size_t cap) {
    size_t w = CVPixelBufferGetWidth(px), h = CVPixelBufferGetHeight(px), need = w * h * 4;
    if (cap < need || CVPixelBufferLockBaseAddress(px, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) return need;
    vImage_Buffer src = { CVPixelBufferGetBaseAddress(px), h, w, CVPixelBufferGetBytesPerRow(px) };
    vImage_Buffer dst = { out, h, w, w * 4 };
    CGColorSpaceRef space = CGDisplayCopyColorSpace(display);
    if (!to_srgb(&src, space, &dst)) need = 0;
    CGColorSpaceRelease(space);
    CVPixelBufferUnlockBaseAddress(px, kCVPixelBufferLock_ReadOnly);
    return need;
}

uint32_t kliq_frame_info(uint32_t index, KliqFrame *out) {
    if (index >= g_frame_count || !out) return 0;
    *out = (KliqFrame){
        .display = g_frames[index].display,
        .px_w = (uint32_t)CVPixelBufferGetWidth(g_frames[index].pixels),
        .px_h = (uint32_t)CVPixelBufferGetHeight(g_frames[index].pixels),
    };
    return 1;
}

size_t kliq_frame_copy(uint32_t index, uint8_t *out, size_t cap) {
    if (index >= g_frame_count) return 0;
    return copy_rgba(g_frames[index].pixels, g_frames[index].colours, out, cap);
}

NSArray<SCRunningApplication *> *kliq_mac_own_app(SCShareableContent *content) {
    for (SCRunningApplication *app in content.applications) if (app.processID == getpid()) return @[ app ];
    return @[];
}

int32_t kliq_capture_area(uint32_t display, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint8_t *out, size_t cap) {
    @autoreleasepool {
        if (!kliq_capture_allowed()) return KLIQ_ERR_PERMISSION;
        if (w == 0 || h == 0 || cap < (size_t)w * h * 4) return KLIQ_ERR_FAILED;
        int32_t err = KLIQ_ERR_FAILED;
        SCShareableContent *content = kliq_mac_shareable(false, &err);
        // Kliq's own scrolling controls can sit over the area, so leave this app out. A list made
        // before Kliq had a window on screen doesn't know it.
        NSArray<SCRunningApplication *> *own = kliq_mac_own_app(content);
        if (content && own.count == 0) {
            content = kliq_mac_shareable(true, &err);
            own = kliq_mac_own_app(content);
        }
        if (!content) return err;
        for (SCDisplay *d in content.displays) {
            if (d.displayID != display) continue;
            SCContentFilter *f = [[SCContentFilter alloc] initWithDisplay:d excludingApplications:own exceptingWindows:@[]];
            CGFloat s = f.pointPixelScale;
            SCStreamConfiguration *c = config_for(w, h);
            c.sourceRect = CGRectMake(x / s, y / s, w / s, h / s);
            dispatch_semaphore_t sem = dispatch_semaphore_create(0);
            __block CVPixelBufferRef px = NULL;
            [SCScreenshotManager captureSampleBufferWithFilter:f configuration:c
                completionHandler:^(CMSampleBufferRef sample, NSError *error) {
                    (void)error;
                    px = copy_pixels(sample);
                    dispatch_semaphore_signal(sem);
                }];
            if (!wait_for(sem)) return KLIQ_ERR_TIMEOUT;
            if (!px) return KLIQ_ERR_FAILED;
            bool fits = CVPixelBufferGetWidth(px) == w && CVPixelBufferGetHeight(px) == h;
            if (fits) copy_rgba(px, d.displayID, out, cap);
            CVPixelBufferRelease(px);
            return fits ? KLIQ_OK : KLIQ_ERR_FAILED;
        }
        return KLIQ_ERR_FAILED;
    }
}
