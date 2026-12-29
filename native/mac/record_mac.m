// Screen recording: ScreenCaptureKit delivers the frames and AVAssetWriter puts them in an MP4.
//
// The system has a simpler recorder of its own, but its file is lost when the program dies. Here the
// writer hands over a finished piece every few seconds and Kliq adds it to the file, so a long
// recording survives a crash or a power cut. (`movieFragmentInterval` promises the same, but with
// sound it fails now and then with error -16341.) At the end the pieces become an ordinary MP4.
//
// The microphone has a capture session of its own, so losing it never ends the recording.
#import "kliq_mac.h"
#import "mix.h"
#import <AVFoundation/AVFoundation.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <fcntl.h>
#import <unistd.h>

// What H.264 decoders everywhere can play; larger pictures are scaled down to it.
static const double MAX_W = 4096, MAX_H = 2304;
static const int PIECE_S = 4;
static const int64_t SECOND = 1000000000;

@interface KliqRecorder : NSObject <SCStreamOutput, SCStreamDelegate, AVAssetWriterDelegate, AVCaptureAudioDataOutputSampleBufferDelegate> {
@public
    KliqClock _clock;  // begins with the first frame
    KliqMix _mix;
}
@property (nonatomic, strong) SCStream *stream;
@property (nonatomic, strong) dispatch_queue_t queue;  // everything below is only touched on it
@property (nonatomic, strong) AVAssetWriter *writer;
@property (nonatomic, strong) AVAssetWriterInput *video, *sound;
@property (nonatomic, strong) AVAssetWriterInputPixelBufferAdaptor *frames;
@property (nonatomic, strong) dispatch_source_t beat;
@property (nonatomic, strong) id<NSObject> awake;
@property (nonatomic, strong) dispatch_semaphore_t complete;
@property (nonatomic) CVPixelBufferRef last;
@property (nonatomic) int64_t last_at;  // the place of the last frame in the recording
@property (nonatomic) CMFormatDescriptionRef sound_format;
@property (nonatomic, strong) dispatch_queue_t mic_queue;  // the two below only change on it
@property (strong) AVCaptureSession *mic;
@property (nonatomic, strong) NSString *mic_id;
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
// `t` is a time of kliq_now_ns, which is also the system's clock for frames. False when the file
// can't be written any more.
- (bool)add:(CVPixelBufferRef)px at:(int64_t)t {
    if (self.ending) return true;
    if (!self.started) {
        [self.writer startSessionAtSourceTime:kCMTimeZero];
        _clock = kliq_clock(t);
        self.last_at = -1;
        self.started = true;
        kliq_mac_push(KLIQ_EVENT_RECORD, KLIQ_RECORD_STARTED, kliq_now_ns());
    }
    // Also in a pause: the recording goes on with the picture as it is then.
    if (px != self.last) {
        CVPixelBufferRelease(self.last);
        self.last = CVPixelBufferRetain(px);
    }
    int64_t at = kliq_clock_place(&_clock, t);
    if (_clock.paused || t < _clock.from || at <= self.last_at) return true;
    // A frame the encoder has no room for is dropped; waiting would delay all later ones.
    if (self.video.readyForMoreMediaData && ![self.frames appendPixelBuffer:px withPresentationTime:CMTimeMake(at, SECOND)]) return false;
    self.last_at = at;
    return true;
}

- (void)dealloc {
    kliq_mix_close(&_mix);
    if (_sound_format) CFRelease(_sound_format);
}

- (void)pause:(bool)on {
    if (self.ending || !self.started || on == _clock.paused) return;
    int64_t now = (int64_t)kliq_now_ns();
    bool ok = true;
    if (on) {
        ok = [self add:self.last at:now];
        kliq_clock_pause(&_clock, now);
    } else {
        kliq_clock_resume(&_clock, now);
        kliq_mix_rejoin(&_mix);
        ok = [self add:self.last at:now];
    }
    if (!ok) { [self end:KLIQ_RECORD_CUT]; return; }
    kliq_mac_push(KLIQ_EVENT_RECORD, on ? KLIQ_RECORD_PAUSED : KLIQ_RECORD_RESUMED, (uint64_t)now);
}

// Puts one packet into the mix. Its samples are floats at 48 kHz, as both sources are asked for.
- (void)hear:(CMSampleBufferRef)sample from:(int)source at:(CMTime)when {
    const AudioStreamBasicDescription *f = CMAudioFormatDescriptionGetStreamBasicDescription(CMSampleBufferGetFormatDescription(sample));
    int64_t t = CMTimeConvertScale(when, (int32_t)SECOND, kCMTimeRoundingMethod_Default).value;
    if (!f || f->mSampleRate != KLIQ_MIX_RATE || !(f->mFormatFlags & kAudioFormatFlagIsFloat) || f->mBitsPerChannel != 32) return;
    KliqCut cut = kliq_clock_cut(&_clock, t, CMSampleBufferGetNumSamples(sample));
    if (!self.started || cut.frames <= 0) return;
    struct { AudioBufferList list; AudioBuffer more; } room;  // two channels at most
    CMBlockBufferRef hold = NULL;
    // The call fails unless it is told the exact size.
    size_t size = 0;
    (void)CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(sample, &size, NULL, 0, NULL, NULL, 0, NULL);
    if (size > sizeof room) return;
    if (CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer(sample, NULL, &room.list, size, NULL, NULL, kCMSampleBufferFlag_AudioBufferList_Assure16ByteAlignment, &hold) != noErr) return;
    AudioBuffer *b = room.list.mBuffers;
    bool planar = room.list.mNumberBuffers > 1;
    size_t step = planar ? 1 : MAX(b[0].mNumberChannels, 1u);
    const float *left = b[0].mData, *right = planar ? b[1].mData : step > 1 ? left + 1 : left;
    if (left && right) kliq_mix_add(&_mix, source, cut.at, left + (size_t)cut.skip * step, right + (size_t)cut.skip * step, step, cut.frames);
    CFRelease(hold);
}

