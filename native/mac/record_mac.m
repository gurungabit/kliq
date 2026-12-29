// Screen recording: ScreenCaptureKit delivers the frames and AVAssetWriter puts them in an MP4.
//
// The system has a simpler recorder of its own, but its file is lost when the program dies. Here the
// writer hands over a finished piece every few seconds and Kliq adds it to the file, so a long
// recording survives a crash or a power cut. (`movieFragmentInterval` promises the same, but with
// sound it fails now and then with error -16341.) At the end the pieces become an ordinary MP4.
#import "kliq_mac.h"
#import <AVFoundation/AVFoundation.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <fcntl.h>
#import <unistd.h>

// What H.264 decoders everywhere can play; larger pictures are scaled down to it.
static const double MAX_W = 4096, MAX_H = 2304;
static const int PIECE_S = 4;

@interface KliqRecorder : NSObject <SCStreamOutput, SCStreamDelegate, AVAssetWriterDelegate>
@property (nonatomic, strong) SCStream *stream;
@property (nonatomic, strong) dispatch_queue_t queue;  // everything below is only touched on it
@property (nonatomic, strong) AVAssetWriter *writer;
@property (nonatomic, strong) AVAssetWriterInput *video, *sound;
@property (nonatomic, strong) AVAssetWriterInputPixelBufferAdaptor *frames;
@property (nonatomic, strong) dispatch_source_t beat;
@property (nonatomic, strong) id<NSObject> awake;
@property (nonatomic, strong) dispatch_semaphore_t complete;
@property (nonatomic) CVPixelBufferRef last;
@property (nonatomic) CMTime first_time, last_time;  // the video starts with the first frame at 0
@property (nonatomic, strong) NSURL *url;
@property (nonatomic) int file;  // only touched by the writer
@property (nonatomic) bool started, ending;
@property (nonatomic) KliqRecord what;
@property (nonatomic) uint64_t beats;
@property (nonatomic, strong) NSMutableSet<NSNumber *> *left_out;  // only touched on the main thread
@end

// Kliq as a whole is left out, so the reminder and everything else that opens later is too, and
// so are `windows`, which belong to other apps.
static SCContentFilter *display_filter(SCShareableContent *content, uint32_t display, NSSet<NSNumber *> *windows) {
    NSMutableArray<SCWindow *> *also = [NSMutableArray array];
    for (SCWindow *w in content.windows)
        if ([windows containsObject:@(w.windowID)]) [also addObject:w];
    for (SCDisplay *d in content.displays)
        if (d.displayID == display)
            return [[SCContentFilter alloc] initWithDisplay:d excludingApplications:kliq_mac_own_app(content) exceptingWindows:also];
    return nil;
}

// Also what is hidden now, such as the menu bar over a full-screen app.
static void list_everything(void (^then)(SCShareableContent *)) {
    [SCShareableContent getShareableContentExcludingDesktopWindows:NO onScreenWindowsOnly:NO completionHandler:^(SCShareableContent *content, NSError *error) {
        (void)error;
        then(content);
    }];
}

static KliqRecorder *g_recorder;

@implementation KliqRecorder
// False when the file can't be written any more.
- (bool)add:(CVPixelBufferRef)px at:(CMTime)t {
    if (self.ending || (self.started && CMTIME_COMPARE_INLINE(t, <=, self.last_time))) return true;
    if (!self.started) {
        [self.writer startSessionAtSourceTime:kCMTimeZero];
        self.first_time = t;
        self.started = true;
        kliq_mac_push(KLIQ_EVENT_RECORD, KLIQ_RECORD_STARTED, kliq_now_ns());
    }
    // A frame the encoder has no room for is dropped; waiting would delay all later ones.
    if (self.video.readyForMoreMediaData && ![self.frames appendPixelBuffer:px withPresentationTime:CMTimeSubtract(t, self.first_time)]) return false;
    self.last_time = t;
    if (px != self.last) {
        CVPixelBufferRelease(self.last);
        self.last = CVPixelBufferRetain(px);
    }
    return true;
}

