// What native/mac/ocr_mac.m reads from made-up pictures, and whether each word's box holds all of its ink:
// clang -std=c23 -fobjc-arc -O2 -Wall -Wextra -Inative -Inative/mac tests/ocr_test.m native/mac/ocr_mac.m -framework AppKit -framework Vision -framework Accelerate -o /tmp/ocr && /tmp/ocr
// Add a folder to also write the pictures there, with the boxes drawn in.
#import "kliq_mac.h"
#import <ImageIO/ImageIO.h>
#include <pthread.h>

// Pictures

typedef struct Truth { CGRect ink; int line; bool secret; } Truth;

@interface Scene : NSObject {
@public
    uint8_t *px;
    uint32_t w, h;
    CGContextRef ctx;
    NSMutableArray<NSString *> *words;
    Truth truth[6000];
    int lines;
    bool dark;
}
@property NSString *name;
@end

@implementation Scene
- (void)dealloc { CGContextRelease(ctx); free(px); }
@end

static uint32_t g_seed = 7;
static uint32_t pick(uint32_t n) { g_seed = g_seed * 1664525u + 1013904223u; return (g_seed >> 8) % n; }

static CGContextRef canvas(uint8_t *px, size_t w, size_t h, bool dark) {
    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef c = CGBitmapContextCreate(px, w, h, 8, w * 4, srgb, (CGBitmapInfo)kCGImageAlphaPremultipliedLast);
    CGColorSpaceRelease(srgb);
    CGFloat back = dark ? 0.12 : 1;
    CGContextSetRGBFillColor(c, back, back, back, 1);
    CGContextFillRect(c, CGRectMake(0, 0, w, h));
    return c;
}

static Scene *scene(NSString *name, uint32_t w, uint32_t h, bool dark) {
    Scene *s = [Scene new];
    s.name = name;
    s->w = w; s->h = h; s->dark = dark;
    s->px = calloc((size_t)w * h, 4);
    s->ctx = canvas(s->px, w, h, dark);
    s->words = [NSMutableArray array];
    return s;
}

static CTLineRef shape(Scene *s, NSString *text, NSFont *font) {
    CGFloat ink = s->dark ? 0.9 : 0.1;
    NSColor *color = [NSColor colorWithSRGBRed:ink green:ink blue:ink alpha:1];
    NSDictionary *look = @{ (id)kCTFontAttributeName: font, (id)kCTForegroundColorAttributeName: (id)color.CGColor };
    return CTLineCreateWithAttributedString((CFAttributedStringRef)[[NSAttributedString alloc] initWithString:text attributes:look]);
}

// The pixels a word visibly changes, found by drawing it alone at the same place between pixels.
static CGRect ink_of(Scene *s, CTLineRef line, double x, double base) {
    CGRect b = CTLineGetBoundsWithOptions(line, 0);
    int pad = 12, w = (int)ceil(b.size.width) + 2 * pad, h = (int)ceil(b.size.height) + 2 * pad;
    uint8_t *px = calloc((size_t)w * h, 4);
    CGContextRef c = canvas(px, w, h, s->dark);
    double fx = x - floor(x), drop = pad + ceil(-b.origin.y);
    CGContextSetTextPosition(c, pad + fx, drop);
    CTLineDraw(line, c);
    int x0 = w, y0 = h, x1 = -1, y1 = -1, paper = s->dark ? 31 : 255;
    for (int j = 0; j < h; j++) for (int i = 0; i < w; i++) {
        if (abs(px[((size_t)j * w + i) * 4 + 1] - paper) <= 32) continue;
        x0 = MIN(x0, i); x1 = MAX(x1, i); y0 = MIN(y0, j); y1 = MAX(y1, j);
    }
    CGContextRelease(c);
    free(px);
    // `base` is whole pixels from the top.
    return CGRectMake(floor(x) + x0 - pad, base - (h - drop) + y0, x1 - x0 + 1, y1 - y0 + 1);
}

