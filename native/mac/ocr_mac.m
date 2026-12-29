// Text recognition with Vision, off the UI thread.
#import "kliq_mac.h"
#import <Vision/Vision.h>
#include <stdatomic.h>

typedef struct Shot { const uint8_t *rgba; int w, h; } Shot;

@interface OcrWord : NSObject
@property (nonatomic, copy) NSString *text;
@property (nonatomic) CGRect at;  // whole pixels from the top left
@property (nonatomic) CGRect over;  // with what other looks at the same word saw of it
@property (nonatomic) BOOL cut;  // the edge of a part may go through it
@end
@implementation OcrWord
@end

@interface OcrLine : NSObject
@property (nonatomic, copy) NSString *text;  // as Vision gave it
@property (nonatomic) NSMutableArray<OcrWord *> *words;
@property (nonatomic) CGRect at;  // around its words
@end
@implementation OcrLine
@end

@interface OcrResult : NSObject
@property (nonatomic) uint32_t ticket;
@property (nonatomic, copy) NSString *text, *rows;
@end
@implementation OcrResult
@end

// Places

// The usual colour in a box, channel by channel, which is the paper: letters fill less than half.
static void paper_of(const Shot *p, int x0, int y0, int x1, int y1, int paper[3]) {
    uint32_t count[3][256] = { 0 }, half = (uint32_t)(x1 - x0) * (uint32_t)(y1 - y0) / 2;
    for (int y = y0; y < y1; y++) {
        const uint8_t *q = p->rgba + ((size_t)y * p->w + x0) * 4;
        for (int x = x0; x < x1; x++, q += 4) for (int c = 0; c < 3; c++) count[c][q[c]]++;
    }
    for (int c = 0; c < 3; c++) {
        uint32_t seen = 0;
        int v = 0;
        while (v < 255 && (seen += count[c][v]) <= half) v++;
        paper[c] = v;
    }
}

// Whether anything but paper is on a row or column of pixels.
static bool has_ink(const Shot *p, int x0, int y0, int x1, int y1, const int paper[3]) {
    for (int y = y0; y < y1; y++) {
        const uint8_t *q = p->rgba + ((size_t)y * p->w + x0) * 4;
        for (int x = x0; x < x1; x++, q += 4) for (int c = 0; c < 3; c++) if (abs(q[c] - paper[c]) > 20) return true;
    }
    return false;
}

// Vision's boxes can cut a few pixels off the outer letters. Moves each side outwards for as long as
// there is ink, over gaps as small as those between letters, but by half a line's height at most.
// Too large does no harm; too small would show a part of what the box is meant to cover.
static CGRect whole_word(const Shot *p, CGRect box) {
    box = CGRectIntersection(CGRectIntegral(box), CGRectMake(0, 0, p->w, p->h));
    if (CGRectIsEmpty(box)) return CGRectNull;
    int x0 = (int)CGRectGetMinX(box), y0 = (int)CGRectGetMinY(box), x1 = (int)CGRectGetMaxX(box), y1 = (int)CGRectGetMaxY(box);
    int side = MIN(x1 - x0, y1 - y0), reach = MAX(3, side / 2), gap = MAX(2, side / 10), paper[3];
    int left = MAX(0, x0 - reach), top = MAX(0, y0 - reach), right = MIN(p->w, x1 + reach), bottom = MIN(p->h, y1 + reach);
    paper_of(p, x0, y0, x1, y1, paper);
    for (int turn = 0; turn < 2; turn++) {
        for (int x = x0 - 1; x >= left && x >= x0 - gap; x--) if (has_ink(p, x, y0, x + 1, y1, paper)) x0 = x;
        for (int x = x1; x < right && x < x1 + gap; x++) if (has_ink(p, x, y0, x + 1, y1, paper)) x1 = x + 1;
        for (int y = y0 - 1; y >= top && y >= y0 - gap; y--) if (has_ink(p, x0, y, x1, y + 1, paper)) y0 = y;
        for (int y = y1; y < bottom && y < y1 + gap; y++) if (has_ink(p, x0, y, x1, y + 1, paper)) y1 = y + 1;
    }
    // One more for the faint rim of the letters.
    x0 = MAX(0, x0 - 1); y0 = MAX(0, y0 - 1); x1 = MIN(p->w, x1 + 1); y1 = MIN(p->h, y1 + 1);
    return CGRectMake(x0, y0, x1 - x0, y1 - y0);
}