- (void)addSound:(CMSampleBufferRef)sample {
    CMTime t = CMTimeSubtract(CMSampleBufferGetPresentationTimeStamp(sample), self.first_time);
    if (CMTIME_COMPARE_INLINE(t, <, kCMTimeZero)) return;
    CMSampleTimingInfo timing = { .duration = CMTimeMake(1, 48000), .presentationTimeStamp = t, .decodeTimeStamp = kCMTimeInvalid };
    CMSampleBufferRef moved = NULL;
    if (CMSampleBufferCreateCopyWithNewTiming(NULL, sample, 1, &timing, &moved) != noErr) return;
    if (![self.sound appendSampleBuffer:moved]) [self end:KLIQ_RECORD_CUT];
    CFRelease(moved);
}

- (void)assetWriter:(AVAssetWriter *)writer didOutputSegmentData:(NSData *)data segmentType:(AVAssetSegmentType)type {
    const uint8_t *p = data.bytes;
    size_t left = data.length;
    while (left > 0) {
        ssize_t n = write(self.file, p, left);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {  // the disk is full or gone; everything before still plays
            dispatch_async(self.queue, ^{ [self end:KLIQ_RECORD_CUT]; });
            return;
        }
        p += n;
        left -= (size_t)n;
    }
    fsync(self.file);
}

- (void)stream:(SCStream *)stream didOutputSampleBuffer:(CMSampleBufferRef)sample ofType:(SCStreamOutputType)type {
    if (self.ending || !CMSampleBufferIsValid(sample)) return;
    if (type == SCStreamOutputTypeAudio) {
        if (self.started && self.sound.readyForMoreMediaData) [self addSound:sample];
        return;
    }
    NSArray *infos = (__bridge NSArray *)CMSampleBufferGetSampleAttachmentsArray(sample, false);
    if ([infos.firstObject[SCStreamFrameInfoStatus] integerValue] != SCFrameStatusComplete) return;
    CVPixelBufferRef px = CMSampleBufferGetImageBuffer(sample);
    if (!px) return;
    // The pixels are sRGB as asked, but come labelled with the curve for television, and the writer
    // would brighten them on the way to sRGB.
    CVBufferSetAttachment(px, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_sRGB, kCVAttachmentMode_ShouldPropagate);
    if (![self add:px at:CMSampleBufferGetPresentationTimeStamp(sample)]) [self end:KLIQ_RECORD_CUT];
}

// The window closed, the display went away, or the user stopped it from the menu bar.
- (void)stream:(SCStream *)stream didStopWithError:(NSError *)error {
    dispatch_async(self.queue, ^{ [self end:error.code == SCStreamErrorUserStopped ? KLIQ_RECORD_DONE : KLIQ_RECORD_CUT]; });
}

// Frames only come when the picture changes. A still screen gets one a second, so the file keeps
// growing, its index stays fresh and players can jump into it.
- (void)keepGoing {
    if (++self.beats % 4 == 0 && !self.what.window) dispatch_async(dispatch_get_main_queue(), ^{ [self hideTray]; });
    if (!self.started || self.ending) return;
    CMTime now = CMClockGetTime(CMClockGetHostTimeClock());
    if (CMTimeGetSeconds(CMTimeSubtract(now, self.last_time)) >= 1.0 && ![self add:self.last at:now]) [self end:KLIQ_RECORD_CUT];
}

// A display that was connected later has a menu bar of its own.
- (void)hideTray {
    NSSet<NSNumber *> *now = kliq_mac_tray_windows();
    if (g_recorder != self || [now isSubsetOfSet:self.left_out]) return;
    [self.left_out unionSet:now];
    NSSet<NSNumber *> *all = [self.left_out copy];
    list_everything(^(SCShareableContent *content) {
        SCContentFilter *filter = display_filter(content, self.what.display, all);
        if (filter) [self.stream updateContentFilter:filter completionHandler:nil];
    });
}

