// The GIFs of native/gif.c, read back: cc -std=c23 -Wall -Wextra -Inative tests/gif_test.c native/gif.c -lm -o /tmp/gif && /tmp/gif
#include "gif.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

static int g_failed;
#define CHECK(x) do { if (!(x)) { printf("FAIL %d: %s\n", __LINE__, #x); g_failed++; } } while (0)

// --- A small, strict reader ---

typedef struct {
    uint8_t *data;
    size_t len, at;
    uint32_t w, h;
    uint8_t *rgba;        // what the viewer sees
    uint8_t shared[768];
    int shared_places;
    bool loops, ended;
    const char *wrong;    // NULL while the file is right
    uint32_t delay;       // of the last picture
    uint32_t px, py, pw, ph;
    uint64_t total;       // hundredths of a second
    int pictures;
} Reader;

static int byte(Reader *r) {
    if (r->at < r->len) return r->data[r->at++];
    r->wrong = "cut off";
    return 0;
}

static uint32_t two(Reader *r) {
    uint32_t low = (uint32_t)byte(r);
    return low | (uint32_t)byte(r) << 8;
}

static void take_table(Reader *r, uint8_t *out, int places) {
    for (int i = 0; i < places * 3; i++) out[i] = (uint8_t)byte(r);
}

// Unpacks one picture. Every code must be allowed at its place, and the pixels must fit exactly.
static void unpack(Reader *r, uint8_t *out, size_t need) {
    static uint16_t prefix[4096];
    static uint8_t last[4096], stack[4097];
    int least = byte(r), size = least + 1;
    if (least < 2 || least > 8) { r->wrong = "code size"; return; }
    uint32_t clear = 1u << least, next = clear + 2, before = UINT32_MAX, bits = 0;
    int have = 0, block = 0;
    size_t n = 0;
    uint8_t first = 0;
    bool started = false;
    while (!r->wrong) {
        while (have < size && !r->wrong) {
            if (block == 0 && (block = byte(r)) == 0) { r->wrong = "no end code"; return; }
            bits |= (uint32_t)byte(r) << have;
            have += 8;
            block--;
        }
        uint32_t code = bits & ((1u << size) - 1);
        bits >>= size;
        have -= size;
        if (!started && code != clear) { r->wrong = "no clear code first"; return; }
        started = true;
        if (code == clear + 1) break;
        if (code == clear) {
            size = least + 1;
            next = clear + 2;
            before = UINT32_MAX;
            continue;
        }
        if (code > next || (code == next && before == UINT32_MAX) || (code >= clear && code < clear + 2)) { r->wrong = "bad code"; return; }
        int depth = 0;
        uint32_t c = code;
        if (code == next) {
            stack[depth++] = first;
            c = before;
        }
        while (c >= clear) {
            stack[depth++] = last[c];
            c = prefix[c];
        }
        stack[depth++] = first = (uint8_t)c;
        if (n + (size_t)depth > need) { r->wrong = "too many pixels"; return; }
        while (depth > 0) out[n++] = stack[--depth];
        if (before != UINT32_MAX && next < 4096) {
            prefix[next] = (uint16_t)before;
            last[next] = first;
            next++;
            if (next == 1u << size && size < 12) size++;
        }
        before = code;
    }
    if (r->wrong) return;
    if (block != 0 || byte(r) != 0) r->wrong = "bytes after the end code";
    else if (n != need) r->wrong = "too few pixels";
}

static void draw(Reader *r, int clear) {
    r->px = two(r);
    r->py = two(r);
    r->pw = two(r);
    r->ph = two(r);
    int flags = byte(r), places = r->shared_places;
    uint8_t own[768];
    const uint8_t *table = r->shared;
    if (r->pw == 0 || r->ph == 0 || r->px + r->pw > r->w || r->py + r->ph > r->h) { r->wrong = "place"; return; }
    if (flags & 0x40) { r->wrong = "interlaced"; return; }
    if (flags & 0x80) {
        places = 2 << (flags & 7);
        take_table(r, own, places);
        table = own;
    }
    size_t all = (size_t)r->pw * r->ph;
    uint8_t *index = malloc(all);
    unpack(r, index, all);
    for (size_t i = 0; i < all && !r->wrong; i++) {
        if (index[i] == clear) {
            if (r->pictures == 0) r->wrong = "a hole in the first picture";
            continue;
        }
        if (index[i] >= places) { r->wrong = "colour"; break; }
        uint8_t *p = r->rgba + ((r->py + i / r->pw) * r->w + r->px + i % r->pw) * 4;
        memcpy(p, table + index[i] * 3, 3);
        p[3] = 255;
    }
    free(index);
}

