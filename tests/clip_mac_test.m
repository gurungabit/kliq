// The rules of native/mac/clip_mac.m, on recordings it makes itself with the recorder's settings:
// cc -std=c23 -fobjc-arc -Wall -Wextra -Wno-unused-parameter -Inative -Inative/mac tests/clip_mac_test.m native/mac/clip_mac.m native/gif.c -o /tmp/clip \
//   -framework AppKit -framework AVFoundation -framework CoreMedia -framework CoreVideo -framework Accelerate -framework VideoToolbox -framework QuartzCore -framework UniformTypeIdentifiers && /tmp/clip
// Add -fsanitize=address or -fsanitize=thread to look for those faults as well.
#import "kliq_mac.h"
#import <AVFoundation/AVFoundation.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <QuartzCore/QuartzCore.h>
#import <pthread.h>
#import <sys/stat.h>

enum { W = 1280, H = 720, SECONDS = 12, BLOCKS = 16 };
static int g_failed;
#define CHECK(x) do { if (!(x)) { printf("FAIL %d: %s\n", __LINE__, #x); g_failed++; } } while (0)

// What the rest of Kliq does for the file under test.
static KliqEvent g_events[64];
static uint32_t g_head, g_count;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
uint64_t kliq_now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
void kliq_mac_push(uint32_t kind, uint32_t id, uint64_t t_ns) {
    pthread_mutex_lock(&g_mu);
    if (g_count < 64) g_events[(g_head + g_count++) % 64] = (KliqEvent){ kind, id, t_ns };
    else { printf("FAIL: an event was lost\n"); g_failed++; }
    pthread_mutex_unlock(&g_mu);
}
void kliq_mac_forget(uint32_t kind) {
    pthread_mutex_lock(&g_mu);
    uint32_t kept = 0;
    for (uint32_t i = 0; i < g_count; i++) if (g_events[(g_head + i) % 64].kind != kind) g_events[(g_head + kept++) % 64] = g_events[(g_head + i) % 64];
    g_count = kept;
    pthread_mutex_unlock(&g_mu);
}
uint32_t kliq_next_event(KliqEvent *out) {
    pthread_mutex_lock(&g_mu);
    bool got = g_count > 0;
    if (got) { *out = g_events[g_head]; g_head = (g_head + 1) % 64; g_count--; }
    pthread_mutex_unlock(&g_mu);
    return got;
}
NSString *kliq_mac_text(const uint8_t *bytes, size_t len) { return [[NSString alloc] initWithBytes:bytes length:len encoding:NSUTF8StringEncoding]; }

// The next news about the clip, or 0 when none comes.
static uint32_t news(int ms) {
    KliqEvent e;
    for (uint64_t end = kliq_now_ns() + (uint64_t)ms * 1000000; kliq_now_ns() < end; usleep(200))
        while (kliq_next_event(&e)) if (e.kind == KLIQ_EVENT_CLIP) return e.id;
    return 0;
}
static uint32_t news_of_save(void) {
    uint32_t e;
    while ((e = news(60000)) == KLIQ_CLIP_PICTURE) {}
    return e;
}
static void open_clip(NSString *path) { kliq_clip_open((const uint8_t *)path.UTF8String, strlen(path.UTF8String)); }
static uint32_t save(NSString *path, KliqClipSave what) { return kliq_clip_save(&what, (const uint8_t *)path.UTF8String, strlen(path.UTF8String)); }
static uint32_t save_and_wait(NSString *path, KliqClipSave what) { return save(path, what) ? news_of_save() : 0; }

static NSString *g_dir;
static NSString *in_dir(NSString *name) { return [g_dir stringByAppendingPathComponent:name]; }
static NSUInteger unfinished(void) {
    NSUInteger n = 0;
    for (NSString *name in [NSFileManager.defaultManager contentsOfDirectoryAtPath:g_dir error:nil]) n += [name hasSuffix:@".part"];
    return n;
}

// Pictures carry their number as black and white blocks along the top.
static int number_in(const uint8_t *gray, size_t step, size_t row, size_t w, size_t h) {
    int n = 0;
    for (size_t k = 0; k < BLOCKS; k++) n |= (gray[h / 32 * row + (2 * k + 1) * w / (2 * BLOCKS) * step] > 128) << k;
    return n;
}

