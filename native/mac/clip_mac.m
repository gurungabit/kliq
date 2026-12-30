// Trimming: pictures of a finished recording, and a part of it as a new MP4 or a GIF.
//
// Nothing from outside the part may end up in the new file. An MP4 can only be cut without encoding
// at a key frame, so the pictures from the start of the part to its first key frame are encoded
// again and the rest is copied as it is. That works because Kliq's recordings hold no picture that
// needs a later one, and because an encoder with the recorder's settings writes the same parameter
// sets, so that both pieces fit under one description. Where any of this isn't so, every picture is
// encoded again. Sound always is, from exactly the samples of the part: a packet of AAC overlaps
// the one before.
//
// Times: a picture belongs to a millisecond when it is on the screen half a millisecond later. That
// goes for what is shown and for both ends of a part, so the first picture is the one the user saw.
#import "kliq_mac.h"
#import "gif.h"
#import <AVFoundation/AVFoundation.h>
#import <Accelerate/Accelerate.h>
#import <VideoToolbox/VideoToolbox.h>
#import <os/lock.h>
#import <stdatomic.h>
#import <sys/stat.h>
#import <unistd.h>

static const int32_t SCALE = 90000;  // whole for milliseconds and for the recorder's 600 a second
static const int32_t RATE = 48000;
static const NSUInteger MOST_WAITING = 16;  // pictures nobody has taken yet; more would fill the event queue

@interface KliqClipWish : NSObject {
@public
    KliqClipPicture _is;  // w and h are the room for it until it is made
    bool _announced;  // its size was told, so it has to stay; only with g_lock
}
@property (nonatomic, strong) NSData *rgba;
@end
@implementation KliqClipWish
@end

@class KliqClipDecoder, KliqClipScaler;

@interface KliqClipFile : NSObject {
@public
    KliqClip _info;
}
@property (nonatomic, strong) NSURL *url;
@property (nonatomic, strong) AVURLAsset *asset;  // these stay as they are once the file is open
@property (nonatomic, strong) AVAssetTrack *video, *sound;
@property (nonatomic) CMTime end;
@property (nonatomic) bool ready;  // this and the lists below: only with g_lock
@property (nonatomic, strong) NSMutableArray<KliqClipWish *> *wanted, *made;
@property (nonatomic, strong) dispatch_queue_t large, strip;
@property (nonatomic, strong) AVAssetImageGenerator *large_maker, *strip_maker;  // each only on its queue
@property (nonatomic, strong) KliqClipDecoder *decoder;  // likewise for the large one
@end

// Plays a part. Made and let go on the UI thread.
@interface KliqClipPlayer : NSObject {
@public
    uint64_t _from, _to;
    uint32_t _w, _h;
    double _shown;  // when a picture was last handed over
}
@property (nonatomic, strong) KliqClipFile *file;
@property (nonatomic, strong) NSData *last;  // that picture
@property (nonatomic, strong) AVPlayer *player;
@property (nonatomic, strong) AVPlayerItemVideoOutput *output;
@property (nonatomic, strong) KliqClipScaler *scaler;
@property (nonatomic, strong) dispatch_source_t beat;
@property (nonatomic, strong) NSArray *ends;
@end

@interface KliqClipSaver : NSObject {
@public
    KliqClipSave _what;
    atomic_bool _stop;
    atomic_uint _progress;
}
@property (nonatomic, strong) KliqClipFile *file;
@property (nonatomic, strong) NSString *path, *part;
@end

static os_unfair_lock g_lock = OS_UNFAIR_LOCK_INIT;
static KliqClipFile *g_file;    // with g_lock, as is the next one
static KliqClipSaver *g_saver;  // runs until its last event
static KliqClipPlayer *g_player;  // with g_lock too

static dispatch_queue_t queue_for_saves(void) {
    static dispatch_queue_t q;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ q = dispatch_queue_create("app.kliq.clip.save", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0)); });
    return q;
}

static dispatch_group_t all_saves(void) {
    static dispatch_group_t g;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ g = dispatch_group_create(); });
    return g;
}

static CMTime at_ms(uint64_t ms) { return CMTimeMake((int64_t)ms * 1000, 1000000); }
static CMTime shown_at(uint64_t ms) { return CMTimeMake((int64_t)ms * 1000 + 500, 1000000); }
static int64_t ticks(CMTime t) { return CMTimeConvertScale(t, SCALE, kCMTimeRoundingMethod_RoundHalfAwayFromZero).value; }

// The largest size in the same proportions that fits, never larger than the picture.
static void fit(uint32_t w, uint32_t h, uint32_t max_w, uint32_t max_h, uint32_t *out_w, uint32_t *out_h) {
    double k = MIN(1.0, MIN((double)max_w / w, (double)max_h / h));
    *out_w = MAX(MIN((uint32_t)lround(w * k), max_w), 1u);
    *out_h = MAX(MIN((uint32_t)lround(h * k), max_h), 1u);
}

static CGColorSpaceRef srgb(void) {
    static CGColorSpaceRef space;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB); });
    return space;
}

static NSData *rgba_of(CGImageRef image, uint32_t w, uint32_t h) {
    NSMutableData *out = [NSMutableData dataWithLength:(size_t)w * h * 4];
    CGContextRef c = CGBitmapContextCreate(out.mutableBytes, w, h, 8, (size_t)w * 4, srgb(), kCGBitmapByteOrder32Big | (uint32_t)kCGImageAlphaNoneSkipLast);
    if (!c) return nil;
    CGContextSetBlendMode(c, kCGBlendModeCopy);
    CGContextSetInterpolationQuality(c, kCGInterpolationHigh);
    CGContextDrawImage(c, CGRectMake(0, 0, w, h), image);
    CGContextRelease(c);
    uint8_t *p = out.mutableBytes;
    for (size_t i = 3; i < out.length; i += 4) p[i] = 255;
    return out;
}

static NSDictionary *as_pixels(void) { return @{ (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange), (id)kCVPixelBufferIOSurfacePropertiesKey: @{} }; }

// Turns decoded pictures into small ones. Behind their matrix Kliq's recordings are sRGB already, so
// nothing else is converted. The system's own ways come out up to 2 of 255 too dark.
@interface KliqClipScaler : NSObject {
    vImage_YpCbCrToARGB _matrix;
    vImage_Buffer _whole;
}
@end

@implementation KliqClipScaler
- (instancetype)init {
    if (!(self = [super init])) return nil;
    const vImage_YpCbCrPixelRange video = { 16, 128, 235, 240, 255, 0, 255, 0 };
    if (vImageConvert_YpCbCrToARGB_GenerateConversion(kvImage_YpCbCrToARGBMatrix_ITU_R_709_2, &video, &_matrix, kvImage420Yp8_CbCr8, kvImageARGB8888, kvImageNoFlags) != kvImageNoError) return nil;
    return self;
}

- (void)dealloc { free(_whole.data); }