// Hands the mix to the encoder up to a place in the recording. What it has no room for waits.
- (void)writeSound:(int64_t)until {
    enum { MOST = 4800 };
    float mixed[MOST * 2];
    while (self.sound.readyForMoreMediaData) {
        CMTime at = CMTimeMake(_mix.done, KLIQ_MIX_RATE);
        size_t n = (size_t)kliq_mix_take(&_mix, until * KLIQ_MIX_RATE / SECOND, mixed, MOST), bytes = n * 2 * sizeof(float);
        if (n == 0) return;
        CMBlockBufferRef block = NULL;
        CMSampleBufferRef sample = NULL;
        bool ok = CMBlockBufferCreateWithMemoryBlock(NULL, NULL, bytes, NULL, NULL, 0, bytes, kCMBlockBufferAssureMemoryNowFlag, &block) == noErr
            && CMBlockBufferReplaceDataBytes(mixed, block, 0, bytes) == noErr
            && CMAudioSampleBufferCreateReadyWithPacketDescriptions(NULL, block, self.sound_format, (CMItemCount)n, at, NULL, &sample) == noErr
            && [self.sound appendSampleBuffer:sample];
        if (sample) CFRelease(sample);
        if (block) CFRelease(block);
        if (!ok) { [self end:KLIQ_RECORD_CUT]; return; }
    }
}

- (void)writeSound { if (self.sound && self.started && !self.ending) [self writeSound:kliq_clock_place(&_clock, (int64_t)kliq_now_ns() - KLIQ_MIX_LATE)]; }

// Listens to the microphone the user has chosen in the system's settings. Runs again when that
// changes, such as when headphones are put on.
- (void)openMic {
    AVCaptureDevice *device = [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeAudio];
    if (!device || [device.uniqueID isEqualToString:self.mic_id]) return;
    AVCaptureDeviceInput *input = [AVCaptureDeviceInput deviceInputWithDevice:device error:nil];
    if (!input) return;
    const AudioStreamBasicDescription *f = CMAudioFormatDescriptionGetStreamBasicDescription(device.activeFormat.formatDescription);
    AVCaptureAudioDataOutput *output = [AVCaptureAudioDataOutput new];
    output.audioSettings = @{
        AVFormatIDKey: @(kAudioFormatLinearPCM), AVSampleRateKey: @(KLIQ_MIX_RATE), AVNumberOfChannelsKey: f && f->mChannelsPerFrame == 2 ? @2 : @1,
        AVLinearPCMBitDepthKey: @32, AVLinearPCMIsFloatKey: @YES, AVLinearPCMIsNonInterleaved: @NO, AVLinearPCMIsBigEndianKey: @NO,
    };
    [output setSampleBufferDelegate:self queue:self.queue];
    if (!self.mic) self.mic = [AVCaptureSession new];
    [self.mic beginConfiguration];
    for (AVCaptureInput *old in self.mic.inputs) [self.mic removeInput:old];
    for (AVCaptureOutput *old in self.mic.outputs) [self.mic removeOutput:old];
    bool ok = [self.mic canAddInput:input];
    if (ok) [self.mic addInput:input];
    ok = ok && [self.mic canAddOutput:output];
    if (ok) [self.mic addOutput:output];
    [self.mic commitConfiguration];
    self.mic_id = ok ? device.uniqueID : nil;
    if (ok && !self.mic.running) [self.mic startRunning];
}