static double put(Scene *s, double x, double base, NSString *text, NSFont *font, bool secret) {
    for (NSString *word in [text componentsSeparatedByString:@" "]) {
        CTLineRef line = shape(s, word, font);
        CGContextSetTextPosition(s->ctx, x, s->h - base);
        CTLineDraw(line, s->ctx);
        s->truth[s->words.count] = (Truth){ ink_of(s, line, x, base), s->lines, secret };
        [s->words addObject:word];
        x += CTLineGetTypographicBounds(line, NULL, NULL, NULL);
        CFRelease(line);
        CTLineRef gap = shape(s, @" ", font);
        x += CTLineGetTypographicBounds(gap, NULL, NULL, NULL);
        CFRelease(gap);
    }
    return x;
}

static NSString *from(const char *set, int n) {
    NSMutableString *s = [NSMutableString string];
    while (n-- > 0) [s appendFormat:@"%c", set[pick((uint32_t)strlen(set))]];
    return s;
}
#define DIGITS "0123456789"
#define LOWER "abcdefghijklmnopqrstuvwxyz"
#define MIXED "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789"

static NSString *secret(int kind) {
    switch (kind % 8) {
    case 0: return [NSString stringWithFormat:@"%@.%@%@@%@.com", from(LOWER, 5), from(LOWER, 7), from(DIGITS, 2), from(LOWER, 8)];
    case 1: return [NSString stringWithFormat:@"4%@ %@ %@ %@", from(DIGITS, 3), from(DIGITS, 4), from(DIGITS, 4), from(DIGITS, 4)];
    case 2: return [NSString stringWithFormat:@"+46 70 %@ %@ %@", from(DIGITS, 3), from(DIGITS, 2), from(DIGITS, 2)];
    case 3: return [NSString stringWithFormat:@"sk_test_%@", from(MIXED, 24)];
    case 4: return [NSString stringWithFormat:@"(555) %@-%@", from(DIGITS, 3), from(DIGITS, 4)];
    case 5: return [NSString stringWithFormat:@"%@_%@@mail.%@.org", from(LOWER, 6), from(LOWER, 4), from(LOWER, 6)];
    case 6: return [NSString stringWithFormat:@"5%@-%@-%@-%@", from(DIGITS, 3), from(DIGITS, 4), from(DIGITS, 4), from(DIGITS, 4)];
    default: return [NSString stringWithFormat:@"ghp_%@", from(MIXED, 36)];
    }
}

static NSFont *face(NSString *name, double size) {
    return (name.length ? [NSFont fontWithName:name size:size] : nil) ?: [NSFont systemFontOfSize:size];
}

// Rows of "label secret prose" in columns.
static void fill(Scene *s, NSArray<NSString *> *faces, double pt, double scale, int columns, double gap) {
    NSArray *labels = @[ @"Contact:", @"Card number", @"Phone", @"API key", @"Call", @"Billing email", @"Paid with", @"Token" ];
    NSArray *prose = @[ @"The delivery leaves on Friday morning", @"Please check the invoice again", @"Nothing else to do here today", @"Settings are saved for every window" ];
    double step = round(pt * scale * 1.7), left = 24 * scale, wide = (s->w - left) / columns;
    int kind = 0;
    for (double y = 30 * scale; y < s->h - 20 * scale; y += step + (kind % 5 == 0 ? gap * scale : 0)) {
        for (int c = 0; c < columns; c++) {
            NSFont *f = face(faces[(NSUInteger)(kind / 8) % faces.count], pt * scale);
            double x = left + c * wide + pick(10) * 0.1;
            if (kind % 3 == 2 && columns == 1) x = put(s, x, y, prose[pick(4)], f, false);
            x = put(s, x, y, labels[kind % 8], f, false);
            s->lines++;
            NSString *hidden = secret(kind);
            double w = [hidden sizeWithAttributes:@{ NSFontAttributeName: f }].width;
            if (x + w < left + (c + 1) * wide - 12 * scale) x = put(s, x, y, hidden, f, true);
            s->lines++;
            kind++;
        }
    }
}

// Reading

typedef struct Read { int line; CGRect at; } Read;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static KliqEvent g_events[64];
static int g_pushed, g_failed;
#define CHECK(x) do { if (!(x)) { printf("FAIL %d: %s\n", __LINE__, #x); g_failed++; } } while (0)