// Reading

// Vision now and then answers with a Cyrillic or Greek letter that looks the same as a Latin one,
// also when it is told to read English. Among Latin letters or digits those are put right.
static NSString *latin(NSString *s) {
    static NSString *const alike = @"АВЕЅІЇЈКМНОРСТУХаеѕіїјорсухһԁԛԝΑΒΕΖΗΙΚΜΝΟΡΤΥΧοı";
    static NSString *const plain = @"ABESIIJKMHOPCTYXaesiijopcyxhdqwABEZHIKMNOPTYXoi";
    NSMutableString *out = [s mutableCopy];
    BOOL ascii = NO;
    for (NSUInteger i = 0; i < s.length; i++) {
        unichar c = [s characterAtIndex:i];
        ascii |= c < 128 && isalnum(c);
        if (c != 0x131 && (c < 0x370 || c > 0x52F)) continue;
        NSUInteger at = [alike rangeOfString:[s substringWithRange:NSMakeRange(i, 1)] options:NSLiteralSearch].location;
        if (at == NSNotFound) return s;
        [out replaceCharactersInRange:NSMakeRange(i, 1) withString:[plain substringWithRange:NSMakeRange(at, 1)]];
    }
    return ascii ? out : s;
}

// Reads one part of the picture.
static NSArray<OcrLine *> *read_part(CGImageRef img, const Shot *p, CGRect part, bool exact) {
    VNRecognizeTextRequest *req = [VNRecognizeTextRequest new];
    req.recognitionLevel = VNRequestTextRecognitionLevelAccurate;
    req.usesLanguageCorrection = !exact;
    req.automaticallyDetectsLanguage = !exact;
    if (exact) req.recognitionLanguages = @[ @"en-US" ];
    NSMutableArray<OcrLine *> *lines = [NSMutableArray array];
    CGImageRef piece = CGImageCreateWithImageInRect(img, part);
    if (!piece) return lines;
    BOOL done = [[[VNImageRequestHandler alloc] initWithCGImage:piece options:@{}] performRequests:@[ req ] error:nil];
    CGImageRelease(piece);
    CGFloat w = part.size.width, h = part.size.height, right = CGRectGetMaxX(part), bottom = CGRectGetMaxY(part);
    NSCharacterSet *white = NSCharacterSet.whitespaceAndNewlineCharacterSet;
    for (VNRecognizedTextObservation *o in done ? req.results : @[]) {
        VNRecognizedText *best = [o topCandidates:1].firstObject;
        NSString *s = best.string;
        if (s.length == 0) continue;
        OcrLine *line = [OcrLine new];
        line.text = s;
        line.words = [NSMutableArray array];
        line.at = CGRectNull;
        for (NSUInteger i = 0; i < s.length;) {
            NSRange gap = [s rangeOfCharacterFromSet:white options:0 range:NSMakeRange(i, s.length - i)];
            NSUInteger end = gap.length ? gap.location : s.length;
            if (end > i) {
                NSRange range = NSMakeRange(i, end - i);
                // Without a place of its own a word gets that of the line.
                CGRect b = ([best boundingBoxForRange:range error:nil] ?: o).boundingBox;
                if (CGRectIsEmpty(b)) b = o.boundingBox;
                b = CGRectMake(part.origin.x + b.origin.x * w, part.origin.y + (1 - CGRectGetMaxY(b)) * h, b.size.width * w, b.size.height * h);
                OcrWord *word = [OcrWord new];
                word.text = exact ? latin([s substringWithRange:range]) : [s substringWithRange:range];
                word.at = whole_word(p, b);
                CGFloat near = MAX(3, b.size.height / 4);
                word.cut = (part.origin.x > 0 && b.origin.x < part.origin.x + near) || (right < p->w && CGRectGetMaxX(b) > right - near)
                    || (part.origin.y > 0 && b.origin.y < part.origin.y + near) || (bottom < p->h && CGRectGetMaxY(b) > bottom - near);
                word.over = word.at;
                if (!CGRectIsNull(word.at)) {
                    [line.words addObject:word];
                    line.at = CGRectUnion(line.at, word.at);
                }
            }
            i = gap.length ? NSMaxRange(gap) : s.length;
        }
        [lines addObject:line];
    }
    return lines;
}