- (bool)shrink:(CVPixelBufferRef)px into:(uint8_t *)out w:(uint32_t)w h:(uint32_t)h {
    if (CVPixelBufferGetPlaneCount(px) != 2 || CVPixelBufferLockBaseAddress(px, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) return false;
    vImage_Buffer from[2], to = { out, h, w, (size_t)w * 4 };
    for (size_t i = 0; i < 2; i++)
        from[i] = (vImage_Buffer){ CVPixelBufferGetBaseAddressOfPlane(px, i), CVPixelBufferGetHeightOfPlane(px, i), CVPixelBufferGetWidthOfPlane(px, i), CVPixelBufferGetBytesPerRowOfPlane(px, i) };
    bool same = from[0].width == w && from[0].height == h, ok = true;
    if (!same && (_whole.width != from[0].width || _whole.height != from[0].height)) {
        free(_whole.data);
        _whole = (vImage_Buffer){};
        ok = vImageBuffer_Init(&_whole, from[0].height, from[0].width, 32, kvImageNoFlags) == kvImageNoError;
    }
    ok = ok && vImageConvert_420Yp8_CbCr8ToARGB8888(&from[0], &from[1], same ? &to : &_whole, &_matrix, (const uint8_t[4]){ 1, 2, 3, 0 }, 255, kvImageNoFlags) == kvImageNoError;
    CVPixelBufferUnlockBaseAddress(px, kCVPixelBufferLock_ReadOnly);
    return ok && (same || vImageScale_ARGB8888(&_whole, &to, NULL, kvImageHighQualityResampling) == kvImageNoError);
}
@end

// Whether the file's own times are the times it plays at, which an edit list may change.
static bool plain_times(AVAssetTrack *t) {
    return t.canProvideSampleCursors && t.formatDescriptions.count == 1 && t.segments.count == 1 && !t.segments[0].empty
        && CMTimeCompare(t.segments[0].timeMapping.source.start, t.segments[0].timeMapping.target.start) == 0;
}

// Exact pictures while the user drags. The system's image generator starts at the key frame each
// time; this goes on from the last picture, and keeps the ones it passed for dragging backwards.
@interface KliqClipDecoder : NSObject {
    VTDecompressionSessionRef _session;
}
@property (nonatomic, strong) AVAssetTrack *track;
@property (nonatomic, strong) AVSampleBufferGenerator *samples;
@property (nonatomic, strong) KliqClipScaler *scaler;
@property (nonatomic, strong) AVSampleCursor *at;  // the last sample decoded
@property (nonatomic, strong) NSMutableArray *passed;  // of @[time, picture], the latest last
@property (nonatomic) NSUInteger most;
@end

@implementation KliqClipDecoder
// Nil when only the image generator can do it.
- (instancetype)initWithAsset:(AVAsset *)asset track:(AVAssetTrack *)track {
    if (!(self = [super init]) || !plain_times(track) || !CGAffineTransformIsIdentity(track.preferredTransform)) return nil;
    _track = track;
    _samples = [[AVSampleBufferGenerator alloc] initWithAsset:asset timebase:NULL];
    _scaler = [KliqClipScaler new];
    _passed = [NSMutableArray array];
    CGSize size = track.naturalSize;
    _most = MAX((NSUInteger)(128e6 / (size.width * size.height * 1.5)), 2u);
    return self;
}

- (void)dealloc { [self forget]; }

- (void)forget {
    if (_session) { VTDecompressionSessionInvalidate(_session); CFRelease(_session); }
    _session = NULL;
    self.at = nil;
    [self.passed removeAllObjects];
}

- (CVPixelBufferRef)passedAt:(CMTime)t {
    @synchronized (self.passed) {
        for (NSArray *one in self.passed)
            if (CMTimeCompare([one[0] CMTimeValue], t) == 0) return (__bridge CVPixelBufferRef)one[1];
    }
    return NULL;
}

- (bool)decodeTo:(AVSampleCursor *)to {
    if (!_session) {
        CMVideoFormatDescriptionRef f = (__bridge CMVideoFormatDescriptionRef)self.track.formatDescriptions.firstObject;
        if (VTDecompressionSessionCreate(NULL, f, NULL, (__bridge CFDictionaryRef)as_pixels(), NULL, &_session) != noErr) return false;
    }
    AVSampleCursor *next = [to copy];
    while (!next.currentSampleSyncInfo.sampleIsFullSync)
        if ([next stepInDecodeOrderByCount:-1] != -1) return false;
    if (self.at && [self.at comparePositionInDecodeOrderWithPositionOfCursor:next] != NSOrderedAscending
        && [self.at comparePositionInDecodeOrderWithPositionOfCursor:to] == NSOrderedAscending) {
        next = self.at;
        [next stepInDecodeOrderByCount:1];
    } else {
        [self.passed removeAllObjects];
    }
    self.at = nil;
    NSMutableArray *passed = self.passed;
    NSUInteger most = self.most;
    bool ok = true;
    while (ok) @autoreleasepool {
        CMSampleBufferRef s = [self.samples createSampleBufferForRequest:[[AVSampleBufferRequest alloc] initWithStartCursor:next] error:nil];
        NSValue *when = [NSValue valueWithCMTime:next.presentationTimeStamp];
        // Pictures that need a later one come in another order than they are shown.
        ok = s && CMTimeCompare(next.presentationTimeStamp, next.decodeTimeStamp) == 0 && CMSampleBufferMakeDataReady(s) == noErr
            && VTDecompressionSessionDecodeFrameWithOutputHandler(_session, s, kVTDecodeFrame_EnableAsynchronousDecompression, NULL,
                ^(OSStatus status, VTDecodeInfoFlags flags, CVImageBufferRef px, CMTime at, CMTime length) {
                    if (status != noErr || !px) return;
                    @synchronized (passed) {
                        [passed addObject:@[when, (__bridge id)px]];
                        if (passed.count > most) [passed removeObjectAtIndex:0];
                    }
                }) == noErr;
        if (s) CFRelease(s);
        if ([next comparePositionInDecodeOrderWithPositionOfCursor:to] != NSOrderedAscending) break;
        ok = ok && [next stepInDecodeOrderByCount:1] == 1;
    }
    ok = VTDecompressionSessionWaitForAsynchronousFrames(_session) == noErr && ok;
    if (ok) self.at = next;
    return ok;
}

- (NSData *)pictureAt:(CMTime)t w:(uint32_t)w h:(uint32_t)h {
    AVSampleCursor *to = [self.track makeSampleCursorWithPresentationTimeStamp:t];
    if (!to) return nil;
    CVPixelBufferRef px = [self passedAt:to.presentationTimeStamp];
    if (!px) {
        if (![self decodeTo:to]) { [self forget]; return nil; }
        px = [self passedAt:to.presentationTimeStamp];
    }
    NSMutableData *out = [NSMutableData dataWithLength:(size_t)w * h * 4];
    return px && [self.scaler shrink:px into:out.mutableBytes w:w h:h] ? out : nil;
}
@end

@implementation KliqClipFile
- (instancetype)initWithPath:(NSString *)path {
    if (!(self = [super init])) return nil;
    _url = [NSURL fileURLWithPath:path];
    _wanted = [NSMutableArray array];
    _made = [NSMutableArray array];
    dispatch_queue_attr_t quick = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0);
    _large = dispatch_queue_create("app.kliq.clip.picture", quick);
    _strip = dispatch_queue_create("app.kliq.clip.strip", quick);
    return self;
}