void kliq_mac_push(uint32_t kind, uint32_t id, uint64_t t_ns) {
    pthread_mutex_lock(&g_mu);
    if (g_pushed < 64) g_events[g_pushed++] = (KliqEvent){ kind, id, t_ns };
    pthread_mutex_unlock(&g_mu);
}
size_t kliq_mac_copy_text(NSString *s, uint8_t *out, size_t cap) {
    NSData *d = [s dataUsingEncoding:NSUTF8StringEncoding allowLossyConversion:YES];
    if (out && d.length > 0 && d.length <= cap) memcpy(out, d.bytes, d.length);
    return d.length;
}
uint64_t kliq_now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

static NSString *copied(size_t (*copy)(uint8_t *, size_t)) {
    uint8_t probe;
    size_t n = copy(&probe, 1);
    NSMutableData *d = [NSMutableData dataWithLength:n];
    CHECK(copy(d.mutableBytes, n) == n);
    return [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding];
}

static uint32_t wait_event(double seconds) {
    double end = CFAbsoluteTimeGetCurrent() + seconds;
    while (g_pushed == 0 && CFAbsoluteTimeGetCurrent() < end) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, true);
    if (g_pushed == 0) return 0;
    pthread_mutex_lock(&g_mu);
    uint32_t id = g_events[0].id;
    memmove(g_events, g_events + 1, sizeof *g_events * (size_t)--g_pushed);
    pthread_mutex_unlock(&g_mu);
    return id;
}

static Read g_read[20000];

static NSArray<NSString *> *parse(NSString *rows, uint32_t w, uint32_t h) {
    NSMutableArray *out = [NSMutableArray array];
    int last = 0;
    for (NSString *row in [rows componentsSeparatedByString:@"\n"]) {
        if (row.length == 0) continue;
        NSArray<NSString *> *p = [row componentsSeparatedByString:@" "];
        CHECK(p.count == 6 && [p[5] rangeOfCharacterFromSet:NSCharacterSet.whitespaceAndNewlineCharacterSet].length == 0);
        CGRect at = CGRectMake(p[1].intValue, p[2].intValue, p[3].intValue, p[4].intValue);
        CHECK(at.size.width > 0 && at.size.height > 0 && CGRectContainsRect(CGRectMake(0, 0, w, h), at));
        CHECK(p[0].intValue == last || p[0].intValue == last + 1);
        last = p[0].intValue;
        g_read[out.count] = (Read){ last, at };
        [out addObject:p[5]];
    }
    return out;
}

static void write_picture(Scene *s, NSUInteger found, NSString *dir) {
    CGContextSetRGBStrokeColor(s->ctx, 1, 0.2, 0.1, 1);
    for (NSUInteger i = 0; i < found; i++) {
        CGRect r = g_read[i].at;
        CGContextStrokeRect(s->ctx, CGRectMake(r.origin.x + 0.5, s->h - r.origin.y - r.size.height + 0.5, r.size.width - 1, r.size.height - 1));
    }
    CGImageRef img = CGBitmapContextCreateImage(s->ctx);
    NSURL *url = [NSURL fileURLWithPath:[dir stringByAppendingPathComponent:[s.name stringByAppendingString:@".png"]]];
    CGImageDestinationRef d = CGImageDestinationCreateWithURL((__bridge CFURLRef)url, CFSTR("public.png"), 1, NULL);
    CGImageDestinationAddImage(d, img, NULL);
    CGImageDestinationFinalize(d);
    CFRelease(d);
    CGImageRelease(img);
}

typedef struct Score { int words, read, held, secrets, found, near, covered, open; double worst, spare; } Score;

// How far `ink` sticks out of `box`, in pixels.
static double outside(CGRect ink, CGRect box) {
    return MAX(MAX(box.origin.x - ink.origin.x, box.origin.y - ink.origin.y),
               MAX(CGRectGetMaxX(ink) - CGRectGetMaxX(box), CGRectGetMaxY(ink) - CGRectGetMaxY(box)));
}

// The fewest letters to change, add or remove so that `got` contains `want`.
static int wrong_letters(NSString *want, NSString *got) {
    int n = (int)want.length, m = (int)got.length, best = n;
    int *row = calloc((size_t)n + 1, sizeof(int));
    for (int i = 0; i <= n; i++) row[i] = i;
    for (int j = 1; j <= m; j++) {
        int corner = row[0];
        for (int i = 1; i <= n; i++) {
            int same = corner + ([want characterAtIndex:(NSUInteger)i - 1] != [got characterAtIndex:(NSUInteger)j - 1]);
            corner = row[i];
            row[i] = MIN(same, MIN(row[i], row[i - 1]) + 1);
        }
        best = MIN(best, row[n]);
    }
    free(row);
    return best;
}