// How much of a word lies under the words of a line, from 0 to 1.
static double under(OcrWord *word, OcrLine *line, bool also_cut) {
    double area = 0;
    for (OcrWord *k in line.words) {
        CGRect both = CGRectIntersection(word.at, k.at);
        if (!CGRectIsNull(both) && (also_cut || !k.cut)) area += both.size.width * both.size.height;
    }
    return area / (word.at.size.width * word.at.size.height);
}

// Drops the words of `line` that `other` has too, or only those among them that were cut. The word
// that stays covers the one that goes too, so that nothing either look saw is left out.
static bool drop_words(OcrLine *line, OcrLine *other, bool only_cut) {
    NSUInteger had = line.words.count;
    for (NSUInteger i = had; i > 0; i--) {
        OcrWord *w = line.words[i - 1], *best = nil;
        if ((only_cut && !w.cut) || under(w, other, !only_cut) < 0.5) continue;
        CGFloat most = 0;
        for (OcrWord *k in other.words) {
            CGRect both = CGRectIntersection(w.at, k.at);
            if (CGRectIsNull(both) || (only_cut && k.cut) || both.size.width * both.size.height <= most) continue;
            most = both.size.width * both.size.height;
            best = k;
        }
        best.over = CGRectUnion(best.over, w.over);
        [line.words removeObjectAtIndex:i - 1];
    }
    return line.words.count < had;
}

static void put_together(OcrLine *line, OcrLine *more) {
    [line.words addObjectsFromArray:more.words];
    [line.words sortWithOptions:NSSortStable usingComparator:^NSComparisonResult(OcrWord *a, OcrWord *b) {
        return [@(a.at.origin.x) compare:@(b.at.origin.x)];
    }];
    line.at = CGRectUnion(line.at, more.at);
    [more.words removeAllObjects];
}

// Adds what one part shows to what the parts before it did. A word that both have is kept once, from
// the part that shows it whole; a word that only one of them has always stays.
static void add_part(NSMutableArray<OcrLine *> *all, NSArray<OcrLine *> *part) {
    NSUInteger before = all.count;
    for (OcrLine *line in part) {
        for (NSUInteger i = 0; i < before && line.words.count > 0; i++) {
            OcrLine *old = all[i];
            if (!CGRectIntersectsRect(old.at, line.at)) continue;
            bool same = drop_words(old, line, true);
            same |= drop_words(line, old, false);
            if (same) put_together(old, line);
        }
        if (line.words.count > 0) [all addObject:line];
    }
}

typedef enum Between { BETWEEN_SPACE, BETWEEN_NOTHING, BETWEEN_UNDERSCORE } Between;