@interface Pieces : NSObject <AVAssetWriterDelegate>
@property (nonatomic, strong) NSMutableData *all;
@end
@implementation Pieces
- (void)assetWriter:(AVAssetWriter *)writer didOutputSegmentData:(NSData *)data segmentType:(AVAssetSegmentType)type { [self.all appendData:data]; }
@end

static double g_times[4096];  // when each picture of the recording begins
static int g_pictures;

// Uneven pictures, a still stretch, and a loud tone in the first tenth of every second second.
static NSData *record(bool sound) {
    Pieces *pieces = [Pieces new];
    pieces.all = [NSMutableData data];
    AVAssetWriter *w = [[AVAssetWriter alloc] initWithContentType:UTTypeMPEG4Movie];
    w.delegate = pieces;
    w.outputFileTypeProfile = AVFileTypeProfileMPEG4AppleHLS;
    w.preferredOutputSegmentInterval = CMTimeMake(4, 1);
    w.initialSegmentStartTime = kCMTimeZero;
    AVAssetWriterInput *video = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:@{
        AVVideoCodecKey: AVVideoCodecTypeH264, AVVideoWidthKey: @(W), AVVideoHeightKey: @(H),
        AVVideoColorPropertiesKey: @{ AVVideoColorPrimariesKey: AVVideoColorPrimaries_ITU_R_709_2, AVVideoTransferFunctionKey: AVVideoTransferFunction_IEC_sRGB, AVVideoYCbCrMatrixKey: AVVideoYCbCrMatrix_ITU_R_709_2 },
        AVVideoCompressionPropertiesKey: @{
            AVVideoQualityKey: @KLIQ_MAC_QUALITY, AVVideoProfileLevelKey: AVVideoProfileLevelH264HighAutoLevel,
            AVVideoExpectedSourceFrameRateKey: @60, AVVideoMaxKeyFrameIntervalDurationKey: @2, AVVideoAllowFrameReorderingKey: @NO,
        },
    }];
    AVAssetWriterInput *tone = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeAudio outputSettings:@{
        AVFormatIDKey: @(kAudioFormatMPEG4AAC), AVSampleRateKey: @48000, AVNumberOfChannelsKey: @2, AVEncoderBitRateKey: @160000,
    }];
    video.expectsMediaDataInRealTime = tone.expectsMediaDataInRealTime = YES;
    AVAssetWriterInputPixelBufferAdaptor *frames = [AVAssetWriterInputPixelBufferAdaptor assetWriterInputPixelBufferAdaptorWithAssetWriterInput:video sourcePixelBufferAttributes:nil];
    [w addInput:video];
    if (sound) [w addInput:tone];
    [w startWriting];
    [w startSessionAtSourceTime:kCMTimeZero];
    AudioStreamBasicDescription f = { 48000, kAudioFormatLinearPCM, kAudioFormatFlagsNativeFloatPacked, 8, 1, 8, 2, 32, 0 };
    CMFormatDescriptionRef format = NULL;
    CMAudioFormatDescriptionCreate(NULL, &f, 0, NULL, 0, NULL, NULL, &format);
    int64_t heard = 0;
    g_pictures = 0;
    for (double t = 0; t <= SECONDS; t += t >= 5 && t < 8.5 ? 1.0 : 0.013 + (g_pictures * 7 % 11) * 0.001) @autoreleasepool {
        CVPixelBufferRef px = NULL;
        CVPixelBufferCreate(NULL, W, H, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, (__bridge CFDictionaryRef)@{ (id)kCVPixelBufferIOSurfacePropertiesKey: @{} }, &px);
        CVPixelBufferLockBaseAddress(px, 0);
        uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(px, 0), *c = CVPixelBufferGetBaseAddressOfPlane(px, 1);
        size_t row = CVPixelBufferGetBytesPerRowOfPlane(px, 0), rows = CVPixelBufferGetBytesPerRowOfPlane(px, 1);
        for (size_t j = 0; j < H; j++)
            for (size_t i = 0; i < W; i++) y[j * row + i] = j < H / 16 ? ((g_pictures >> (i * BLOCKS / W)) & 1 ? 235 : 16) : j < H / 2 ? 60 + (i + (size_t)g_pictures * 5) / 8 % 100 : 101;
        // The lower half is one flat colour: 255, 58, 48.
        for (size_t j = 0; j < H / 2; j++)
            for (size_t i = 0; i < W / 2; i++) { c[j * rows + 2 * i] = j < H / 4 ? 128 : 104; c[j * rows + 2 * i + 1] = j < H / 4 ? 128 : 215; }
        CVPixelBufferUnlockBaseAddress(px, 0);
        CVBufferSetAttachment(px, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_sRGB, kCVAttachmentMode_ShouldPropagate);
        CVBufferSetAttachment(px, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
        CVBufferSetAttachment(px, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
        while (!video.readyForMoreMediaData) usleep(300);
        [frames appendPixelBuffer:px withPresentationTime:CMTimeMakeWithSeconds(t, 1000000000)];
        CVPixelBufferRelease(px);
        g_times[g_pictures++] = round(t * 600) / 600;  // as the writer keeps it
        while (sound && heard < (int64_t)(t * 48000)) {
            enum { N = 1200 };
            CMBlockBufferRef block = NULL;
            CMSampleBufferRef sample = NULL;
            float *p = NULL;
            CMBlockBufferCreateWithMemoryBlock(NULL, NULL, N * 8, NULL, NULL, 0, N * 8, kCMBlockBufferAssureMemoryNowFlag, &block);
            CMBlockBufferGetDataPointer(block, 0, NULL, NULL, (char **)&p);
            for (int i = 0; i < N * 2; i++) p[i] = (heard + i / 2) % 96000 < 4800 ? 0.8f * sinf((float)((heard + i / 2) % 48) * 6.2831853f / 48) : 0;
            CMAudioSampleBufferCreateReadyWithPacketDescriptions(NULL, block, format, N, CMTimeMake(heard, 48000), NULL, &sample);
            while (!tone.readyForMoreMediaData) usleep(300);
            [tone appendSampleBuffer:sample];
            CFRelease(sample);
            CFRelease(block);
            heard += N;
        }
    }
    CFRelease(format);
    [video markAsFinished];
    if (sound) [tone markAsFinished];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [w finishWritingWithCompletionHandler:^{ dispatch_semaphore_signal(done); }];
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    CHECK(w.status == AVAssetWriterStatusCompleted);
    return pieces.all;
}

static int picture_at(double t) {
    int n = 0;
    while (n + 1 < g_pictures && g_times[n + 1] <= t) n++;
    return n;
}

// Every picture in the saved file is one of the part, in order and on time, and nothing is hidden.
static void check_part(NSString *path, double from, double to, bool sound) {
    AVURLAsset *a = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:path] options:@{ AVURLAssetPreferPreciseDurationAndTimingKey: @YES }];
    CHECK(fabs(CMTimeGetSeconds(a.duration) - (to - from)) < 0.0015);
    CHECK(a.metadata.count == 0);
    AVAssetTrack *video = [a tracksWithMediaType:AVMediaTypeVideo].firstObject, *heard = [a tracksWithMediaType:AVMediaTypeAudio].firstObject;
    CHECK(video && (heard != nil) == sound);
    if (!video) return;
    CHECK(video.formatDescriptions.count == 1 && CGSizeEqualToSize(video.naturalSize, CGSizeMake(W, H)));
    CHECK(video.segments.count == 1 && !video.segments[0].empty && CMTimeGetSeconds(video.segments[0].timeMapping.source.start) == 0);
    int first = picture_at(from + 0.0005), end = to >= g_times[g_pictures - 1] ? g_pictures : picture_at(to - 0.00051) + 1, n = first;
    // The samples as they lie in the file, whatever its edit list says.
    int64_t samples = 0;
    AVSampleCursor *c = [video makeSampleCursorAtFirstSampleInDecodeOrder];
    CHECK(c.currentSampleSyncInfo.sampleIsFullSync && CMTimeGetSeconds(c.presentationTimeStamp) == 0);
    do samples++; while ([c stepInDecodeOrderByCount:1] == 1);
    CHECK(samples == end - first);
    AVAssetReader *r = [AVAssetReader assetReaderWithAsset:a error:nil];
    AVAssetReaderTrackOutput *out = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:video outputSettings:@{ (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) }];
    [r addOutput:out];
    [r startReading];
    CMSampleBufferRef s;
    while ((s = [out copyNextSampleBuffer])) {
        CVPixelBufferRef px = CMSampleBufferGetImageBuffer(s);
        CVPixelBufferLockBaseAddress(px, kCVPixelBufferLock_ReadOnly);
        int is = number_in(CVPixelBufferGetBaseAddressOfPlane(px, 0), 1, CVPixelBufferGetBytesPerRowOfPlane(px, 0), W, H);
        CVPixelBufferUnlockBaseAddress(px, kCVPixelBufferLock_ReadOnly);
        double at = CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp(s));
        if (is != n || fabs(at - (n == first ? 0 : g_times[n] - from)) > 0.0001) { printf("FAIL: picture %d at %.4f, expected %d\n", is, at, n); g_failed++; CFRelease(s); break; }
        n++;
        CFRelease(s);
    }
    CHECK(n == end);
    if (!heard) return;
    r = [AVAssetReader assetReaderWithAsset:a error:nil];
    out = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:heard outputSettings:@{ AVFormatIDKey: @(kAudioFormatLinearPCM), AVLinearPCMBitDepthKey: @32, AVLinearPCMIsFloatKey: @YES, AVLinearPCMIsNonInterleaved: @NO, AVLinearPCMIsBigEndianKey: @NO }];
    [r addOutput:out];
    [r startReading];
    int64_t frames = 0, wrong = 0;
    while ((s = [out copyNextSampleBuffer])) {
        CMBlockBufferRef b = CMSampleBufferGetDataBuffer(s);
        size_t bytes = b ? CMBlockBufferGetDataLength(b) : 0;
        float *p = malloc(bytes + 1);
        if (b) CMBlockBufferCopyDataBytes(b, 0, bytes, p);
        for (size_t i = 0; i < bytes / 8; i++, frames++) {
            // Away from the edges of a tone it is either loud or silent.
            double t = fmod(from + (double)frames / 48000, 2);
            if (from + (double)frames / 48000 > SECONDS - 0.05) continue;  // the recording ends
            if (t > 0.002 && t < 0.098 && frames % 48 == 0) { float top = 0; for (size_t k = i; k < MIN(i + 48, bytes / 8); k++) top = MAX(top, fabsf(p[2 * k])); wrong += i + 48 <= bytes / 8 && top < 0.5f; }
            if (t > 0.125 && t < 1.975) wrong += fabsf(p[2 * i]) > 0.02f;
        }
        free(p);
        CFRelease(s);
    }
    CHECK(wrong == 0);
    CHECK(frames >= (int64_t)((to - from - 0.03) * 48000) && frames <= (int64_t)((to - from) * 48000) + 1);
}