- (bool)load {
    self.asset = [AVURLAsset URLAssetWithURL:self.url options:@{
        AVURLAssetPreferPreciseDurationAndTimingKey: @YES,
        AVURLAssetReferenceRestrictionsKey: @(AVAssetReferenceRestrictionForbidAll),
    }];
    dispatch_semaphore_t got = dispatch_semaphore_create(0);
    __block NSArray<AVAssetTrack *> *videos = nil, *sounds = nil;
    [self.asset loadTracksWithMediaType:AVMediaTypeVideo completionHandler:^(NSArray<AVAssetTrack *> *all, NSError *error) {
        (void)error;
        videos = all;
        dispatch_semaphore_signal(got);
    }];
    [self.asset loadTracksWithMediaType:AVMediaTypeAudio completionHandler:^(NSArray<AVAssetTrack *> *all, NSError *error) {
        (void)error;
        sounds = all;
        dispatch_semaphore_signal(got);
    }];
    dispatch_semaphore_wait(got, DISPATCH_TIME_FOREVER);
    dispatch_semaphore_wait(got, DISPATCH_TIME_FOREVER);
    self.video = videos.firstObject;
    self.sound = sounds.firstObject;
    if (!self.video || !self.video.decodable || self.video.formatDescriptions.count == 0) return false;
    self.end = [self endOfData];
    CGSize size = CGRectApplyAffineTransform((CGRect){ .size = self.video.naturalSize }, self.video.preferredTransform).size;
    double ms = CMTimeGetSeconds(self.end) * 1000, w = fabs(size.width), h = fabs(size.height);
    if (!(ms >= 1 && ms < 1e12 && w >= 1 && w < 65536 && h >= 1 && h < 65536)) return false;
    _info = (KliqClip){ .ms = (uint64_t)ms, .w = (uint32_t)lround(w), .h = (uint32_t)lround(h), .sound = self.sound ? 1 : 0 };
    self.large_maker = [self makerWithin:kCMTimeZero];
    self.decoder = [[KliqClipDecoder alloc] initWithAsset:self.asset track:self.video];
    // A key frame close enough on the strip, which is a sixtieth of its width, is far cheaper.
    self.strip_maker = [self makerWithin:CMTimeMultiplyByRatio(self.end, 1, 60)];
    // A file can have a good index and nothing behind it.
    return [self largeAt:0 w:64 h:64] != nil;
}

- (CMTime)timeOf:(uint64_t)ms {
    CMTime last = CMTimeSubtract(CMTimeMinimum(self.end, CMTimeRangeGetEnd(self.video.timeRange)), CMTimeMake(1, 1000));
    return CMTimeMaximum(CMTimeMinimum(shown_at(ms), last), kCMTimeZero);
}

- (NSData *)largeAt:(uint64_t)ms w:(uint32_t)w h:(uint32_t)h {
    return [self.decoder pictureAt:[self timeOf:ms] w:w h:h] ?: [self picture:ms from:self.large_maker w:w h:h];
}

// A program that died while it wrote leaves a last piece whose index promises more than there is.
// Decoding sound looks a few packets ahead, so the end is a little before the first missing one.
- (CMTime)endOfData {
    struct stat file;
    CMTime end = self.asset.duration;
    if (stat(self.url.fileSystemRepresentation, &file) != 0) return end;
    for (AVAssetTrack *t in self.sound ? @[self.video, self.sound] : @[self.video]) {
        AVSampleCursor *c = t.canProvideSampleCursors ? [t makeSampleCursorAtLastSampleInDecodeOrder] : nil;
        while (c && c.currentChunkStorageRange.offset + c.currentChunkStorageRange.length > file.st_size) {
            end = CMTimeMinimum(end, CMTimeSubtract(c.presentationTimeStamp, CMTimeMake(1, 10)));
            if ([c stepInDecodeOrderByCount:-1] != -1) break;
        }
    }
    return end;
}

- (AVAssetImageGenerator *)makerWithin:(CMTime)before {
    AVAssetImageGenerator *g = [AVAssetImageGenerator assetImageGeneratorWithAsset:self.asset];
    g.appliesPreferredTrackTransform = YES;
    g.requestedTimeToleranceBefore = before;
    g.requestedTimeToleranceAfter = kCMTimeZero;
    return g;
}

- (NSData *)picture:(uint64_t)ms from:(AVAssetImageGenerator *)maker w:(uint32_t)w h:(uint32_t)h {
    maker.maximumSize = CGSizeMake(w, h);
    __block NSData *out = nil;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [maker generateCGImageAsynchronouslyForTime:[self timeOf:ms] completionHandler:^(CGImageRef image, CMTime actual, NSError *error) {
        (void)actual;
        (void)error;
        if (image) out = rgba_of(image, w, h);
        dispatch_semaphore_signal(done);
    }];
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    return out;
}

// Makes one picture that is wanted, if there is one. Runs on the queue for its kind.
- (void)serve:(bool)large {
    KliqClipWish *wish = nil;
    os_unfair_lock_lock(&g_lock);
    if (g_file == self && self.ready && (large || self.made.count < MOST_WAITING))
        for (KliqClipWish *one in self.wanted)
            if ((one->_is.slot == 0) == large) { wish = one; break; }
    if (wish) [self.wanted removeObjectIdenticalTo:wish];
    os_unfair_lock_unlock(&g_lock);
    if (!wish) return;
    uint32_t w, h;
    fit(_info.w, _info.h, wish->_is.w, wish->_is.h, &w, &h);
    wish->_is.w = w;
    wish->_is.h = h;
    wish.rgba = large ? [self largeAt:wish->_is.ms w:w h:h] : [self picture:wish->_is.ms from:self.strip_maker w:w h:h];
    if (!wish.rgba) return;
    os_unfair_lock_lock(&g_lock);
    // One that was wanted before playing began would show the wrong moment now.
    if (g_file == self && !(large && g_player)) [self hand:wish];
    os_unfair_lock_unlock(&g_lock);
}

// Takes back a picture for this place that nobody has looked at. Returns whether there was one.
- (bool)takeBack:(uint32_t)slot {
    bool any = false;
    for (NSUInteger i = self.made.count; i-- > 0;)
        if (self.made[i]->_is.slot == slot && !self.made[i]->_announced) { [self.made removeObjectAtIndex:i]; any = true; }
    return any;
}

// Puts a picture out to be taken, with g_lock held. The one it replaces has its event still waiting.
- (void)hand:(KliqClipWish *)made {
    bool told = [self takeBack:made->_is.slot];
    [self.made addObject:made];
    if (!told) kliq_mac_push(KLIQ_EVENT_CLIP, KLIQ_CLIP_PICTURE, kliq_now_ns());
}