static Score judge(Scene *s, NSArray<NSString *> *read) {
    Score k = { .worst = -99 };
    int *hit = calloc(s->words.count, sizeof(int));
    double spare = 0;
    for (NSUInteger t = 0; t < s->words.count; t++) {
        CGRect ink = s->truth[t].ink;
        hit[t] = -1;
        for (NSUInteger r = 0; r < read.count; r++) {
            CGRect both = CGRectIntersection(ink, g_read[r].at);
            if (CGRectIsNull(both) || both.size.width * both.size.height < 0.4 * ink.size.width * ink.size.height) continue;
            if ([read[r] isEqual:s->words[t]]) { hit[t] = (int)r; break; }
        }
        k.words++;
        if (hit[t] < 0) continue;
        k.read++;
        CGRect box = g_read[hit[t]].at;
        double out = outside(ink, box);
        k.held += out <= 0;
        k.worst = MAX(k.worst, out);
        spare += (box.size.width * box.size.height) / (ink.size.width * ink.size.height);
    }
    k.spare = k.read ? spare / k.read : 0;
    // A secret is found when a run of read words on one line spells it, wherever it was split, and
    // near when an eighth of its letters or fewer are wrong, as with O for 0.
    for (NSUInteger t = 0; t < s->words.count;) {
        NSUInteger end = t;
        while (end < s->words.count && s->truth[end].line == s->truth[t].line) end++;
        if (s->truth[t].secret) {
            NSString *want = [[s->words subarrayWithRange:NSMakeRange(t, end - t)] componentsJoinedByString:@""];
            CGRect ink = s->truth[t].ink;
            for (NSUInteger i = t; i < end; i++) ink = CGRectUnion(ink, s->truth[i].ink);
            int best = 99;
            bool covered = false;
            for (NSUInteger r = 0; r < read.count && best > 0; r++) {
                if (!CGRectIntersectsRect(ink, g_read[r].at)) continue;
                NSMutableString *got = [NSMutableString string];
                CGRect box = CGRectNull;
                for (NSUInteger q = r; q < read.count && g_read[q].line == g_read[r].line && got.length < want.length; q++) {
                    [got appendString:read[q]];
                    box = CGRectUnion(box, g_read[q].at);
                    int wrong = wrong_letters(want, got);
                    if (wrong < best) { best = wrong; covered = outside(ink, box) <= 0; }
                }
            }
            k.secrets++;
            k.found += best == 0;
            bool near = best <= (int)want.length / 8;
            k.near += near;
            k.covered += near && covered;
            // Open: ink of it lies under no word at all, however it was read.
            double under = 0, area = 0;
            for (NSUInteger i = t; i < end; i++) {
                CGRect one = s->truth[i].ink;
                area += one.size.width * one.size.height;
                for (NSUInteger r = 0; r < read.count; r++) {
                    CGRect both = CGRectIntersection(one, g_read[r].at);
                    if (!CGRectIsNull(both)) under += both.size.width * both.size.height;
                }
            }
            k.open += under < area * 0.98;
        }
        t = end;
    }
    free(hit);
    return k;
}

static NSArray<NSString *> *read_scene(Scene *s, bool exact, double *seconds) {
    double from_s = CFAbsoluteTimeGetCurrent();
    uint32_t ticket = kliq_ocr_start(s->px, (size_t)s->w * s->h * 4, s->w, s->h, exact);
    CHECK(ticket != 0 && wait_event(60) == ticket);
    *seconds = CFAbsoluteTimeGetCurrent() - from_s;
    NSString *text = copied(kliq_ocr_text);
    NSArray<NSString *> *read = parse(copied(kliq_ocr_words), s->w, s->h);
    // The words are the text's, line for line.
    NSArray<NSString *> *lines = [text componentsSeparatedByString:@"\n"];
    CHECK(read.count == 0 || g_read[read.count - 1].line == (int)lines.count - 1);
    NSMutableString *all = [NSMutableString string];
    for (NSUInteger i = 0; i < read.count; i++) {
        if (i > 0) [all appendString:g_read[i].line == g_read[i - 1].line ? @" " : @"\n"];
        [all appendString:read[i]];
    }
    CHECK([all isEqual:text]);
    return read;
}