static void parts_are_exact(NSString *recording, bool sound) {
    open_clip(recording);
    KliqClip is = {};
    CHECK(news(20000) == KLIQ_CLIP_OPENED && kliq_clip_info(&is));
    CHECK(is.w == W && is.h == H && is.sound == sound && is.ms > SECONDS * 1000 - 40 && is.ms <= SECONDS * 1000 + 40);
    const uint64_t parts[][2] = { { 0, 3333 }, { 2500, 9500 }, { 2101, 3999 }, { 6200, 7900 }, { 2300, 2700 }, { 7000, 99999 }, { 0, 99999 }, { 4321, 4323 } };
    for (size_t i = 0; i < sizeof parts / sizeof parts[0]; i++) {
        NSString *to = in_dir([NSString stringWithFormat:@"Kliq part %zu.mp4", i]);
        CHECK(save_and_wait(to, (KliqClipSave){ .from_ms = parts[i][0], .to_ms = parts[i][1] }) == KLIQ_CLIP_SAVED);
        AVURLAsset *whole = [AVURLAsset assetWithURL:[NSURL fileURLWithPath:recording]];
        check_part(to, parts[i][0] / 1000.0, parts[i][1] >= is.ms ? CMTimeGetSeconds(whole.duration) : parts[i][1] / 1000.0, sound);
        CHECK(unfinished() == 0);
    }
}