// What the picture shows between two neighbours on a line. Vision takes some underscores for spaces,
// and can end a line in the middle of a word.
static Between between(const Shot *p, CGRect a, CGRect b) {
    int y0 = (int)MAX(CGRectGetMinY(a), CGRectGetMinY(b)), y1 = (int)MIN(CGRectGetMaxY(a), CGRectGetMaxY(b)), h = y1 - y0;
    int x0 = (int)MAX(CGRectGetMinX(a), MIN(CGRectGetMaxX(a), CGRectGetMinX(b)) - h / 3);
    int x1 = (int)MIN(CGRectGetMaxX(b), MAX(CGRectGetMaxX(a), CGRectGetMinX(b)) + h / 3);
    if (h < 6 || x1 <= x0) return BETWEEN_SPACE;
    int paper[3], blank = 0, bar = 0, most_blank = 0, most_bar = 0, row = y0;
    paper_of(p, x0, y0, x1, y1, paper);
    for (int x = x0; x < x1; x++) {
        int first = -1, last = -1;
        for (int y = y0; y < y1; y++) if (has_ink(p, x, y, x + 1, y + 1, paper)) { last = y; if (first < 0) first = y; }
        bool low = first >= y0 + h * 13 / 20 && last - first < MAX(3, h / 6);
        blank = first < 0 ? blank + 1 : 0;
        bar = low ? bar + 1 : 0;
        most_blank = MAX(most_blank, blank);
        if (bar > most_bar) { most_bar = bar; row = first; }
    }
    if (most_blank >= MAX(3, h / 6)) return BETWEEN_SPACE;
    if (most_bar < h / 4) return BETWEEN_NOTHING;
    // A line that also runs under the word itself underlines it, and the gap is a space.
    int left = (int)a.origin.x, wide = (int)a.size.width;
    for (int y = row; y < y1; y++) {
        int inked = 0;
        for (int x = left; x < left + wide; x++) inked += has_ink(p, x, y, x + 1, y + 1, paper);
        if (inked * 4 > wide * 3) return BETWEEN_SPACE;
    }
    return BETWEEN_UNDERSCORE;
}

// Vision can give one line of text as several. Puts together what follows closely on the same
// height, and the pieces of a word that has no gap in the picture.
static void join_pieces(const Shot *p, NSMutableArray<OcrLine *> *all) {
    for (NSUInteger i = 0; i < all.count; i++) {
        OcrLine *line = all[i];
        for (NSUInteger j = 0; j < all.count && line.words.count > 0; j++) {
            OcrLine *next = all[j];
            if (j == i || next.words.count == 0) continue;
            CGRect a = line.words.lastObject.at, b = next.words.firstObject.at;
            CGFloat low = MIN(a.size.height, b.size.height), high = MAX(a.size.height, b.size.height);
            CGFloat gap = b.origin.x - CGRectGetMaxX(a);
            if (gap > low || gap < -2 * low || high > low * 1.6 || b.origin.x <= a.origin.x || CGRectGetMaxX(b) <= CGRectGetMaxX(a)) continue;
            if (MIN(CGRectGetMaxY(a), CGRectGetMaxY(b)) - MAX(a.origin.y, b.origin.y) < low * 0.7) continue;
            NSString *left = line.words.lastObject.text, *right = next.words.firstObject.text;
            bool parted = gap < 0 && ([left hasSuffix:@"_"] || [right hasPrefix:@"_"]);
            if (parted || between(p, a, b) != BETWEEN_SPACE) {
                // Both pieces can show the underscore they were parted at.
                if ([left hasSuffix:@"_"] && [right hasPrefix:@"_"]) left = [left substringToIndex:left.length - 1];
                line.words.lastObject.text = [left stringByAppendingString:right];
                line.words.lastObject.at = CGRectUnion(a, b);
                line.words.lastObject.over = CGRectUnion(line.words.lastObject.over, next.words.firstObject.over);
                [next.words removeObjectAtIndex:0];
            }
            [line.words addObjectsFromArray:next.words];
            line.at = CGRectUnion(line.at, next.at);
            [next.words removeAllObjects];
            // Its new end may have a neighbour that was passed already.
            j = NSUIntegerMax;
        }
        for (NSUInteger k = 1; k < line.words.count; k++) {
            OcrWord *a = line.words[k - 1], *b = line.words[k];
            if (between(p, a.at, b.at) != BETWEEN_UNDERSCORE) continue;
            a.text = [NSString stringWithFormat:@"%@_%@", a.text, b.text];
            a.at = CGRectUnion(a.at, b.at);
            a.over = CGRectUnion(a.over, b.over);
            [line.words removeObjectAtIndex:k--];
        }
    }
    for (NSUInteger i = all.count; i > 0; i--) if (all[i - 1].words.count == 0) [all removeObjectAtIndex:i - 1];
}