- (void)serveSoon:(bool)large { dispatch_async(large ? self.large : self.strip, ^{ @autoreleasepool { [self serve:large]; } }); }
@end

@implementation KliqClipPlayer
- (bool)start {
    self.scaler = [KliqClipScaler new];
    self.output = [[AVPlayerItemVideoOutput alloc] initWithPixelBufferAttributes:as_pixels()];
    AVPlayerItem *item = [AVPlayerItem playerItemWithAsset:self.file.asset];
    [item addOutput:self.output];
    item.forwardPlaybackEndTime = CMTimeMinimum(at_ms(_to), self.file.end);
    self.player = [AVPlayer playerWithPlayerItem:item];
    self.player.allowsExternalPlayback = NO;
    if (!self.scaler || !self.player) return false;
    __weak KliqClipPlayer *weak = self;
    void (^over)(NSNotification *) = ^(NSNotification *note) { (void)note; [weak finish]; };
    NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
    self.ends = @[ [center addObserverForName:AVPlayerItemDidPlayToEndTimeNotification object:item queue:nil usingBlock:over],
                   [center addObserverForName:AVPlayerItemFailedToPlayToEndTimeNotification object:item queue:nil usingBlock:over] ];
    self.beat = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_queue_create("app.kliq.clip.play", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0)));
    dispatch_source_set_timer(self.beat, DISPATCH_TIME_NOW, NSEC_PER_SEC / 60, NSEC_PER_SEC / 1000);
    dispatch_source_set_event_handler(self.beat, ^{ @autoreleasepool { [weak look]; } });
    dispatch_resume(self.beat);
    [self.player seekToTime:[self.file timeOf:_from] toleranceBefore:kCMTimeZero toleranceAfter:kCMTimeZero];
    [self.player play];
    return true;
}

// Hands over the picture that is due now. A still screen is recorded as one picture a second, so the
// same one goes out again 30 times a second, with its new moment: that is what moves the line.
- (void)look {
    double host = CACurrentMediaTime();
    CMTime now = [self.output itemTimeForHostTime:host], at = kCMTimeInvalid;
    if (!CMTIME_IS_NUMERIC(now)) return;
    // Until the jump to its start is done, the player may show something earlier.
    double ms = CMTimeGetSeconds(now) * 1000;
    bool inside = ms >= _from && ms < _to;
    if ([self.output hasNewPixelBufferForItemTime:now]) {
        CVPixelBufferRef px = [self.output copyPixelBufferForItemTime:now itemTimeForDisplay:&at];
        if (!px) return;
        NSMutableData *out = inside ? [NSMutableData dataWithLength:(size_t)_w * _h * 4] : nil;
        bool ok = out && [self.scaler shrink:px into:out.mutableBytes w:_w h:_h];
        CVPixelBufferRelease(px);
        if (!ok) return;
        self.last = out;
    } else if (!inside || !self.last || host - _shown < 1.0 / 30) {
        return;
    }
    _shown = host;
    KliqClipWish *made = [KliqClipWish new];
    made->_is = (KliqClipPicture){ .ms = (uint64_t)ms, .w = _w, .h = _h };
    made.rgba = self.last;
    os_unfair_lock_lock(&g_lock);
    if (g_player == self) [self.file hand:made];
    os_unfair_lock_unlock(&g_lock);
}

- (void)finish {
    os_unfair_lock_lock(&g_lock);
    if (g_player == self) kliq_mac_push(KLIQ_EVENT_CLIP, KLIQ_CLIP_PLAYED, kliq_now_ns());
    os_unfair_lock_unlock(&g_lock);
}

- (void)stop {
    [self.player pause];
    if (self.beat) dispatch_source_cancel(self.beat);
    for (id one in self.ends) [NSNotificationCenter.defaultCenter removeObserver:one];
    [self.player replaceCurrentItemWithPlayerItem:nil];
}
@end

// Reads the pictures or the sound of a part in order.
static AVAssetReaderTrackOutput *read_part(KliqClipFile *file, AVAssetTrack *track, NSDictionary *as, CMTime from, CMTime to, AVAssetReader **reader) {
    AVAssetReader *r = [AVAssetReader assetReaderWithAsset:file.asset error:nil];
    AVAssetReaderTrackOutput *out = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track outputSettings:as];
    out.alwaysCopiesSampleData = NO;
    if (!r || ![r canAddOutput:out]) return nil;
    [r addOutput:out];
    r.timeRange = CMTimeRangeFromTimeToTime(from, to);
    *reader = r;
    return [r startReading] ? out : nil;
}

// The pictures of a part for an MP4, their times counted from its start.
@interface KliqClipPictures : NSObject {
    CMSampleBufferRef _held;  // its length is known once the next one is there
    int64_t _held_at;
}
@property (nonatomic, strong) KliqClipSaver *saver;
@property (nonatomic, strong) AVAssetReader *reader;
@property (nonatomic, strong) AVAssetReaderTrackOutput *output;
@property (nonatomic, strong) NSMutableArray *head;  // encoded again, before the copied ones
@property (nonatomic) CMTime from, first, last;      // first and last bound what is on the screen
@property (nonatomic) CMTime key;
@property (nonatomic) int64_t length;
@property (nonatomic) bool copies, begun, failed;
@end

static void took_encoded(void *into, void *frame, OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sample) {
    NSMutableArray *all = (__bridge NSMutableArray *)into;
    @synchronized (all) { [all addObject:status == noErr && sample ? (__bridge id)sample : NSNull.null]; }
}

@implementation KliqClipPictures
- (void)dealloc {
    if (_held) CFRelease(_held);
    [_reader cancelReading];
}

- (CMVideoFormatDescriptionRef)format { return (__bridge CMVideoFormatDescriptionRef)self.saver.file.video.formatDescriptions.firstObject; }

- (bool)openToEncode {
    AVAssetReader *r = nil;
    self.output = read_part(self.saver.file, self.saver.file.video, as_pixels(), self.first, self.last, &r);
    self.reader = r;
    return self.output != nil;
}

// False when this recording has to be encoded as a whole.
- (bool)openToCopy {
    AVAssetTrack *t = self.saver.file.video;
    if (!plain_times(t) || CMFormatDescriptionGetMediaSubType(self.format) != kCMVideoCodecType_H264) return false;
    AVSampleCursor *c = [t makeSampleCursorWithPresentationTimeStamp:self.first];
    while (c && !c.currentSampleSyncInfo.sampleIsFullSync) {
        if ([c stepInDecodeOrderByCount:1] != 1 || CMTimeCompare(c.presentationTimeStamp, self.last) >= 0) return false;
    }
    if (!c) return false;
    self.key = c.presentationTimeStamp;
    self.head = [NSMutableArray array];
    if (CMTimeCompare(self.key, self.first) > 0 && ![self encodeHead]) return false;
    AVAssetReader *r = nil;
    self.output = read_part(self.saver.file, t, nil, self.key, self.last, &r);
    self.reader = r;
    self.copies = true;
    return self.output != nil;
}