static Reader read_start(FILE *f) {
    Reader r = {};
    fseek(f, 0, SEEK_END);
    r.len = (size_t)ftell(f);
    rewind(f);
    r.data = malloc(r.len + 1);
    if (fread(r.data, 1, r.len, f) != r.len) r.wrong = "read";
    if (r.len < 13 || memcmp(r.data, "GIF89a", 6) != 0) { r.wrong = "not a GIF"; return r; }
    r.at = 6;
    r.w = two(&r);
    r.h = two(&r);
    int flags = byte(&r);
    r.at += 2;
    if (flags & 0x80) take_table(&r, r.shared, r.shared_places = 2 << (flags & 7));
    r.rgba = calloc((size_t)r.w * r.h, 4);
    return r;
}

// Goes to the next picture. False after the last one or when something is wrong.
static bool read_next(Reader *r) {
    int clear = -1;
    while (!r->wrong) {
        int kind = byte(r);
        if (kind == 0x3B) {
            r->ended = true;
            if (r->at != r->len) r->wrong = "bytes after the end";
            return false;
        }
        if (kind == 0x2C) {
            draw(r, clear);
            r->pictures++;
            r->total += r->delay;
            return !r->wrong;
        }
        if (kind != 0x21) { r->wrong = "unknown block"; return false; }
        int label = byte(r), size = byte(r);
        if (label == 0xF9) {
            int flags = byte(r);
            r->delay = two(r);
            int place = byte(r);
            clear = flags & 1 ? place : -1;
            if (size != 4 || (flags >> 2 & 7) != 1 || byte(r) != 0) r->wrong = "control";
            if (r->delay < 2) r->wrong = "too short";
        } else if (label == 0xFF) {
            if (r->at + 16 > r->len || memcmp(r->data + r->at, "NETSCAPE2.0\3\1\0\0\0", 16) != 0) { r->wrong = "extension"; return false; }
            r->at += 16;
            r->loops = r->pictures == 0;
        } else r->wrong = "unknown extension";
    }
    return false;
}

static void read_end(Reader *r) {
    free(r->data);
    free(r->rgba);
}

// Reads all, and checks the length (the last picture may need 2 hundredths more), `pictures` when not negative, and that the file is right.
static void check_all(FILE *f, uint64_t total, int pictures, int line) {
    Reader r = read_start(f);
    while (read_next(&r)) {}
    if (r.wrong || !r.ended || !r.loops || r.total < total || r.total > total + 2 || (pictures >= 0 && r.pictures != pictures)) {
        printf("FAIL %d: %s, %d pictures, %d hundredths\n", line, r.wrong ? r.wrong : "wrong count", r.pictures, (int)r.total);
        g_failed++;
    }
    read_end(&r);
}

// --- Pictures ---

static uint32_t g_seed = 1;
static uint32_t dice(uint32_t n) {
    g_seed = g_seed * 1664525u + 1013904223u;
    return (g_seed >> 8) % n;
}

static uint8_t *blank(uint32_t w, uint32_t h, uint8_t value) {
    uint8_t *p = malloc((size_t)w * h * 4);
    memset(p, value, (size_t)w * h * 4);
    return p;
}