// Vision shrinks what it is given: small text in a large picture becomes unreadable, and in a tall
// scrolling capture it finds nothing at all. In parts of this size it reads best. They overlap by
// more than a line's height, and sideways by more than most long words.
#define PART_W 3000
#define PART_H 1200
#define OVER_X 800
#define OVER_Y 200
#define PARTS_AT_ONCE 2  // more only wait for each other
#define SMALL_TEXT 18    // the height of a word's box, for text of about 12 pixels

static int parts_in(int size, int part, int over) { return size <= part ? 1 : (size - over + part - over - 1) / (part - over); }

static bool small_text(NSArray<OcrLine *> *lines) {
    int small = 0, all = 0;
    for (OcrLine *line in lines) for (OcrWord *word in line.words) {
        all++;
        small += word.at.size.height < SMALL_TEXT;
    }
    return small * 4 > all;
}

// Small text is read again in halves: now and then Vision passes over a whole line of it. What only the
// first look found is kept.
static NSArray<OcrLine *> *read_closely(CGImageRef img, const Shot *p, CGRect part) {
    NSArray<OcrLine *> *first = read_part(img, p, part, true);
    CGFloat half = ceil(part.size.width / 2) + OVER_X / 4;
    if (part.size.width <= 1000 || !small_text(first)) return first;
    NSMutableArray<OcrLine *> *all = [NSMutableArray array];
    for (int right = 0; right < 2; right++) {
        CGFloat x = right ? CGRectGetMaxX(part) - half : part.origin.x;
        add_part(all, read_part(img, p, CGRectMake(x, part.origin.y, half, part.size.height), true));
    }
    add_part(all, first);
    return all;
}

static NSArray<OcrLine *> *read_exact(CGImageRef img, const Shot *p) {
    int across = parts_in(p->w, PART_W, OVER_X), down = parts_in(p->h, PART_H, OVER_Y);
    // Parts of the same width, so that the last isn't a sliver.
    int step = across > 1 ? (p->w - OVER_X + across - 1) / across : p->w;
    NSMutableArray *parts = [NSMutableArray array];
    for (int i = 0; i < across * down; i++) [parts addObject:NSNull.null];
    dispatch_semaphore_t places = dispatch_semaphore_create(PARTS_AT_ONCE);
    dispatch_group_t group = dispatch_group_create();
    for (int i = 0; i < across * down; i++) {
        dispatch_semaphore_wait(places, DISPATCH_TIME_FOREVER);
        dispatch_group_async(group, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            @autoreleasepool {
                CGRect part = CGRectMake(i % across * step, i / across * (PART_H - OVER_Y), step + OVER_X, PART_H);
                NSArray *lines = read_closely(img, p, CGRectIntersection(part, CGRectMake(0, 0, p->w, p->h)));
                @synchronized (parts) { parts[(NSUInteger)i] = lines; }
            }
            dispatch_semaphore_signal(places);
        });
    }
    dispatch_group_wait(group, DISPATCH_TIME_FOREVER);
    NSMutableArray<OcrLine *> *all = [NSMutableArray array];
    for (NSArray<OcrLine *> *part in parts) add_part(all, part);
    join_pieces(p, all);
    return all;
}