- (void)end:(uint32_t)how {
    if (self.ending) return;
    if (self.started) (void)[self add:self.last at:CMClockGetTime(CMClockGetHostTimeClock())];
    self.ending = true;
    dispatch_source_cancel(self.beat);
    [self.stream stopCaptureWithCompletionHandler:nil];  // harmless when it already stopped
    void (^done)(uint32_t) = ^(uint32_t result) {
        dispatch_async(self.queue, ^{
            CVPixelBufferRelease(self.last);
            self.last = NULL;
            [NSProcessInfo.processInfo endActivity:self.awake];
            dispatch_semaphore_signal(self.complete);
            dispatch_async(dispatch_get_main_queue(), ^{ if (g_recorder == self) g_recorder = nil; });
            kliq_mac_push(KLIQ_EVENT_RECORD, result, kliq_now_ns());
        });
    };
    if (!self.started) {
        [self.writer cancelWriting];
        close(self.file);
        unlink(self.url.fileSystemRepresentation);
        done(KLIQ_RECORD_FAILED);
        return;
    }
    if (self.writer.status == AVAssetWriterStatusWriting) {
        [self.video markAsFinished];
        [self.sound markAsFinished];
        [self.writer finishWritingWithCompletionHandler:^{
            // Even a failed end leaves everything up to the last piece readable.
            uint32_t result = self.writer.status == AVAssetWriterStatusCompleted ? how : KLIQ_RECORD_CUT;
            close(self.file);
            [self repackThen:^{ done(result); }];
        }];
    } else {
        close(self.file);
        [self repackThen:^{ done(KLIQ_RECORD_CUT); }];
    }
}

// Puts the pieces into an ordinary MP4 with one index, which more programs understand. Nothing is
// encoded again. The pieces stay as they are when there is no room for both or anything goes wrong.
- (void)repackThen:(void (^)(void))then {
    NSNumber *size = nil;
    [self.url getResourceValue:&size forKey:NSURLFileSizeKey error:nil];
    NSString *path = self.url.path;
    if (kliq_free_space((const uint8_t *)path.UTF8String, strlen(path.UTF8String)) < size.unsignedLongLongValue + 500000000) { then(); return; }
    NSURL *whole = [self.url.URLByDeletingLastPathComponent URLByAppendingPathComponent:[NSString stringWithFormat:@".%@.part", self.url.lastPathComponent]];
    AVAssetExportSession *export = [AVAssetExportSession exportSessionWithAsset:[AVURLAsset assetWithURL:self.url] presetName:AVAssetExportPresetPassthrough];
    if (!export) { then(); return; }
    [NSFileManager.defaultManager removeItemAtURL:whole error:nil];
    export.outputURL = whole;
    export.outputFileType = AVFileTypeMPEG4;
    export.shouldOptimizeForNetworkUse = NO;
    [export exportAsynchronouslyWithCompletionHandler:^{
        if (export.status != AVAssetExportSessionStatusCompleted || rename(whole.fileSystemRepresentation, self.url.fileSystemRepresentation) != 0)
            [NSFileManager.defaultManager removeItemAtURL:whole error:nil];
        then();
    }];
}
@end

uint32_t kliq_record_can(void) { return KLIQ_CAN_RECORD | KLIQ_CAN_RECORD_SOUND | KLIQ_CAN_HIDE_OWN; }

static SCContentFilter *filter_for(const KliqRecord *what, NSSet<NSNumber *> *left_out, int32_t *err) {
    __block SCShareableContent *content = nil;
    dispatch_semaphore_t got = dispatch_semaphore_create(0);
    list_everything(^(SCShareableContent *c) { content = c; dispatch_semaphore_signal(got); });
    if (dispatch_semaphore_wait(got, dispatch_time(DISPATCH_TIME_NOW, 5 * (int64_t)NSEC_PER_SEC)) != 0) { *err = KLIQ_ERR_TIMEOUT; return nil; }
    if (what->window) {
        for (SCWindow *w in content.windows)
            if (w.windowID == (CGWindowID)what->window) return [[SCContentFilter alloc] initWithDesktopIndependentWindow:w];
        return nil;
    }
    return display_filter(content, what->display, left_out);
}