// Takes the picture that waits and returns its number, or -1.
static int take(uint32_t slot, uint64_t ms, bool *red) {
    KliqClipPicture is;
    if (!kliq_clip_picture_info(&is)) return -1;
    size_t size = kliq_clip_picture(NULL, 0);
    uint8_t *p = malloc(size);
    CHECK(size == (size_t)is.w * is.h * 4 && is.slot == slot && is.ms == ms && kliq_clip_picture(p, size - 1) == size && kliq_clip_picture(p, size) == size);
    // The encoder begins with a coarse picture.
    const uint8_t *low = p + ((size_t)is.h * 3 / 4 * is.w + is.w / 2) * 4;
    if (red) *red = abs(low[0] - 255) <= (ms ? 1 : 5) && abs(low[1] - 58) <= (ms ? 1 : 5) && abs(low[2] - 48) <= (ms ? 1 : 5) && low[3] == 255;
    int n = number_in(p, 4, (size_t)is.w * 4, is.w, is.h);
    free(p);
    return n;
}

static void pictures_are_the_ones_on_the_screen(NSString *recording) {
    open_clip(recording);
    CHECK(news(20000) == KLIQ_CLIP_OPENED);
    KliqClip clip;
    CHECK(kliq_clip_info(&clip));
    const uint64_t asked[] = { 0, 1500, 1540, 1480, 1200, 1210, 6400, 6399, 3000, 11990, 500000, 40 };
    for (size_t i = 0; i < sizeof asked / sizeof asked[0]; i++) {
        bool red = false;
        kliq_clip_want(0, asked[i], 640, 640);
        CHECK(news(5000) == KLIQ_CLIP_PICTURE);
        CHECK(take(0, asked[i], &red) == picture_at((MIN(asked[i], clip.ms) + 0.5) / 1000) && red);
    }
    // Of many requests in a row only a few are answered, and the last one always is.
    for (uint64_t ms = 1000; ms <= 3000; ms += 10) kliq_clip_want(0, ms, 640, 640);
    int answers = 0;
    KliqClipPicture is = {};
    while (is.ms != 3000 && news(5000) == KLIQ_CLIP_PICTURE)
        while (kliq_clip_picture_info(&is)) { answers++; take(0, is.ms, NULL); }
    CHECK(is.ms == 3000 && answers < 20);
    // More places on the strip than the event queue holds, with nobody taking them for a while.
    for (uint32_t i = 1; i <= 100; i++) kliq_clip_want(i, i * 100, 160, 90);
    usleep(500000);
    answers = 0;
    while (answers < 100 && news(5000) == KLIQ_CLIP_PICTURE)
        while (kliq_clip_picture_info(&is)) {
            answers++;
            int n = take(is.slot, is.ms, NULL), exact = picture_at((is.ms + 0.5) / 1000);
            CHECK(n <= exact && g_times[n] >= g_times[exact] - 0.25);
        }
    CHECK(answers == 100);
}