static OcrResult *read_picture(NSData *pixels, int w, int h, bool exact) {
    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGDataProviderRef data = CGDataProviderCreateWithCFData((__bridge CFDataRef)pixels);
    CGImageRef img = CGImageCreate((size_t)w, (size_t)h, 8, 32, (size_t)w * 4, srgb,
        (CGBitmapInfo)kCGImageAlphaNoneSkipLast, data, NULL, false, kCGRenderingIntentDefault);
    Shot p = { pixels.bytes, w, h };
    NSArray<OcrLine *> *lines = !img ? @[] : exact ? read_exact(img, &p) : read_part(img, &p, CGRectMake(0, 0, w, h), false);
    CGImageRelease(img);
    CGDataProviderRelease(data);
    CGColorSpaceRelease(srgb);
    NSMutableArray<NSString *> *text = [NSMutableArray array];
    NSMutableString *rows = [NSMutableString string];
    for (OcrLine *line in lines) {
        for (OcrWord *word in line.words) {
            CGRect r = word.over;
            [rows appendFormat:@"%lu %d %d %d %d %@\n", (unsigned long)text.count, (int)r.origin.x, (int)r.origin.y,
                (int)r.size.width, (int)r.size.height, word.text];
        }
        [text addObject:exact ? [[line.words valueForKey:@"text"] componentsJoinedByString:@" "] : line.text];
    }
    OcrResult *result = [OcrResult new];
    result.text = [text componentsJoinedByString:@"\n"];
    result.rows = rows;
    return result;
}

// Handing over. The calls that read a result don't say whose, so the next one waits until the last
// has been read, or for two seconds of a loop that keeps turning when nobody wants it. All of this
// is on the main thread, where the app reads too.

static OcrResult *g_shown;
static NSMutableArray<OcrResult *> *g_waiting;
static bool g_read = true, g_ticking;
static int g_ticks;

static void show_next(void) {
    if (g_waiting.count > 0 && (g_read || g_ticks >= 20)) {
        g_shown = g_waiting.firstObject;
        [g_waiting removeObjectAtIndex:0];
        g_read = false;
        g_ticks = 0;
        kliq_mac_push(KLIQ_EVENT_OCR, g_shown.ticket, kliq_now_ns());
    }
    if (g_waiting.count == 0 || g_ticking) return;
    g_ticking = true;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        g_ticking = false;
        // During a dialog or an open menu the app can't have got to its events yet.
        NSString *mode = CFBridgingRelease(CFRunLoopCopyCurrentMode(CFRunLoopGetMain()));
        if (![mode isEqual:NSModalPanelRunLoopMode] && ![mode isEqual:NSEventTrackingRunLoopMode]) g_ticks++;
        show_next();
    });
}

static size_t copy_shown(NSString *s, uint8_t *out, size_t cap) {
    size_t n = kliq_mac_copy_text(s ?: @"", out, cap);
    if (n <= cap && !g_read) {
        g_read = true;
        dispatch_async(dispatch_get_main_queue(), ^{ show_next(); });
    }
    return n;
}

uint32_t kliq_ocr_start(const uint8_t *rgba, size_t len, uint32_t w, uint32_t h, uint32_t exact) {
    static _Atomic uint32_t tickets;
    if (!rgba || w == 0 || h == 0 || w > INT32_MAX || h > INT32_MAX || len < (size_t)w * h * 4) return 0;
    NSData *pixels = [NSData dataWithBytes:rgba length:(size_t)w * h * 4];
    uint32_t ticket = atomic_fetch_add(&tickets, 1u) + 1u;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        @autoreleasepool {
            OcrResult *result = read_picture(pixels, (int)w, (int)h, exact != 0);
            result.ticket = ticket;
            dispatch_async(dispatch_get_main_queue(), ^{
                if (!g_waiting) g_waiting = [NSMutableArray array];
                [g_waiting addObject:result];
                show_next();
            });
        }
    });
    return ticket;
}

size_t kliq_ocr_text(uint8_t *out, size_t cap) { return copy_shown(g_shown.text, out, cap); }

size_t kliq_ocr_words(uint8_t *out, size_t cap) { return copy_shown(g_shown.rows, out, cap); }