int32_t kliq_record_start(const KliqRecord *what, const uint8_t *path, size_t len) {
    @autoreleasepool {
        if (g_recorder || !what || what->w < 2 || what->h < 2) return KLIQ_ERR_FAILED;
        if (!kliq_capture_allowed()) return KLIQ_ERR_PERMISSION;
        int32_t err = KLIQ_ERR_FAILED;
        NSMutableSet<NSNumber *> *left_out = [kliq_mac_tray_windows() mutableCopy];
        SCContentFilter *filter = filter_for(what, left_out, &err);
        if (!filter) return err;

        double pw = what->w, ph = what->h;
        if (what->window) {
            // The whole window, also where it reaches past the display.
            pw = filter.contentRect.size.width * filter.pointPixelScale;
            ph = filter.contentRect.size.height * filter.pointPixelScale;
            if (pw < 2 || ph < 2) return KLIQ_ERR_FAILED;
        }
        double k = MIN(1.0, MIN(MAX_W / MAX(pw, ph), MAX_H / MIN(pw, ph)));
        size_t w = MAX((size_t)(pw * k) / 2 * 2, 2), h = MAX((size_t)(ph * k) / 2 * 2, 2);
        SCStreamConfiguration *c = [SCStreamConfiguration new];
        c.width = w;
        c.height = h;
        c.minimumFrameInterval = CMTimeMake(1, 60);
        c.queueDepth = 8;  // one is always held for a still screen
        c.showsCursor = YES;
        c.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
        c.colorSpaceName = kCGColorSpaceSRGB;
        c.colorMatrix = kCGDisplayStreamYCbCrMatrix_ITU_R_709_2;
        c.captureResolution = SCCaptureResolutionBest;
        c.ignoreShadowsSingleWindow = YES;
        c.scalesToFit = YES;  // a window may change its size
        c.capturesAudio = what->sound != 0;
        c.excludesCurrentProcessAudio = YES;
        c.sampleRate = 48000;
        c.channelCount = 2;
        if (!what->window) {
            CGFloat s = filter.pointPixelScale;
            c.sourceRect = CGRectMake(what->x / s, what->y / s, what->w / s, what->h / s);
        }

        NSURL *url = [NSURL fileURLWithPath:kliq_mac_text(path, len)];
        NSError *error = nil;
        KliqRecorder *r = [KliqRecorder new];
        r.what = *what;
        r.left_out = left_out;
        r.url = url;
        r.writer = [[AVAssetWriter alloc] initWithContentType:UTTypeMPEG4Movie];
        r.writer.delegate = r;
        r.writer.outputFileTypeProfile = AVFileTypeProfileMPEG4AppleHLS;
        r.writer.preferredOutputSegmentInterval = CMTimeMake(PIECE_S, 1);
        r.writer.initialSegmentStartTime = kCMTimeZero;
        // About 12 megabits a second for a full 14-inch Retina display. A still screen needs far less.
        double bits = MAX(1.5e6, (double)w * (double)h * 1.6);
        r.video = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:@{
            AVVideoCodecKey: AVVideoCodecTypeH264,
            AVVideoWidthKey: @(w),
            AVVideoHeightKey: @(h),
            AVVideoColorPropertiesKey: @{
                AVVideoColorPrimariesKey: AVVideoColorPrimaries_ITU_R_709_2,
                AVVideoTransferFunctionKey: AVVideoTransferFunction_IEC_sRGB,
                AVVideoYCbCrMatrixKey: AVVideoYCbCrMatrix_ITU_R_709_2,
            },
            AVVideoCompressionPropertiesKey: @{
                AVVideoAverageBitRateKey: @(bits),
                AVVideoProfileLevelKey: AVVideoProfileLevelH264HighAutoLevel,
                AVVideoExpectedSourceFrameRateKey: @60,
                AVVideoMaxKeyFrameIntervalDurationKey: @2,
                AVVideoAllowFrameReorderingKey: @NO,  // frames come unevenly, and pieces must not wait for later ones
            },
        }];
        r.video.expectsMediaDataInRealTime = YES;
        r.frames = [AVAssetWriterInputPixelBufferAdaptor assetWriterInputPixelBufferAdaptorWithAssetWriterInput:r.video sourcePixelBufferAttributes:nil];
        if (![r.writer canAddInput:r.video]) return KLIQ_ERR_FAILED;
        [r.writer addInput:r.video];
        if (what->sound) {
            r.sound = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeAudio outputSettings:@{
                AVFormatIDKey: @(kAudioFormatMPEG4AAC), AVSampleRateKey: @48000, AVNumberOfChannelsKey: @2, AVEncoderBitRateKey: @160000,
            }];
            r.sound.expectsMediaDataInRealTime = YES;
            if ([r.writer canAddInput:r.sound]) [r.writer addInput:r.sound];
        }
        r.queue = dispatch_queue_create("app.kliq.record", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0));
        r.complete = dispatch_semaphore_create(0);
        r.stream = [[SCStream alloc] initWithFilter:filter configuration:c delegate:r];
        if (![r.stream addStreamOutput:r type:SCStreamOutputTypeScreen sampleHandlerQueue:r.queue error:&error]) return KLIQ_ERR_FAILED;
        if (what->sound && ![r.stream addStreamOutput:r type:SCStreamOutputTypeAudio sampleHandlerQueue:r.queue error:&error]) return KLIQ_ERR_FAILED;
        r.file = open(url.fileSystemRepresentation, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        if (r.file < 0) return KLIQ_ERR_FAILED;
        if (![r.writer startWriting]) {
            close(r.file);
            unlink(url.fileSystemRepresentation);
            return KLIQ_ERR_FAILED;
        }

        // The Mac must not fall asleep in the middle, and a sleeping display shows nothing.
        r.awake = [NSProcessInfo.processInfo beginActivityWithOptions:NSActivityUserInitiated | NSActivityIdleDisplaySleepDisabled reason:@"Recording the screen"];
        r.beat = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, r.queue);
        dispatch_source_set_timer(r.beat, DISPATCH_TIME_NOW, NSEC_PER_SEC / 2, NSEC_PER_SEC / 10);
        __weak KliqRecorder *weak = r;
        dispatch_source_set_event_handler(r.beat, ^{ [weak keepGoing]; });
        dispatch_resume(r.beat);
        g_recorder = r;
        [r.stream startCaptureWithCompletionHandler:^(NSError *failed) {
            if (failed) dispatch_async(r.queue, ^{ [r end:KLIQ_RECORD_CUT]; });
        }];
        return KLIQ_OK;
    }
}

void kliq_record_stop(void) {
    KliqRecorder *r = g_recorder;
    if (r) dispatch_async(r.queue, ^{ [r end:KLIQ_RECORD_DONE]; });
}

void kliq_record_wait(void) {
    KliqRecorder *r = g_recorder;
    if (r) dispatch_semaphore_wait(r.complete, dispatch_time(DISPATCH_TIME_NOW, 60 * (int64_t)NSEC_PER_SEC));
}

uint64_t kliq_free_space(const uint8_t *path, size_t len) {
    @autoreleasepool {
        NSURL *url = [NSURL fileURLWithPath:kliq_mac_text(path, len)];
        NSNumber *room = nil;
        // Counts what the system clears by itself when space is needed.
        if ([url getResourceValue:&room forKey:NSURLVolumeAvailableCapacityForImportantUsageKey error:nil] && room.longLongValue > 0) return room.unsignedLongLongValue;
        return [[NSFileManager.defaultManager attributesOfFileSystemForPath:url.path error:nil][NSFileSystemFreeSize] unsignedLongLongValue];
    }
}