- (bool)encodeHead {
    CMVideoDimensions size = CMVideoFormatDescriptionGetDimensions(self.format);
    VTCompressionSessionRef s = NULL;
    NSMutableArray *encoded = [NSMutableArray array];
    if (VTCompressionSessionCreate(NULL, size.width, size.height, kCMVideoCodecType_H264, NULL, NULL, NULL, took_encoded, (__bridge void *)encoded, &s) != noErr) return false;
    // What the recorder's writer asks for. In real time, or the parameter sets differ.
    NSMutableDictionary *how = [@{
        (id)kVTCompressionPropertyKey_RealTime: @YES,
        (id)kVTCompressionPropertyKey_ProfileLevel: (id)kVTProfileLevel_H264_High_AutoLevel,
        (id)kVTCompressionPropertyKey_Quality: @KLIQ_MAC_QUALITY,
        (id)kVTCompressionPropertyKey_ExpectedFrameRate: @60,
        (id)kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration: @2,
        (id)kVTCompressionPropertyKey_AllowFrameReordering: @NO,
    } mutableCopy];
    how[(id)kVTCompressionPropertyKey_ColorPrimaries] = (__bridge id)CMFormatDescriptionGetExtension(self.format, kCMFormatDescriptionExtension_ColorPrimaries);
    how[(id)kVTCompressionPropertyKey_TransferFunction] = (__bridge id)CMFormatDescriptionGetExtension(self.format, kCMFormatDescriptionExtension_TransferFunction);
    how[(id)kVTCompressionPropertyKey_YCbCrMatrix] = (__bridge id)CMFormatDescriptionGetExtension(self.format, kCMFormatDescriptionExtension_YCbCrMatrix);
    bool ok = VTSessionSetProperties(s, (__bridge CFDictionaryRef)how) == noErr;
    AVAssetReader *r = nil;
    AVAssetReaderTrackOutput *out = ok ? read_part(self.saver.file, self.saver.file.video, as_pixels(), self.first, self.key, &r) : nil;
    NSUInteger given = 0;
    CMSampleBufferRef b;
    while (out && ok && !self.saver->_stop && (b = [out copyNextSampleBuffer])) {
        CVImageBufferRef px = CMSampleBufferGetImageBuffer(b);
        CMTime at = CMSampleBufferGetOutputPresentationTimeStamp(b);
        if (px && CMTimeCompare(at, self.key) < 0) {
            ok = VTCompressionSessionEncodeFrame(s, px, at, kCMTimeInvalid, NULL, NULL, NULL) == noErr;
            given++;
        }
        CFRelease(b);
        // Only a few at a time, so that stopping doesn't have to wait for all of them.
        for (int i = 0; i < 1000 && !self.saver->_stop; i++, usleep(500)) @synchronized (encoded) { if (encoded.count + 8 >= given) break; }
    }
    ok = VTCompressionSessionCompleteFrames(s, kCMTimeInvalid) == noErr && ok && out && r.status == AVAssetReaderStatusCompleted;
    VTCompressionSessionInvalidate(s);
    CFRelease(s);
    @synchronized (encoded) {
        if (!ok || given == 0 || encoded.count != given) return false;
        for (id one in encoded) {
            CMSampleBufferRef sample = one == NSNull.null ? NULL : [self underOneDescription:(__bridge CMSampleBufferRef)one];
            if (!sample) return false;
            [self.head addObject:CFBridgingRelease(sample)];
        }
    }
    return true;
}