static void box(uint8_t *p, uint32_t w, uint32_t h, int x, int y, int bw, int bh, uint32_t rgb) {
    for (int j = y < 0 ? 0 : y; j < y + bh && j < (int)h; j++) {
        for (int i = x < 0 ? 0 : x; i < x + bw && i < (int)w; i++) {
            uint8_t *q = p + ((size_t)j * w + (size_t)i) * 4;
            q[0] = (uint8_t)(rgb >> 16);
            q[1] = (uint8_t)(rgb >> 8);
            q[2] = (uint8_t)rgb;
            q[3] = (uint8_t)dice(256);   // must not matter
        }
    }
}

static int furthest(const uint8_t *a, const uint8_t *b, size_t pixels) {
    int most = 0;
    for (size_t i = 0; i < pixels * 4; i++) if (i % 4 != 3 && abs(a[i] - b[i]) > most) most = abs(a[i] - b[i]);
    return most;
}

static double average(const uint8_t *a, const uint8_t *b, size_t pixels) {
    double sum = 0;
    for (size_t i = 0; i < pixels * 4; i++) if (i % 4 != 3) sum += (a[i] - b[i]) * (a[i] - b[i]);
    return sqrt(sum / (double)(pixels * 3));
}

// --- The checks ---

static void few_colours_come_back_exactly(void) {
    static const uint32_t sizes[][2] = { { 1, 1 }, { 1, 9 }, { 7, 1 }, { 2, 2 }, { 8, 8 }, { 9, 17 }, { 200, 133 }, { 641, 5 } };
    static const int counts[] = { 1, 2, 3, 4, 5, 16, 17, 100, 254, 255 };
    for (size_t s = 0; s < sizeof sizes / sizeof *sizes; s++) {
        for (size_t c = 0; c < sizeof counts / sizeof *counts; c++) {
            uint32_t w = sizes[s][0], h = sizes[s][1];
            FILE *f = tmpfile();
            KliqGif *g = kliq_gif_open(f, w, h);
            uint8_t *kept[3];
            for (int k = 0; k < 3; k++) {
                kept[k] = blank(w, h, 0);
                // Colours far enough apart that no change is taken for noise.
                for (size_t i = 0; i < (size_t)w * h; i++) {
                    uint32_t v = dice((uint32_t)counts[c]) + (uint32_t)k * 3;
                    kept[k][i * 4] = (uint8_t)(v % 7 * 40);
                    kept[k][i * 4 + 1] = (uint8_t)(v / 7 % 7 * 40);
                    kept[k][i * 4 + 2] = (uint8_t)(v / 49 * 40);
                }
                CHECK(kliq_gif_add(g, kept[k], (uint64_t)k * 50));
            }
            CHECK(kliq_gif_close(g, 150));
            Reader r = read_start(f);
            CHECK(r.w == w && r.h == h);
            int seen = 0;
            while (read_next(&r)) {
                while (seen < (int)(r.total - r.delay) / 5) seen++;   // one without a change isn't there
                for (; seen < (int)r.total / 5; seen++) CHECK(furthest(r.rgba, kept[seen], (size_t)w * h) == 0);
            }
            CHECK(!r.wrong && r.ended && r.total == 15);
            for (int k = 0; k < 3; k++) free(kept[k]);
            read_end(&r);
            fclose(f);
        }
    }
}

static void many_colours_stay_close(void) {
    enum { W = 320, H = 200 };
    uint8_t *p = blank(W, H, 0);
    FILE *f = tmpfile();
    KliqGif *g = kliq_gif_open(f, W, H);
    for (int i = 0; i < W * H; i++) {
        int x = i % W, y = i / W;
        p[i * 4] = (uint8_t)(x * 255 / W);
        p[i * 4 + 1] = (uint8_t)(y * 255 / H);
        p[i * 4 + 2] = (uint8_t)(255 - (x + y) / 3);
    }
    box(p, W, H, 20, 20, 100, 50, 0x1E1E1E);
    box(p, W, H, 30, 30, 20, 10, 0x1C1C20);
    CHECK(kliq_gif_add(g, p, 0) && kliq_gif_close(g, 100));
    Reader r = read_start(f);
    CHECK(read_next(&r));
    CHECK(average(r.rgba, p, W * H) < 9);
    CHECK(furthest(r.rgba, p, W * H) < 48);
    // Flat areas are kept as they are.
    CHECK(memcmp(r.rgba + (25 * W + 25) * 4, "\x1E\x1E\x1E", 3) == 0);
    CHECK(memcmp(r.rgba + (35 * W + 35) * 4, "\x1C\x1C\x20", 3) == 0);
    CHECK(!read_next(&r) && r.ended);
    read_end(&r);
    free(p);
    fclose(f);
}