// Without sound, so that the test is silent. The player needs a running main loop.
static uint32_t next_news(double seconds) {
    NSDate *over = [NSDate dateWithTimeIntervalSinceNow:seconds];
    KliqEvent e;
    while (over.timeIntervalSinceNow > 0) {
        while (kliq_next_event(&e)) if (e.kind == KLIQ_EVENT_CLIP) return e.id;
        [NSRunLoop.mainRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.002]];
    }
    return 0;
}

static void playing_keeps_time(NSString *recording) {
    open_clip(recording);
    CHECK(news(20000) == KLIQ_CLIP_OPENED);
    CHECK(!kliq_clip_play(2000, 2000, 640, 640) && !kliq_clip_play(99000, 100000, 640, 640) && !kliq_clip_play(0, 10, 0, 640));
    CHECK(kliq_clip_play(1500, 3500, 640, 640));
    double began = CACurrentMediaTime(), first = 0, worst = 0;
    int pictures = 0, wrong = 0;
    uint64_t last = 0;
    KliqClipPicture is = {};
    uint32_t what;
    while ((what = next_news(5)) == KLIQ_CLIP_PICTURE)
        while (kliq_clip_picture_info(&is)) {
            double now = CACurrentMediaTime();
            if (!pictures++) { first = now - is.ms / 1000.0; CHECK(is.ms >= 1500 && is.ms < 1700); }
            CHECK(is.ms >= last && is.ms < 3500);
            last = is.ms;
            worst = MAX(worst, fabs(now - is.ms / 1000.0 - first));
            int n = take(0, is.ms, NULL), exact = picture_at((is.ms + 0.5) / 1000);
            wrong += abs(n - exact) > 1;
        }
    printf("playing: %d pictures in %.2f s, off by %.0f ms at most, %d wrong\n", pictures, CACurrentMediaTime() - began, worst * 1000, wrong);
    CHECK(what == KLIQ_CLIP_PLAYED && pictures > 60 && wrong == 0 && last > 3400 && worst < 0.1);
    // One picture a second in a still stretch, but the line moves on evenly.
    CHECK(kliq_clip_play(5200, 7800, 640, 640));
    uint64_t gap = 0;
    for (pictures = 0, last = 5200; (what = next_news(5)) == KLIQ_CLIP_PICTURE;)
        while (kliq_clip_picture_info(&is)) {
            pictures++;
            gap = MAX(gap, is.ms - MIN(last, is.ms));
            last = is.ms;
            CHECK(abs(take(0, is.ms, NULL) - picture_at((is.ms + 0.5) / 1000)) <= 1);
        }
    printf("playing a still stretch: %d pictures, %llu ms apart at most\n", pictures, gap);
    CHECK(what == KLIQ_CLIP_PLAYED && gap < 120 && last > 7650);
    // Silent at once, and the picture asked for afterwards is the next to come.
    CHECK(kliq_clip_play(1000, 9000, 640, 640) && next_news(5) == KLIQ_CLIP_PICTURE);
    kliq_clip_pause();
    CHECK(!kliq_clip_picture_info(&is));
    while (kliq_next_event(&(KliqEvent){})) {}
    kliq_clip_want(0, 3000, 640, 640);
    CHECK(next_news(5) == KLIQ_CLIP_PICTURE && take(0, 3000, NULL) == picture_at(3.0005));
    CHECK(next_news(0.3) == 0);
    // Starting over and closing in the middle.
    for (int i = 0; i < 10; i++) { CHECK(kliq_clip_play(i * 500, 9000, 640, 640)); [NSRunLoop.mainRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.03 * (i % 4)]]; }
    kliq_clip_close();
    CHECK(next_news(0.3) == 0);
}