static NSData *parameter_sets(CMFormatDescriptionRef f) {
    NSDictionary *atoms = (__bridge NSDictionary *)CMFormatDescriptionGetExtension(f, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
    id sets = atoms[@"avcC"];
    return [sets isKindOfClass:NSArray.class] ? [sets firstObject] : sets;
}

// The same picture under the recording's own description, or NULL when it wouldn't decode there.
- (CMSampleBufferRef)underOneDescription:(CMSampleBufferRef)s CF_RETURNS_RETAINED {
    NSData *theirs = parameter_sets(self.format);
    CMBlockBufferRef data = CMSampleBufferGetDataBuffer(s);
    if (!theirs || !data || ![theirs isEqualToData:parameter_sets(CMSampleBufferGetFormatDescription(s))]) return NULL;
    CMSampleTimingInfo t = { kCMTimeInvalid, CMSampleBufferGetPresentationTimeStamp(s), kCMTimeInvalid };
    size_t size = CMSampleBufferGetTotalSampleSize(s);
    CMSampleBufferRef out = NULL;
    if (CMSampleBufferCreateReady(NULL, data, self.format, 1, 1, &t, 1, &size, &out) != noErr) return NULL;
    CFDictionaryRef from = CFArrayGetValueAtIndex(CMSampleBufferGetSampleAttachmentsArray(s, true), 0);
    CFMutableDictionaryRef to = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(CMSampleBufferGetSampleAttachmentsArray(out, true), 0);
    const CFStringRef keep[] = { kCMSampleAttachmentKey_NotSync, kCMSampleAttachmentKey_DependsOnOthers, kCMSampleAttachmentKey_IsDependedOnByOthers };
    for (int i = 0; i < 3; i++) {
        const void *v = CFDictionaryGetValue(from, keep[i]);
        if (v) CFDictionarySetValue(to, keep[i], v);
    }
    return out;
}

// Whether decoding can start here without any picture before: H.264 calls it an IDR picture.
static bool stands_alone(CMSampleBufferRef s) {
    CMBlockBufferRef data = CMSampleBufferGetDataBuffer(s);
    int width = 0;
    if (!data || CMVideoFormatDescriptionGetH264ParameterSetAtIndex(CMSampleBufferGetFormatDescription(s), 0, NULL, NULL, NULL, &width) != noErr || width != 4) return false;
    for (size_t at = 0, size = CMBlockBufferGetDataLength(data); at + 5 <= size;) {
        uint8_t b[5];
        if (CMBlockBufferCopyDataBytes(data, at, 5, b) != noErr) return false;
        if ((b[4] & 31) == 5) return true;
        at += 4 + ((size_t)b[0] << 24 | (size_t)b[1] << 16 | (size_t)b[2] << 8 | b[3]);
    }
    return false;
}

// The next picture as the file has it, or NULL at the end and when something is wrong.
- (CMSampleBufferRef)pull CF_RETURNS_RETAINED {
    if (self.head.count > 0) {
        CMSampleBufferRef s = (CMSampleBufferRef)CFBridgingRetain(self.head.firstObject);
        [self.head removeObjectAtIndex:0];
        return s;
    }
    CMSampleBufferRef s;
    while ((s = [self.output copyNextSampleBuffer])) {
        CMItemCount n = CMSampleBufferGetNumSamples(s);
        CMTime at = CMSampleBufferGetOutputPresentationTimeStamp(s), decoded = CMSampleBufferGetOutputDecodeTimeStamp(s);
        bool inside = n > 0 && CMTimeCompare(at, self.last) < 0 && (!self.copies || CMTimeCompare(at, self.key) >= 0);
        if (!inside) { CFRelease(s); continue; }
        if (!self.copies) return s;
        bool plain = n == 1 && (!CMTIME_IS_VALID(decoded) || CMTimeCompare(at, decoded) == 0);
        if (plain && !self.begun) plain = stands_alone(s);
        self.begun = true;
        if (plain) return s;
        CFRelease(s);
        self.failed = true;
        return NULL;
    }
    if (self.reader.status != AVAssetReaderStatusCompleted) self.failed = true;
    return NULL;
}

- (CMSampleBufferRef)next CF_RETURNS_RETAINED {
    if (!_held) {
        if (!(_held = [self pull])) return NULL;
        _held_at = 0;  // also when it was on the screen before the part begins
    }
    CMSampleBufferRef after = [self pull];
    if (self.failed) { if (after) CFRelease(after); return NULL; }
    int64_t at = after ? MAX(ticks(CMTimeSubtract(CMSampleBufferGetOutputPresentationTimeStamp(after), self.from)), _held_at + 1) : MAX(self.length, _held_at + 1);
    CMSampleTimingInfo t = { CMTimeMake(at - _held_at, SCALE), CMTimeMake(_held_at, SCALE), kCMTimeInvalid };
    CMSampleBufferRef out = NULL;
    if (CMSampleBufferCreateCopyWithNewTiming(NULL, _held, 1, &t, &out) != noErr) self.failed = true;
    CFRelease(_held);
    _held = after;
    _held_at = at;
    return out;
}
@end

@implementation KliqClipSaver
- (CMTime)from { return at_ms(_what.from_ms); }
- (bool)toTheEnd { return _what.to_ms >= self.file->_info.ms; }
- (CMTime)to { return self.toTheEnd ? self.file.end : at_ms(_what.to_ms); }
- (void)reached:(double)share { _progress = (uint32_t)(MIN(MAX(share, 0), 0.999) * 1000); }

- (KliqClipPictures *)picturesCopied:(bool)copied {
    KliqClipPictures *p = [KliqClipPictures new];
    p.saver = self;
    p.from = self.from;
    p.first = shown_at(_what.from_ms);
    p.last = self.toTheEnd ? self.file.end : CMTimeMake((int64_t)_what.to_ms * 1000 - 500, 1000000);
    p.length = ticks(CMTimeSubtract(self.to, self.from));
    return (copied ? [p openToCopy] : [p openToEncode]) ? p : nil;
}

- (AVAssetWriterInput *)inputFor:(KliqClipPictures *)p {
    if (p.copies) return [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:nil sourceFormatHint:p.format];
    CMVideoDimensions size = CMVideoFormatDescriptionGetDimensions(p.format);
    bool hevc = CMFormatDescriptionGetMediaSubType(p.format) == kCMVideoCodecType_HEVC;
    NSMutableDictionary *how = [@{
        AVVideoQualityKey: @KLIQ_MAC_QUALITY,
        AVVideoExpectedSourceFrameRateKey: @60, AVVideoMaxKeyFrameIntervalDurationKey: @2, AVVideoAllowFrameReorderingKey: @NO,
    } mutableCopy];
    if (!hevc) how[AVVideoProfileLevelKey] = AVVideoProfileLevelH264HighAutoLevel;
    NSMutableDictionary *settings = [@{
        AVVideoCodecKey: hevc ? AVVideoCodecTypeHEVC : AVVideoCodecTypeH264, AVVideoWidthKey: @(size.width), AVVideoHeightKey: @(size.height),
        AVVideoCompressionPropertiesKey: how,
    } mutableCopy];
    id primaries = (__bridge id)CMFormatDescriptionGetExtension(p.format, kCMFormatDescriptionExtension_ColorPrimaries);
    id curve = (__bridge id)CMFormatDescriptionGetExtension(p.format, kCMFormatDescriptionExtension_TransferFunction);
    id matrix = (__bridge id)CMFormatDescriptionGetExtension(p.format, kCMFormatDescriptionExtension_YCbCrMatrix);
    if (primaries && curve && matrix)
        settings[AVVideoColorPropertiesKey] = @{ AVVideoColorPrimariesKey: primaries, AVVideoTransferFunctionKey: curve, AVVideoYCbCrMatrixKey: matrix };
    return [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:settings];
}

// The samples of `s` that lie in the part, with their time counted from its start.
- (CMSampleBufferRef)cutSound:(CMSampleBufferRef)s CF_RETURNS_RETAINED {
    CMItemCount n = CMSampleBufferGetNumSamples(s);
    int64_t at = CMTimeConvertScale(CMTimeSubtract(CMSampleBufferGetOutputPresentationTimeStamp(s), self.from), RATE, kCMTimeRoundingMethod_RoundHalfAwayFromZero).value;
    int64_t length = CMTimeConvertScale(CMTimeSubtract(self.to, self.from), RATE, kCMTimeRoundingMethod_RoundTowardZero).value;
    int64_t skip = MAX(-at, 0), stay = MIN(at + n, length) - at - skip;
    if (n <= 0 || stay <= 0) return NULL;
    CMSampleBufferRef piece = NULL, out = NULL;
    if (CMSampleBufferCopySampleBufferForRange(NULL, s, CFRangeMake(skip, stay), &piece) != noErr) return NULL;
    CMSampleTimingInfo t = { CMTimeMake(1, RATE), CMTimeMake(at + skip, RATE), kCMTimeInvalid };
    if (CMSampleBufferCreateCopyWithNewTiming(NULL, piece, 1, &t, &out) != noErr) out = NULL;
    CFRelease(piece);
    return out;
}

- (bool)writePictures:(KliqClipPictures *)p {
    unlink(self.part.fileSystemRepresentation);
    AVAssetWriter *w = [AVAssetWriter assetWriterWithURL:[NSURL fileURLWithPath:self.part] fileType:AVFileTypeMPEG4 error:nil];
    AVAssetWriterInput *video = [self inputFor:p], *sound = nil;
    video.mediaTimeScale = SCALE;
    video.transform = self.file.video.preferredTransform;
    if (!w || ![w canAddInput:video]) return false;
    [w addInput:video];
    AVAssetReader *hearing = nil;
    AVAssetReaderTrackOutput *heard = nil;
    if (self.file.sound) {
        CMAudioFormatDescriptionRef f = (__bridge CMAudioFormatDescriptionRef)self.file.sound.formatDescriptions.firstObject;
        const AudioStreamBasicDescription *d = f ? CMAudioFormatDescriptionGetStreamBasicDescription(f) : NULL;
        int channels = d && d->mChannelsPerFrame == 1 ? 1 : 2;
        CMTime until = CMTimeMinimum(self.to, CMTimeRangeGetEnd(self.file.sound.timeRange));
        if (CMTimeCompare(self.from, until) < 0) {
            heard = read_part(self.file, self.file.sound, @{
                AVFormatIDKey: @(kAudioFormatLinearPCM), AVSampleRateKey: @(RATE), AVNumberOfChannelsKey: @(channels),
                AVLinearPCMBitDepthKey: @32, AVLinearPCMIsFloatKey: @YES, AVLinearPCMIsNonInterleaved: @NO, AVLinearPCMIsBigEndianKey: @NO,
            }, self.from, until, &hearing);
            if (!heard) return false;
            sound = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeAudio outputSettings:@{
                AVFormatIDKey: @(kAudioFormatMPEG4AAC), AVSampleRateKey: @(RATE), AVNumberOfChannelsKey: @(channels), AVEncoderBitRateKey: @(80000 * channels),
            }];
            if (![w canAddInput:sound]) return false;
            [w addInput:sound];
        }
    }
    if (![w startWriting]) return false;
    [w startSessionAtSourceTime:kCMTimeZero];
    bool ok = true, pictures = true, sounds = sound != nil;
    // The writer takes whichever of the two is behind.
    while (ok && (pictures || sounds) && !_stop && w.status == AVAssetWriterStatusWriting) @autoreleasepool {
        bool idle = true;
        if (pictures && video.readyForMoreMediaData) {
            idle = false;
            CMSampleBufferRef s = [p next];
            if (s) {
                [self reached:(double)CMSampleBufferGetPresentationTimeStamp(s).value / MAX(p.length, 1)];
                ok = [video appendSampleBuffer:s];
                CFRelease(s);
            } else {
                pictures = false;
                ok = !p.failed;
                [video markAsFinished];
            }
        }
        if (ok && sounds && sound.readyForMoreMediaData) {
            idle = false;
            CMSampleBufferRef s = [heard copyNextSampleBuffer];
            if (s) {
                CMSampleBufferRef cut = [self cutSound:s];
                if (cut) { ok = [sound appendSampleBuffer:cut]; CFRelease(cut); }
                CFRelease(s);
            } else {
                sounds = false;
                ok = hearing.status == AVAssetReaderStatusCompleted;
                [sound markAsFinished];
            }
        }
        if (idle) usleep(500);
    }
    [hearing cancelReading];
    if (!ok || pictures || sounds || _stop || w.status != AVAssetWriterStatusWriting) {
        [w cancelWriting];
        return false;
    }
    [w endSessionAtSourceTime:CMTimeMake(p.length, SCALE)];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [w finishWritingWithCompletionHandler:^{ dispatch_semaphore_signal(done); }];
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    return w.status == AVAssetWriterStatusCompleted;
}