// Boxes that move, appear and go away over a gradient, with noise as a video has it, for long enough
// that anything left behind would add up.
static void nothing_is_left_behind(void) {
    enum { W = 240, H = 160, N = 400 };
    uint8_t *kept[N];
    FILE *f = tmpfile();
    KliqGif *g = kliq_gif_open(f, W, H);
    for (int k = 0; k < N; k++) {
        uint8_t *p = kept[k] = blank(W, H, 250);
        for (int i = 0; i < W * H; i++) if (i / W > 100) p[i * 4] = (uint8_t)(100 + i % W / 2);
        box(p, W, H, k % 300 - 30, 20 + k % 50, 30, 20, 0x3070E0);
        if (k / 20 % 2) box(p, W, H, 180, 110, 40, 30, 0x202020);
        box(p, W, H, 5, 140, k % 100, 4, 0x30C050);
        // Slowly darker, by less than anything that counts as a change at once.
        box(p, W, H, 100, 5, 30, 10, 0x010101u * (uint32_t)(250 - k / 4));
        for (int i = 0; i < W * H * 4; i++) if (i % 4 != 3) {
            int v = p[i] + (int)dice(3) - 1;
            p[i] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
        }
        CHECK(kliq_gif_add(g, p, (uint64_t)k * 1000 / 15));
    }
    CHECK(kliq_gif_close(g, N * 1000 / 15));
    long size = ftell(f);
    Reader r = read_start(f);
    int k = 0, most = 0;
    while (read_next(&r)) {
        for (; k < N && (uint64_t)(k * 1000 / 15 + 5) / 10 < r.total; k++) {
            int far = furthest(r.rgba, kept[k], W * H);
            most = far > most ? far : most;
        }
    }
    CHECK(!r.wrong && k == N && r.total == (N * 1000 / 15 + 5) / 10);
    CHECK(most <= 24);
    CHECK(size < 1500 * N);
    printf("  a moving scene with noise: furthest %d, %ld bytes a picture\n", most, size / N);
    for (k = 0; k < N; k++) free(kept[k]);
    read_end(&r);
    fclose(f);
}

static void only_the_change_is_written(void) {
    enum { W = 300, H = 200 };
    uint8_t *p = blank(W, H, 255);
    FILE *f = tmpfile();
    KliqGif *g = kliq_gif_open(f, W, H);
    CHECK(kliq_gif_add(g, p, 0) && kliq_gif_add(g, p, 100) && kliq_gif_add(g, p, 200));
    box(p, W, H, 50, 60, 10, 12, 0xFF0000);
    CHECK(kliq_gif_add(g, p, 300) && kliq_gif_add(g, p, 400));
    CHECK(kliq_gif_close(g, 1000));
    Reader r = read_start(f);
    CHECK(read_next(&r) && r.delay == 30 && r.pw == W && r.ph == H);
    CHECK(read_next(&r) && r.delay == 70 && r.px == 50 && r.py == 60 && r.pw == 10 && r.ph == 12);
    CHECK(furthest(r.rgba, p, W * H) == 0);
    CHECK(!read_next(&r) && r.ended);
    read_end(&r);
    free(p);
    fclose(f);
}

// Adds pictures that all differ, at `times`, and checks the length of the result.
static void times(const uint64_t *ms, int n, uint64_t end, uint64_t total, int pictures, int line) {
    uint8_t p[4 * 4 * 4] = {};
    FILE *f = tmpfile();
    KliqGif *g = kliq_gif_open(f, 4, 4);
    for (int i = 0; i < n; i++) {
        memset(p, i % 2 ? 200 : 40, sizeof p);
        p[0] = (uint8_t)(i * 37);
        CHECK(kliq_gif_add(g, p, ms[i]));
    }
    CHECK(kliq_gif_close(g, end));
    check_all(f, total, pictures, line);
    fclose(f);
}