static void gifs_have_even_times(NSString *recording) {
    open_clip(recording);
    CHECK(news(20000) == KLIQ_CLIP_OPENED);
    NSString *to = in_dir(@"Moving.gif");
    CHECK(save_and_wait(to, (KliqClipSave){ .from_ms = 1000, .to_ms = 3000, .kind = KLIQ_CLIP_GIF, .fps = 10, .max_side = 320 }) == KLIQ_CLIP_SAVED);
    CGImageSourceRef s = CGImageSourceCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:to], NULL);
    CHECK(s && CGImageSourceGetCount(s) == 20);
    for (size_t i = 0; s && i < CGImageSourceGetCount(s); i++) {
        CGImageRef one = CGImageSourceCreateImageAtIndex(s, i, NULL);
        static uint8_t gray[320 * 180];
        CGColorSpaceRef space = CGColorSpaceCreateDeviceGray();
        CGContextRef c = CGBitmapContextCreate(gray, 320, 180, 8, 320, space, (uint32_t)kCGImageAlphaNone);
        CGContextDrawImage(c, CGRectMake(0, 0, 320, 180), one);
        CHECK(CGImageGetWidth(one) == 320 && CGImageGetHeight(one) == 180 && number_in(gray, 1, 320, 320, 180) == picture_at(1.0005 + (double)i / 10));
        CGContextRelease(c);
        CGColorSpaceRelease(space);
        CGImageRelease(one);
    }
    if (s) CFRelease(s);
    CHECK(unfinished() == 0);
}

