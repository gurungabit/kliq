// Newer versions: fetching a file and putting the app from a disk image in the place of this one.
#import "kliq_mac.h"
#import <Security/Security.h>
#include <stdatomic.h>
#include <unistd.h>

static atomic_bool g_busy;

static void finish(uint32_t id) {
    atomic_store(&g_busy, false);
    kliq_mac_push(KLIQ_EVENT_UPDATE, id, kliq_now_ns());
}

// The app to replace; nil for a copy that isn't installed anywhere.
static NSString *installed(void) {
    NSString *app = NSBundle.mainBundle.bundlePath, *folder = app.stringByDeletingLastPathComponent;
    if (![app.pathExtension isEqualToString:@"app"]) return nil;
    // Run from the disk image, or from the copy macOS makes of an app that was only just downloaded.
    if ([app hasPrefix:@"/Volumes/"] || [app containsString:@"/AppTranslocation/"]) return nil;
    NSFileManager *files = NSFileManager.defaultManager;
    if ([files fileExistsAtPath:[folder stringByAppendingPathComponent:@"../app/main.blood"]]) return nil;
    return [files isWritableFileAtPath:folder] && [files isWritableFileAtPath:app] ? app : nil;
}

size_t kliq_update_ending(uint8_t *out, size_t cap) {
    @autoreleasepool { return kliq_mac_copy_text(installed() ? @".dmg" : @"", out, cap); }
}

uint32_t kliq_fetch(const uint8_t *url, size_t url_len, const uint8_t *path, size_t path_len, uint64_t most) {
    @autoreleasepool {
        NSURL *from = [NSURL URLWithString:kliq_mac_text(url, url_len)];
        NSURL *to = [NSURL fileURLWithPath:kliq_mac_text(path, path_len)];
        bool local = [from.scheme isEqualToString:@"http"] && [from.host isEqualToString:@"127.0.0.1"];
        if (!from || (!local && ![from.scheme isEqualToString:@"https"]) || atomic_exchange(&g_busy, true)) return 0;
        // Keeps no cookies and no copies.
        NSURLSessionConfiguration *how = NSURLSessionConfiguration.ephemeralSessionConfiguration;
        how.timeoutIntervalForRequest = 30;
        how.timeoutIntervalForResource = 900;
        how.HTTPAdditionalHeaders = @{ @"User-Agent" : @"Kliq" };
        NSURLSession *session = [NSURLSession sessionWithConfiguration:how];
        [[session downloadTaskWithURL:from completionHandler:^(NSURL *file, NSURLResponse *answer, NSError *err) {
            NSFileManager *files = NSFileManager.defaultManager;
            bool ok = file && !err && [answer isKindOfClass:NSHTTPURLResponse.class] && ((NSHTTPURLResponse *)answer).statusCode == 200
                && [files attributesOfItemAtPath:file.path error:nil].fileSize <= most;
            [files removeItemAtURL:to error:nil];
            ok = ok && [files moveItemAtURL:file toURL:to error:nil];
            finish(ok ? KLIQ_UPDATE_FETCHED : KLIQ_UPDATE_LOST);
        }] resume];
        [session finishTasksAndInvalidate];
        return 1;
    }
}

static bool run(NSString *program, NSArray<NSString *> *args) {
    NSTask *task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:program];
    task.arguments = args;
    task.standardInput = task.standardOutput = task.standardError = NSFileHandle.fileHandleWithNullDevice;
    if (![task launchAndReturnError:nil]) return false;
    [task waitUntilExit];
    return task.terminationStatus == 0;
}