static void times_stay_right(void) {
    uint64_t ms[2000];
    for (int i = 0; i < 2000; i++) ms[i] = (uint64_t)i * 1000 / 15;
    times(ms, 2000, 133333, 13333, 2000, __LINE__);
    for (int i = 0; i < 2000; i++) ms[i] = (uint64_t)i * 1000 / 60;
    times(ms, 2000, 33333, 3333, -1, __LINE__);
    for (int i = 0; i < 2000; i++) ms[i] = (uint64_t)i;
    times(ms, 2000, 2000, 200, 101, __LINE__);
    times((uint64_t[]){ 0 }, 1, 0, 2, 1, __LINE__);
    times((uint64_t[]){ 70 }, 1, 1000, 100, 1, __LINE__);               // shows from the start
    times((uint64_t[]){ 0, 100 }, 2, 100, 10, 2, __LINE__);             // the last one still shows
    times((uint64_t[]){ 0, 100, 100, 50, 0 }, 5, 0, 12, 2, __LINE__);   // not going up
    times((uint64_t[]){ 0, 1000 }, 2, 2000000, 200000, 5, __LINE__);    // longer than one picture can last
    times((uint64_t[]){ 0 }, 1, 655360, 65536, 2, __LINE__);
    times((uint64_t[]){ 0, UINT64_MAX }, 2, UINT64_MAX, 429496730, -1, __LINE__);
}

static void odd_calls_are_refused(void) {
    FILE *f = tmpfile();
    CHECK(!kliq_gif_open(NULL, 5, 5));
    CHECK(!kliq_gif_open(f, 0, 5) && !kliq_gif_open(f, 5, 0));
    CHECK(!kliq_gif_open(f, 65536, 5) && !kliq_gif_open(f, 5, 65536));
    CHECK(!kliq_gif_add(NULL, (uint8_t[4]){}, 0));
    CHECK(!kliq_gif_close(NULL, 0));
    KliqGif *g = kliq_gif_open(f, 1, 1);
    CHECK(!kliq_gif_add(g, NULL, 0));
    CHECK(!kliq_gif_close(g, 100));   // a GIF without a picture is none
    fclose(f);
}

static void long_sides_work(void) {
    static const uint32_t sizes[][2] = { { 65535, 1 }, { 1, 65535 }, { 65535, 40 } };
    for (int s = 0; s < 3; s++) {
        uint32_t w = sizes[s][0], h = sizes[s][1];
        uint8_t *p = blank(w, h, 90), *q = blank(w, h, 90);
        for (size_t i = 0; i < (size_t)w * h; i++) p[i * 4] = q[i * 4] = (uint8_t)(i / 300 % 200);
        box(q, w, h, (int)w - 1, (int)h - 1, 1, 1, 0xFFFFFF);
        FILE *f = tmpfile();
        KliqGif *g = kliq_gif_open(f, w, h);
        CHECK(kliq_gif_add(g, p, 0) && kliq_gif_add(g, q, 100) && kliq_gif_close(g, 200));
        Reader r = read_start(f);
        CHECK(read_next(&r) && furthest(r.rgba, p, (size_t)w * h) == 0);
        CHECK(read_next(&r) && furthest(r.rgba, q, (size_t)w * h) == 0 && r.pw == 1 && r.ph == 1);
        CHECK(!read_next(&r) && r.ended);
        read_end(&r);
        free(p);
        free(q);
        fclose(f);
    }
}

// In very large pictures only some rows are looked at to choose the colours.
static void a_change_in_one_row_is_seen(void) {
    enum { W = 65535, H = 200 };
    uint8_t *p = blank(W, H, 90);
    FILE *f = tmpfile();
    KliqGif *g = kliq_gif_open(f, W, H);
    CHECK(kliq_gif_add(g, p, 0));
    for (int i = 0; i < W; i++) {
        p[(W + i) * 4] = (uint8_t)(i / 257);
        p[(W + i) * 4 + 1] = (uint8_t)(255 - i / 300);
    }
    CHECK(kliq_gif_add(g, p, 100) && kliq_gif_close(g, 200));
    Reader r = read_start(f);
    CHECK(read_next(&r) && read_next(&r));
    CHECK(furthest(r.rgba, p, (size_t)W * H) <= 12);
    CHECK(!read_next(&r) && r.ended);
    read_end(&r);
    free(p);
    fclose(f);
}