static void stopping_leaves_nothing(NSString *recording) {
    open_clip(recording);
    CHECK(news(20000) == KLIQ_CLIP_OPENED);
    NSString *to = in_dir(@"Kliq old.mp4");
    NSData *old = [@"what was there before" dataUsingEncoding:NSUTF8StringEncoding];
    int cancelled = 0;
    for (int i = 0; i < 24; i++) {
        [old writeToFile:to atomically:NO];
        const KliqClipSave what = { .from_ms = 1000, .to_ms = 11000, .kind = i % 2, .fps = 25, .max_side = 1280 };
        CHECK(save(to, what) == 1);
        CHECK(save(in_dir(@"second.mp4"), what) == 0);
        usleep((useconds_t)(i * 7000));
        kliq_clip_cancel();
        uint32_t e = news_of_save();
        CHECK(e == KLIQ_CLIP_CANCELLED || e == KLIQ_CLIP_SAVED);
        cancelled += e == KLIQ_CLIP_CANCELLED;
        CHECK(unfinished() == 0 && [[NSData dataWithContentsOfFile:to] isEqualToData:old] == (e == KLIQ_CLIP_CANCELLED));
    }
    CHECK(cancelled > 5);
    // Closing waits for the file to go, and no event comes after it.
    for (int i = 0; i < 12; i++) {
        open_clip(recording);
        CHECK(news(20000) == KLIQ_CLIP_OPENED);
        for (uint32_t k = 0; k < 10; k++) kliq_clip_want(k, k * 900, 640, 640);
        CHECK(save(to, (KliqClipSave){ .from_ms = 1000, .to_ms = 11000 }) == 1);
        usleep((useconds_t)(i * 9000));
        kliq_clip_close();
        CHECK(unfinished() == 0 && !kliq_clip_info(NULL) && news(20) == 0);
    }
    // Another recording in the middle: the only news is about that one, in whatever order.
    NSString *none = in_dir(@"none.mp4");
    for (int i = 0; i < 12; i++) {
        open_clip(recording);
        if (i % 3) CHECK(news(20000) == KLIQ_CLIP_OPENED);
        (void)save(to, (KliqClipSave){ .from_ms = 1000, .to_ms = 11000 });
        kliq_clip_want(0, 5000, 640, 640);
        kliq_mac_push(KLIQ_EVENT_LOOK, 7, 1);
        usleep((useconds_t)(i * 11000));
        open_clip(none);
        KliqEvent e = {};
        int looks = 0, broken = 0, others = 0;
        for (int k = 0; k < 500 && !broken; k++, usleep(1000))
            while (kliq_next_event(&e)) { looks += e.kind == KLIQ_EVENT_LOOK && e.id == 7; broken += e.kind == KLIQ_EVENT_CLIP && e.id == KLIQ_CLIP_BROKEN; others += e.kind == KLIQ_EVENT_CLIP && e.id != KLIQ_CLIP_BROKEN; }
        CHECK(looks == 1 && broken == 1 && others == 0);
    }
    kliq_clip_close();
    CHECK(unfinished() == 0);
    kliq_clip_close();  // twice, and with nothing open
    kliq_clip_cancel();
    kliq_clip_want(0, 0, 10, 10);
    CHECK(save(to, (KliqClipSave){ .to_ms = 1000 }) == 0 && kliq_clip_progress() == 0);
}

static void bad_places_are_refused(NSString *recording) {
    NSData *before = [NSData dataWithContentsOfFile:recording];
    open_clip(recording);
    CHECK(news(20000) == KLIQ_CLIP_OPENED);
    const KliqClipSave what = { .from_ms = 1000, .to_ms = 3000 };
    CHECK(save_and_wait(recording, what) == KLIQ_CLIP_UNSAVED);
    CHECK([[NSData dataWithContentsOfFile:recording] isEqualToData:before]);
    CHECK(save_and_wait(in_dir(@"no such folder/a.mp4"), what) == KLIQ_CLIP_UNSAVED);
    NSString *folder = in_dir(@"locked");
    mkdir(folder.UTF8String, 0555);
    CHECK(save_and_wait([folder stringByAppendingPathComponent:@"a.mp4"], what) == KLIQ_CLIP_UNSAVED);
    CHECK(save_and_wait([folder stringByAppendingPathComponent:@"a.gif"], (KliqClipSave){ 0, 3000, KLIQ_CLIP_GIF, 10, 100, 0 }) == KLIQ_CLIP_UNSAVED);
    CHECK(save_and_wait(folder, what) == KLIQ_CLIP_UNSAVED);  // a folder has that name
    NSString *lengthy = in_dir([[@"" stringByPaddingToLength:240 withString:@"é" startingAtIndex:0] substringToIndex:120]);
    CHECK(save_and_wait(lengthy, what) == KLIQ_CLIP_SAVED);
    CHECK(save(in_dir(@"a.mp4"), (KliqClipSave){ .from_ms = 3000, .to_ms = 3000 }) == 0);
    CHECK(save(in_dir(@"a.mp4"), (KliqClipSave){ .from_ms = UINT64_MAX, .to_ms = UINT64_MAX }) == 0);
    CHECK(unfinished() == 0);
}