static Score try_scene(Scene *s, bool exact, NSString *dir) {
    double seconds;
    NSArray<NSString *> *read = read_scene(s, exact, &seconds);
    Score k = judge(s, read);
    printf("%-9s %-5s words %5d  read %5.1f%%  whole %5.1f%% (%+.0f px, box %.2f of ink)  secrets %4d  exact %5.1f%%  near %5.1f%%  covered %5.1f%%  open %d  %.2f s\n",
        s.name.UTF8String, exact ? "exact" : "text", k.words, 100.0 * k.read / k.words, 100.0 * k.held / MAX(1, k.read), k.worst, k.spare,
        k.secrets, 100.0 * k.found / MAX(1, k.secrets), 100.0 * k.near / MAX(1, k.secrets), 100.0 * k.covered / MAX(1, k.secrets), k.open, seconds);
    if (dir && exact) write_picture(s, read.count, dir);
    return k;
}

// Links are underlined, buttons and code stand on colours, and other scripts stand beside addresses.
static void words_in_their_surroundings(NSString *dir) {
    Scene *s = scene(@"around", 1600, 900, false);
    NSFont *f = face(@"", 28);
    NSArray<NSString *> *lines = @[ @"Write to jane.roe@example.com or call +46 70 123 45 67", @"4111 1111 1111 1111 expires in March",
        @"\u30e1\u30fc\u30eb\u306f kenji.sato@example.jp \u307e\u3067", @"\u041f\u043e\u0447\u0442\u0430: olga.petrova@example.org", @"password: hunter_two_99" ];
    double y = 60;
    for (NSUInteger i = 0; i < lines.count * 2; i++, y += 80) {
        bool plain = i < lines.count;
        CGContextSetRGBFillColor(s->ctx, plain ? 1 : 0.1, plain ? 1 : 0.35, plain ? 1 : 0.85, 1);
        if (!plain) CGContextFillRect(s->ctx, CGRectMake(20, s->h - y - 22, 1100, 62));
        s->dark = !plain;
        double end = put(s, 40, y, lines[i % lines.count], f, true);
        s->lines++;
        CGContextSetRGBFillColor(s->ctx, plain ? 0.1 : 0.9, plain ? 0.1 : 0.9, plain ? 0.1 : 0.9, 1);
        if (plain) CGContextFillRect(s->ctx, CGRectMake(40, s->h - y - 7, end - 50, 2));
    }
    s->dark = false;
    double t;
    NSArray<NSString *> *read = read_scene(s, true, &t);
    Score k = judge(s, read);
    printf("around    exact words %5d  read %5.1f%%  whole %5.1f%%\n", k.words, 100.0 * k.read / k.words, 100.0 * k.held / MAX(1, k.read));
    CHECK(k.held == k.read);
    for (NSString *want in @[ @"jane.roe@example.com", @"4111", @"kenji.sato@example.jp", @"olga.petrova@example.org", @"hunter_two_99", @"123" ]) {
        int times = 0;
        for (NSString *word in read) times += [word isEqual:want];
        if (times < 2) printf("  %s read %d times\n", want.UTF8String, times);
        CHECK(times >= 2);
    }
    if (dir || g_failed) for (NSUInteger i = 0; i < read.count; i++) printf("%d:%s ", g_read[i].line, read[i].UTF8String);
    if (dir) { puts(""); write_picture(s, read.count, dir); }
}

static Scene *note(NSString *text) {
    Scene *s = scene(text, 700, 120, false);
    put(s, 20, 60, text, face(@"", 30), false);
    return s;
}