- (bool)writeMP4 {
    KliqClipPictures *p = [self picturesCopied:true];
    if (p && [self writePictures:p]) return true;
    // Anything the copying tripped over; a full disk fails here just the same.
    if (_stop || (p && !p.failed)) return false;
    p = [self picturesCopied:false];
    return p && [self writePictures:p];
}

- (bool)writeGIF {
    KliqClip *is = &self.file->_info;
    if (!CGAffineTransformIsIdentity(self.file.video.preferredTransform)) return false;  // Kliq turns none
    uint32_t w, h, side = MAX(_what.max_side, 1u);
    fit(is->w, is->h, side, side, &w, &h);
    // A GIF counts in hundredths of a second, so only whole ones keep the pictures even.
    uint64_t step = MAX((100 + _what.fps - 1) / MAX(_what.fps, 1u), 2u) * 10;
    AVAssetReader *r = nil;
    AVAssetReaderTrackOutput *out = read_part(self.file, self.file.video, as_pixels(), shown_at(_what.from_ms), self.to, &r);
    FILE *f = out ? fopen(self.part.fileSystemRepresentation, "wb") : NULL;
    KliqGif *g = f ? kliq_gif_open(f, w, h) : NULL;
    KliqClipScaler *scaler = [KliqClipScaler new];
    bool ok = g != NULL;
    NSMutableData *small = [NSMutableData dataWithLength:(size_t)w * h * 4];
    const uint64_t length = (uint64_t)llround(CMTimeGetSeconds(CMTimeSubtract(self.to, self.from)) * 1000);
    uint64_t due = 0;  // the next time that gets a picture
    CMSampleBufferRef held = NULL;
    while (ok && !_stop && due < length) @autoreleasepool {
        CMSampleBufferRef after = [out copyNextSampleBuffer];
        if (after && !CMSampleBufferGetImageBuffer(after)) { CFRelease(after); continue; }
        uint64_t until = length;
        if (after) until = (uint64_t)MIN(MAX(ceil(CMTimeGetSeconds(CMTimeSubtract(CMSampleBufferGetOutputPresentationTimeStamp(after), self.from)) * 1000 - 0.5), 0), (double)length);
        else if (r.status != AVAssetReaderStatusCompleted) ok = false;
        // One that is over before the next time comes is left out, and one that stays is written once.
        if (ok && held && due < until) {
            ok = [scaler shrink:CMSampleBufferGetImageBuffer(held) into:small.mutableBytes w:w h:h] && kliq_gif_add(g, small.bytes, due);
            due = (until + step - 1) / step * step;
            [self reached:(double)until / length];
        }
        if (held) CFRelease(held);
        held = after;
        if (!after) break;
    }
    if (held) CFRelease(held);
    [r cancelReading];
    if (g) ok = kliq_gif_close(g, length) && ok;
    if (f) ok = fclose(f) == 0 && ok;
    return ok && !_stop;
}

// Whether `path` names the recording itself, which must stay as it is.
- (bool)overOriginal {
    struct stat a, b;
    return stat(self.path.fileSystemRepresentation, &a) == 0 && stat(self.file.url.fileSystemRepresentation, &b) == 0 && a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

- (void)run {
    id<NSObject> awake = [NSProcessInfo.processInfo beginActivityWithOptions:NSActivityUserInitiated reason:@"Saving part of a recording"];
    bool ok = !_stop && ![self overOriginal] && (_what.kind == KLIQ_CLIP_GIF ? [self writeGIF] : [self writeMP4]);
    os_unfair_lock_lock(&g_lock);
    ok = ok && !_stop;  // from here on it is too late to cancel
    os_unfair_lock_unlock(&g_lock);
    ok = ok && rename(self.part.fileSystemRepresentation, self.path.fileSystemRepresentation) == 0;
    if (!ok) unlink(self.part.fileSystemRepresentation);
    if (ok) _progress = 1000;
    [NSProcessInfo.processInfo endActivity:awake];
    os_unfair_lock_lock(&g_lock);
    if (g_saver == self) {
        g_saver = nil;
        kliq_mac_push(KLIQ_EVENT_CLIP, ok ? KLIQ_CLIP_SAVED : _stop ? KLIQ_CLIP_CANCELLED : KLIQ_CLIP_UNSAVED, kliq_now_ns());
    }
    os_unfair_lock_unlock(&g_lock);
}
@end

// `.Kliq … .mp4.part` next to the target, also for a GIF: the app removes files with such a name
// when a crash has left one.
static NSString *part_name(NSString *path) {
    NSString *name = path.lastPathComponent;
    if (![name hasPrefix:@"Kliq "]) name = [@"Kliq " stringByAppendingString:name];
    if (![name hasSuffix:@".mp4"]) name = [name stringByAppendingString:@".mp4"];
    if (strlen(name.fileSystemRepresentation) > 240) name = [NSString stringWithFormat:@"Kliq %d.mp4", getpid()];
    return [path.stringByDeletingLastPathComponent stringByAppendingPathComponent:[NSString stringWithFormat:@".%@.part", name]];
}

static void replace_player(KliqClipPlayer *player) {
    os_unfair_lock_lock(&g_lock);
    KliqClipPlayer *old = g_player;
    g_player = player;
    if (old) [old.file takeBack:0];
    os_unfair_lock_unlock(&g_lock);
    [old stop];
}

static void replace_file(KliqClipFile *file) {
    replace_player(nil);
    os_unfair_lock_lock(&g_lock);
    KliqClipFile *old = g_file;
    if (g_saver) g_saver->_stop = true;
    g_saver = nil;
    g_file = file;
    os_unfair_lock_unlock(&g_lock);
    if (!old && !file) return;
    kliq_mac_forget(KLIQ_EVENT_CLIP);
    // Letting go of it may take a moment.
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ (void)old; });
}