static uint32_t opens(NSData *data) {
    NSString *path = in_dir(@"damaged.mp4");
    [data writeToFile:path atomically:NO];
    open_clip(path);
    return news(20000);
}

static void damaged_files(NSData *pieces, NSString *recording) {
    CHECK(opens(NSData.data) == KLIQ_CLIP_BROKEN);
    CHECK(opens([@"not a recording" dataUsingEncoding:NSUTF8StringEncoding]) == KLIQ_CLIP_BROKEN);
    CHECK(opens([pieces subdataWithRange:NSMakeRange(0, 900)]) == KLIQ_CLIP_BROKEN);
    NSMutableData *hollow = [[NSData dataWithContentsOfFile:recording] mutableCopy];
    memset((uint8_t *)hollow.mutableBytes + 400, 0x5a, hollow.length * 3 / 4);
    (void)opens(hollow);  // either way, without a crash
    // The program died in the middle of a piece: everything before that is there.
    CHECK(opens([pieces subdataWithRange:NSMakeRange(0, pieces.length * 3 / 4)]) == KLIQ_CLIP_OPENED);
    KliqClip is;
    CHECK(kliq_clip_info(&is) && is.ms >= 3900 && is.ms < SECONDS * 1000);
    NSString *to = in_dir(@"Kliq rescued.mp4");
    CHECK(save_and_wait(to, (KliqClipSave){ .from_ms = 1111, .to_ms = 3888 }) == KLIQ_CLIP_SAVED);
    check_part(to, 1.111, 3.888, is.sound);
    CHECK(save_and_wait(to, (KliqClipSave){ .from_ms = 1111, .to_ms = is.ms }) == KLIQ_CLIP_SAVED);
    kliq_clip_want(0, is.ms, 640, 640);
    CHECK(news(5000) == KLIQ_CLIP_PICTURE && take(0, is.ms, NULL) >= picture_at((double)is.ms / 1000) - 1);
    // Pictures damaged in the middle: a save ends, and leaves nothing when it fails.
    NSMutableData *hurt = [pieces mutableCopy];
    for (size_t i = pieces.length / 3; i < pieces.length / 3 + 20000 && i < pieces.length; i++) ((uint8_t *)hurt.mutableBytes)[i] ^= 0x77;
    if (opens(hurt) == KLIQ_CLIP_OPENED && kliq_clip_info(&is) && is.ms > 100) {
        kliq_clip_want(0, is.ms / 2, 640, 640);
        uint32_t e = save_and_wait(in_dir(@"Kliq hurt.mp4"), (KliqClipSave){ .from_ms = 50, .to_ms = is.ms });
        CHECK(e == KLIQ_CLIP_SAVED || e == KLIQ_CLIP_UNSAVED);
    }
    CHECK(unfinished() == 0);
}

int main(void) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0);
        char name[] = "/tmp/kliq-clip-XXXXXX";
        g_dir = @(mkdtemp(name));
        // As a crash leaves it, and as the recorder completes it.
        NSData *mute = record(false), *pieces = record(true);
        NSString *silent = in_dir(@"silent.mp4"), *crashed = in_dir(@"crashed.mp4"), *whole = in_dir(@"whole.mp4");
        [mute writeToFile:silent atomically:NO];
        [pieces writeToFile:crashed atomically:NO];
        AVAssetExportSession *export = [AVAssetExportSession exportSessionWithAsset:[AVURLAsset assetWithURL:[NSURL fileURLWithPath:crashed]] presetName:AVAssetExportPresetPassthrough];
        export.outputURL = [NSURL fileURLWithPath:whole];
        export.outputFileType = AVFileTypeMPEG4;
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        [export exportAsynchronouslyWithCompletionHandler:^{ dispatch_semaphore_signal(done); }];
        dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
        for (NSString *one in @[whole, crashed, silent]) parts_are_exact(one, one != silent);
        pictures_are_the_ones_on_the_screen(whole);
        playing_keeps_time(silent);
        gifs_have_even_times(whole);
        stopping_leaves_nothing(whole);
        bad_places_are_refused(whole);
        damaged_files(pieces, whole);
        kliq_clip_close();
        chmod(in_dir(@"locked").UTF8String, 0755);
        [NSFileManager.defaultManager removeItemAtPath:g_dir error:nil];
        printf(g_failed ? "%d failed\n" : "all good\n", g_failed);
    }
    return g_failed != 0;
}