// Requests that overlap each come with their own text and words, also when the first is the slowest
// and when nobody reads one of them.
static void results_do_not_mix(void) {
    Scene *big = scene(@"big", 1600, 6000, false);
    fill(big, @[ @"" ], 14, 2, 1, 20);
    NSArray<Scene *> *notes = @[ note(@"first one"), note(@"second two"), note(@"third three") ];
    uint32_t slow = kliq_ocr_start(big->px, (size_t)big->w * big->h * 4, big->w, big->h, 1), ids[3];
    for (int i = 0; i < 3; i++) {
        Scene *s = notes[(NSUInteger)i];
        ids[i] = kliq_ocr_start(s->px, (size_t)s->w * s->h * 4, s->w, s->h, (uint32_t)i & 1);
    }
    int seen = 0, ignored = 0;
    for (int i = 0; i < 4; i++) {
        uint32_t id = wait_event(20);
        CHECK(id != 0);
        // Time for another result to get in the way.
        for (int turn = 0; turn < 30; turn++) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, true);
        if (id == ids[1]) { ignored++; continue; }
        NSString *text = copied(kliq_ocr_text), *rows = copied(kliq_ocr_words);
        if (id == slow) {
            CHECK(text.length > 1000 && rows.length > text.length);
            seen++;
        }
        for (int k = 0; k < 3; k++) if (id == ids[k]) {
            NSString *want = notes[(NSUInteger)k].name;
            CHECK([text isEqual:want]);
            for (NSString *word in [want componentsSeparatedByString:@" "]) CHECK([rows containsString:word]);
            seen++;
        }
    }
    CHECK(seen == 3 && ignored == 1);
}

static void odd_pictures_are_fine(void) {
    uint8_t dot[4] = { 0 };
    double t;
    CHECK(kliq_ocr_start(dot, 4, 0, 1, 1) == 0 && kliq_ocr_start(dot, 3, 1, 1, 1) == 0 && kliq_ocr_start(NULL, 0, 1, 1, 1) == 0);
    for (int i = 0; i < 2; i++) {
        uint32_t id = kliq_ocr_start(dot, 4, 1, 1, (uint32_t)i);
        CHECK(id != 0 && wait_event(20) == id && copied(kliq_ocr_words).length == 0 && copied(kliq_ocr_text).length == 0);
    }
    for (uint32_t h = 1199; h < 1203; h++) CHECK(read_scene(scene(@"blank", 40, h, true), true, &t).count == 0);
}

#ifndef OCR_TEST_PARTS
int main(int argc, char **argv) {
    @autoreleasepool {
        NSString *dir = argc > 1 ? @(argv[1]) : nil;
        NSArray *faces = @[ @"", @"Helvetica", @"Menlo", @"Times New Roman", @"Courier New", @"Georgia", @"Verdana", @"Arial" ];
        struct { NSString *name; uint32_t w, h; bool dark; double pt, scale; int columns; } looks[] = {
            { @"1x-11", 1440, 900, false, 11, 1, 2 },       { @"1x-13dark", 1440, 900, true, 13, 1, 2 },
            { @"2x-10", 2880, 1800, false, 10, 2, 2 },      { @"2x-13", 2880, 1800, false, 13, 2, 2 },
            { @"2x-13dark", 2880, 1800, true, 13, 2, 2 },   { @"2x-24", 2880, 1800, false, 24, 2, 1 },
            { @"2x-12col3", 2880, 1800, false, 12, 2, 3 },  { @"5k-12col4", 5120, 2880, false, 12, 2, 4 },
            { @"4k1x-12", 3840, 2160, false, 12, 1, 4 },
            { @"tall-13", 1600, 20000, false, 13, 2, 1 },   { @"tall-1x", 1600, 20000, true, 12, 1, 2 },
        };
        for (size_t i = 0; i < sizeof looks / sizeof *looks; i++) {
            @autoreleasepool {
                Scene *s = scene(looks[i].name, looks[i].w, looks[i].h, looks[i].dark);
                fill(s, faces, looks[i].pt, looks[i].scale, looks[i].columns, 20);
                if (looks[i].h < 10000) try_scene(s, false, nil);
                Score k = try_scene(s, true, dir);
                CHECK(k.near * 100 >= k.secrets * 97 && k.covered == k.near && k.held == k.read && k.open * 200 <= k.secrets);
            }
        }
        words_in_their_surroundings(dir);
        odd_pictures_are_fine();
        results_do_not_mix();
        puts(g_failed ? "ocr: failed" : "ocr: passed");
    }
    return g_failed != 0;
}
#endif