// Any mix of sizes, times and changes gives a file that is right.
static void anything_goes(void) {
    for (int round = 0; round < 300; round++) {
        uint32_t w = 1 + dice(40), h = 1 + dice(40);
        uint8_t *p = blank(w, h, (uint8_t)dice(256));
        FILE *f = tmpfile();
        KliqGif *g = kliq_gif_open(f, w, h);
        uint64_t ms = 0;
        for (int k = 1 + (int)dice(20); k > 0; k--) {
            if (dice(4) == 0) for (size_t i = 0; i < (size_t)w * h * 4; i++) p[i] = (uint8_t)(p[i] + dice(1 + dice(40)));
            if (dice(2) == 0) box(p, w, h, (int)dice(40), (int)dice(40), (int)dice(30), (int)dice(30), dice(1 << 24));
            CHECK(kliq_gif_add(g, p, ms));
            ms += dice(3) ? dice(150) : dice(12);
        }
        CHECK(kliq_gif_close(g, ms));
        check_all(f, (ms + 5) / 10, -1, __LINE__);
        free(p);
        fclose(f);
    }
}

// Noise fills the table of the packer again and again.
static void noise_packs(void) {
    enum { W = 400, H = 300 };
    uint8_t *p = blank(W, H, 0);
    for (int colours = 2; colours <= 256; colours *= 2) {
        FILE *f = tmpfile();
        KliqGif *g = kliq_gif_open(f, W, H);
        for (int k = 0; k < 3; k++) {
            for (int i = 0; i < W * H; i++) {
                uint32_t v = dice((uint32_t)colours);
                p[i * 4] = (uint8_t)(v * 31);
                p[i * 4 + 1] = (uint8_t)(v * 17);
                p[i * 4 + 2] = colours == 256 ? (uint8_t)dice(256) : 7;
            }
            CHECK(kliq_gif_add(g, p, (uint64_t)k * 100));
        }
        CHECK(kliq_gif_close(g, 300));
        check_all(f, 30, 3, __LINE__);
        fclose(f);
    }
    free(p);
}

static void a_full_disk_is_reported(void) {
    enum { W = 200, H = 200 };
    uint8_t *p = blank(W, H, 0);
    // A file that can't be written stands for a full disk; /dev/full is the real thing on Linux.
    const char *names[] = { "/dev/full", "/dev/null" };
    for (int n = 0; n < 2; n++) {
        FILE *f = fopen(names[n], n == 0 ? "wb" : "rb");
        if (!f) continue;
        KliqGif *g = kliq_gif_open(f, W, H);
        bool ok = true;
        for (int k = 0; k < 10; k++) {
            for (int i = 0; i < W * H * 4; i++) p[i] = (uint8_t)dice(256);
            bool now = kliq_gif_add(g, p, (uint64_t)k * 100);
            CHECK(ok || !now);
            ok = now;
        }
        CHECK(!ok);
        CHECK(!kliq_gif_close(g, 1000));
        // Also when nothing but the last call writes.
        g = kliq_gif_open(f, W, H);
        CHECK(kliq_gif_add(g, p, 0));
        CHECK(!kliq_gif_close(g, 1000));
        fclose(f);
    }
    free(p);
}

int main(void) {
    few_colours_come_back_exactly();
    many_colours_stay_close();
    nothing_is_left_behind();
    only_the_change_is_written();
    times_stay_right();
    odd_calls_are_refused();
    long_sides_work();
    a_change_in_one_row_is_seen();
    anything_goes();
    noise_packs();
    a_full_disk_is_reported();
    if (g_failed == 0) printf("gif: all checks passed\n");
    return g_failed != 0;
}