uint32_t kliq_clip_can(void) { return KLIQ_CAN_TRIM | KLIQ_CAN_GIF | KLIQ_CAN_PLAY; }

void kliq_clip_open(const uint8_t *path, size_t len) {
    @autoreleasepool {
        NSString *name = kliq_mac_text(path, len);
        KliqClipFile *file = [[KliqClipFile alloc] initWithPath:name.length > 0 ? name : @"/"];
        replace_file(file);
        dispatch_async(file.large, ^{ @autoreleasepool {
            bool ok = [file load];
            os_unfair_lock_lock(&g_lock);
            NSUInteger wanted = file.wanted.count;
            if (g_file == file) {
                file.ready = ok;
                kliq_mac_push(KLIQ_EVENT_CLIP, ok ? KLIQ_CLIP_OPENED : KLIQ_CLIP_BROKEN, kliq_now_ns());
            }
            os_unfair_lock_unlock(&g_lock);
            for (NSUInteger i = 0; ok && i < wanted; i++) [file serveSoon:false];
            if (ok) [file serveSoon:true];
        } });
    }
}

uint32_t kliq_clip_info(KliqClip *out) {
    os_unfair_lock_lock(&g_lock);
    bool ready = g_file.ready;
    if (ready && out) *out = g_file->_info;
    os_unfair_lock_unlock(&g_lock);
    return ready ? 1 : 0;
}

void kliq_clip_want(uint32_t slot, uint64_t ms, uint32_t max_w, uint32_t max_h) {
    @autoreleasepool {
        if (max_w == 0 || max_h == 0) return;
        KliqClipWish *wish = [KliqClipWish new];
        wish->_is = (KliqClipPicture){ .ms = MIN(ms, 1000000000000), .slot = slot, .w = max_w, .h = max_h };
        os_unfair_lock_lock(&g_lock);
        KliqClipFile *file = g_file;
        for (NSUInteger i = file.wanted.count; i-- > 0;)
            if (file.wanted[i]->_is.slot == slot) [file.wanted removeObjectAtIndex:i];
        [file.wanted addObject:wish];
        os_unfair_lock_unlock(&g_lock);
        [file serveSoon:slot == 0];
    }
}

uint32_t kliq_clip_picture_info(KliqClipPicture *out) {
    os_unfair_lock_lock(&g_lock);
    KliqClipWish *first = g_file.made.firstObject;
    if (first) first->_announced = true;
    os_unfair_lock_unlock(&g_lock);
    if (first && out) *out = first->_is;
    return first ? 1 : 0;
}

size_t kliq_clip_picture(uint8_t *out, size_t cap) {
    @autoreleasepool {
        os_unfair_lock_lock(&g_lock);
        KliqClipFile *file = g_file;
        KliqClipWish *first = file.made.firstObject;
        size_t size = first.rgba.length;
        bool take = first && out && cap >= size;
        if (take) [file.made removeObjectAtIndex:0];
        os_unfair_lock_unlock(&g_lock);
        if (!take) return size;
        memcpy(out, first.rgba.bytes, size);
        [file serveSoon:false];
        return size;
    }
}

uint32_t kliq_clip_play(uint64_t from_ms, uint64_t to_ms, uint32_t max_w, uint32_t max_h) {
    @autoreleasepool {
        os_unfair_lock_lock(&g_lock);
        KliqClipFile *file = g_file.ready ? g_file : nil;
        os_unfair_lock_unlock(&g_lock);
        if (!file || max_w == 0 || max_h == 0 || from_ms >= MIN(to_ms, file->_info.ms)) return 0;
        KliqClipPlayer *p = [KliqClipPlayer new];
        p.file = file;
        p->_from = from_ms;
        p->_to = MIN(to_ms, file->_info.ms);
        fit(file->_info.w, file->_info.h, max_w, max_h, &p->_w, &p->_h);
        replace_player(p);
        if ([p start]) return 1;
        replace_player(nil);
        return 0;
    }
}

void kliq_clip_pause(void) {
    @autoreleasepool { replace_player(nil); }
}

uint32_t kliq_clip_save(const KliqClipSave *what, const uint8_t *path, size_t len) {
    @autoreleasepool {
        NSString *to = kliq_mac_text(path, len);
        if (!what || what->kind > KLIQ_CLIP_GIF || to.length == 0) return 0;
        KliqClipSaver *s = [KliqClipSaver new];
        s->_what = *what;
        s.path = to;
        s.part = part_name(to);
        os_unfair_lock_lock(&g_lock);
        KliqClipFile *file = g_file;
        uint64_t to_ms = file.ready ? MIN(what->to_ms, file->_info.ms) : 0;
        bool ok = !g_saver && to_ms >= 2 && what->from_ms <= to_ms - 2;
        if (ok) {
            s.file = file;
            g_saver = s;
        }
        os_unfair_lock_unlock(&g_lock);
        if (!ok) return 0;
        dispatch_group_async(all_saves(), queue_for_saves(), ^{ @autoreleasepool { [s run]; } });
        return 1;
    }
}

uint32_t kliq_clip_progress(void) {
    os_unfair_lock_lock(&g_lock);
    uint32_t p = g_saver ? g_saver->_progress : 0;
    os_unfair_lock_unlock(&g_lock);
    return p;
}

void kliq_clip_cancel(void) {
    os_unfair_lock_lock(&g_lock);
    if (g_saver) g_saver->_stop = true;
    os_unfair_lock_unlock(&g_lock);
}

void kliq_clip_close(void) {
    replace_file(nil);
    dispatch_group_wait(all_saves(), DISPATCH_TIME_FOREVER);
}
