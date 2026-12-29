// Text recognition with Vision, off the UI thread.
#import "kliq_mac.h"
#import <Vision/Vision.h>
#include <stdatomic.h>

static NSString *g_text = @"";
static _Atomic uint32_t g_ticket;

uint32_t kliq_ocr_start(const uint8_t *rgba, size_t len, uint32_t w, uint32_t h, uint32_t exact) {
    if (!rgba || w == 0 || h == 0 || len < (size_t)w * h * 4) return 0;
    NSData *pixels = [NSData dataWithBytes:rgba length:(size_t)w * h * 4];
    uint32_t ticket = atomic_fetch_add(&g_ticket, 1u) + 1u;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        @autoreleasepool {
            CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
            CGDataProviderRef data = CGDataProviderCreateWithCFData((__bridge CFDataRef)pixels);
            CGImageRef img = CGImageCreate(w, h, 8, 32, (size_t)w * 4, srgb,
                (CGBitmapInfo)kCGImageAlphaNoneSkipLast, data, NULL, false, kCGRenderingIntentDefault);
            VNRecognizeTextRequest *req = [VNRecognizeTextRequest new];
            req.recognitionLevel = VNRequestTextRecognitionLevelAccurate;
            req.usesLanguageCorrection = YES;
            req.automaticallyDetectsLanguage = YES;
            NSMutableArray<NSString *> *lines = [NSMutableArray array];
            if (img && [[[VNImageRequestHandler alloc] initWithCGImage:img options:@{}] performRequests:@[ req ] error:nil]) {
                for (VNRecognizedTextObservation *o in req.results) {
                    NSString *s = [o topCandidates:1].firstObject.string;
                    if (s.length > 0) [lines addObject:s];
                }
            }
            CGImageRelease(img);
            CGDataProviderRelease(data);
            CGColorSpaceRelease(srgb);
            NSString *text = [lines componentsJoinedByString:@"\n"];
            dispatch_async(dispatch_get_main_queue(), ^{
                g_text = text;
                kliq_mac_push(KLIQ_EVENT_OCR, ticket, kliq_now_ns());
            });
        }
    });
    return ticket;
}

size_t kliq_ocr_text(uint8_t *out, size_t cap) { return kliq_mac_copy_text(g_text, out, cap); }

size_t kliq_ocr_words(uint8_t *out, size_t cap) { return 0; }  // to be written