- (void)captureOutput:(AVCaptureOutput *)output didOutputSampleBuffer:(CMSampleBufferRef)sample fromConnection:(AVCaptureConnection *)connection {
    if (self.ending || !CMSampleBufferIsValid(sample)) return;
    CMTime t = CMSampleBufferGetPresentationTimeStamp(sample);
    // A session with only a microphone may run on the clock of that device.
    AVCaptureSession *mic = self.mic;
    CMClockRef clock = mic.synchronizationClock;
    if (clock) t = CMSyncConvertTime(t, clock, CMClockGetHostTimeClock());
    [self hear:sample from:KLIQ_MIX_MICROPHONE at:t];
    [self writeSound];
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
        [self hear:sample from:KLIQ_MIX_COMPUTER at:CMSampleBufferGetPresentationTimeStamp(sample)];
        [self writeSound];
        return;
    }
    NSArray *infos = (__bridge NSArray *)CMSampleBufferGetSampleAttachmentsArray(sample, false);
    if ([infos.firstObject[SCStreamFrameInfoStatus] integerValue] != SCFrameStatusComplete) return;
    CVPixelBufferRef px = CMSampleBufferGetImageBuffer(sample);
    if (!px) return;
    // The pixels are sRGB as asked, but come labelled with the curve for television, and the writer
    // would brighten them on the way to sRGB.
    CVBufferSetAttachment(px, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_sRGB, kCVAttachmentMode_ShouldPropagate);
    CMTime t = CMTimeConvertScale(CMSampleBufferGetPresentationTimeStamp(sample), (int32_t)SECOND, kCMTimeRoundingMethod_Default);
    if (![self add:px at:t.value]) [self end:KLIQ_RECORD_CUT];
}

// The window closed, the display went away, or the user stopped it from the menu bar.
- (void)stream:(SCStream *)stream didStopWithError:(NSError *)error {
    dispatch_async(self.queue, ^{ [self end:error.code == SCStreamErrorUserStopped ? KLIQ_RECORD_DONE : KLIQ_RECORD_CUT]; });
}

// Frames only come when the picture changes. A still screen gets one a second, so the file keeps
// growing, its index stays fresh and players can jump into it.
- (void)keepGoing {
    if (++self.beats % 4 == 0 && !self.what.window) dispatch_async(dispatch_get_main_queue(), ^{ [self hideTray]; });
    if (self.mic_queue && self.beats % 4 == 0 && !self.ending) dispatch_async(self.mic_queue, ^{ [self openMic]; });
    if (!self.started || self.ending) return;
    [self writeSound];
    int64_t now = (int64_t)kliq_now_ns();
    if (kliq_clock_place(&_clock, now) - self.last_at >= SECOND && ![self add:self.last at:now]) [self end:KLIQ_RECORD_CUT];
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
    if (self.started) {
        int64_t now = (int64_t)kliq_now_ns();
        (void)[self add:self.last at:now];
        self.ending = true;
        if (self.sound && self.writer.status == AVAssetWriterStatusWriting) [self writeSound:kliq_clock_place(&_clock, now)];
    }
    self.ending = true;
    if (self.mic_queue) dispatch_async(self.mic_queue, ^{ [self.mic stopRunning]; self.mic = nil; });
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

uint32_t kliq_record_can(void) { return KLIQ_CAN_RECORD | KLIQ_CAN_RECORD_SOUND | KLIQ_CAN_HIDE_OWN | KLIQ_CAN_RECORD_MIC; }

uint32_t kliq_mic_access(void) {
    @autoreleasepool {
        if ([AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio] == AVAuthorizationStatusAuthorized)
            return [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeAudio] ? KLIQ_MIC_READY : KLIQ_MIC_NONE;
        return KLIQ_MIC_ASK;
    }
}

void kliq_mic_ask(void) {
    @autoreleasepool {
        // Without this text in Info.plist, as when the bare program is run, macOS ends the program.
        if (![NSBundle.mainBundle objectForInfoDictionaryKey:@"NSMicrophoneUsageDescription"]) return;
        if ([AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio] == AVAuthorizationStatusNotDetermined) {
            [AVCaptureDevice requestAccessForMediaType:AVMediaTypeAudio completionHandler:^(BOOL granted) { (void)granted; }];
            return;
        }
        [NSWorkspace.sharedWorkspace openURL:[NSURL URLWithString:
            @"x-apple.systempreferences:com.apple.preference.security?Privacy_Microphone"]];
    }
}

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
        if (what->sound || what->microphone) {
            AudioStreamBasicDescription f = {
                .mSampleRate = KLIQ_MIX_RATE, .mFormatID = kAudioFormatLinearPCM, .mFormatFlags = kAudioFormatFlagsNativeFloatPacked,
                .mBytesPerPacket = 8, .mFramesPerPacket = 1, .mBytesPerFrame = 8, .mChannelsPerFrame = 2, .mBitsPerChannel = 32,
            };
            CMFormatDescriptionRef format = NULL;
            if (!kliq_mix_open(&r->_mix) || CMAudioFormatDescriptionCreate(NULL, &f, 0, NULL, 0, NULL, NULL, &format) != noErr) return KLIQ_ERR_FAILED;
            r.sound_format = format;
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
        if (what->microphone) {
            r.mic_queue = dispatch_queue_create("app.kliq.microphone", DISPATCH_QUEUE_SERIAL);
            dispatch_async(r.mic_queue, ^{ [r openMic]; });
        }
        [r.stream startCaptureWithCompletionHandler:^(NSError *failed) {
            if (failed) dispatch_async(r.queue, ^{ [r end:KLIQ_RECORD_CUT]; });
        }];
        return KLIQ_OK;
    }
}

void kliq_record_pause(uint32_t on) {
    KliqRecorder *r = g_recorder;
    if (r) dispatch_async(r.queue, ^{ [r pause:on != 0]; });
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