// Whether the app at `path` is a whole Kliq that may follow this one. macOS ties the permission to
// record the screen to the certificate an app is signed with, so an app signed with one must not
// give way to anything else. Without one there is nothing to compare.
static bool may_follow(NSString *path) {
    SecStaticCodeRef next = NULL, mine = NULL;
    SecCodeRef me = NULL;
    SecRequirementRef wanted = NULL;
    CFDictionaryRef about = NULL;
    bool ok = [[NSBundle bundleWithPath:path].bundleIdentifier isEqualToString:NSBundle.mainBundle.bundleIdentifier]
        && SecStaticCodeCreateWithPath((__bridge CFURLRef)[NSURL fileURLWithPath:path], kSecCSDefaultFlags, &next) == errSecSuccess
        && SecCodeCopySelf(kSecCSDefaultFlags, &me) == errSecSuccess
        && SecCodeCopyStaticCode(me, kSecCSDefaultFlags, &mine) == errSecSuccess
        && SecCodeCopySigningInformation(mine, kSecCSSigningInformation, &about) == errSecSuccess;
    if (ok && [((__bridge NSDictionary *)about)[(__bridge NSString *)kSecCodeInfoCertificates] count] > 0)
        ok = SecCodeCopyDesignatedRequirement(mine, kSecCSDefaultFlags, &wanted) == errSecSuccess;
    ok = ok && SecStaticCodeCheckValidity(next, kSecCSCheckAllArchitectures | kSecCSStrictValidate, wanted) == errSecSuccess;
    if (about) CFRelease(about);
    if (wanted) CFRelease(wanted);
    if (mine) CFRelease(mine);
    if (me) CFRelease(me);
    if (next) CFRelease(next);
    return ok;
}

static bool place(NSString *image, NSString *app) {
    NSFileManager *files = NSFileManager.defaultManager;
    NSString *mount = [image.stringByDeletingLastPathComponent stringByAppendingPathComponent:@"mounted"];
    // Next to the app, so that moving it there is a single step.
    NSString *folder = app.stringByDeletingLastPathComponent;
    NSString *fresh = [folder stringByAppendingPathComponent:@".Kliq.new.app"], *old = [folder stringByAppendingPathComponent:@".Kliq.old.app"];
    [files createDirectoryAtPath:mount withIntermediateDirectories:YES attributes:nil error:nil];
    [files removeItemAtPath:fresh error:nil];
    [files removeItemAtPath:old error:nil];
    if (!run(@"/usr/bin/hdiutil", @[ @"attach", @"-nobrowse", @"-readonly", @"-noautoopen", @"-mountpoint", mount, image ])) return false;
    bool ok = run(@"/usr/bin/ditto", @[ [mount stringByAppendingPathComponent:@"Kliq.app"], fresh ]);
    run(@"/usr/bin/hdiutil", @[ @"detach", @"-force", mount ]);
    ok = ok && may_follow(fresh) && [files moveItemAtPath:app toPath:old error:nil];
    if (ok && ![files moveItemAtPath:fresh toPath:app error:nil]) {
        [files moveItemAtPath:old toPath:app error:nil];
        ok = false;
    }
    [files removeItemAtPath:ok ? old : fresh error:nil];
    return ok;
}

uint32_t kliq_update_place(const uint8_t *file, size_t len) {
    @autoreleasepool {
        NSString *image = kliq_mac_text(file, len), *app = installed();
        if (!app || atomic_exchange(&g_busy, true)) return 0;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            finish(place(image, app) ? KLIQ_UPDATE_PLACED : KLIQ_UPDATE_REFUSED);
        });
        return 1;
    }
}

uint32_t kliq_update_restart(void) {
    @autoreleasepool {
        NSTask *task = [NSTask new];
        task.executableURL = [NSURL fileURLWithPath:@"/bin/sh"];
        task.arguments = @[ @"-c", @"while kill -0 \"$1\" 2>/dev/null; do sleep 0.2; done; exec /usr/bin/open \"$2\" --args --login", @"kliq-update",
            [NSString stringWithFormat:@"%d", getpid()], NSBundle.mainBundle.bundlePath ];
        return [task launchAndReturnError:nil] ? 1u : 0u;
    }
}

void kliq_open_page(const uint8_t *url, size_t len) {
    @autoreleasepool {
        NSURL *page = [NSURL URLWithString:kliq_mac_text(url, len)];
        if ([page.scheme hasPrefix:@"http"]) [NSWorkspace.sharedWorkspace openURL:page];
    }
}
