#include "gif.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

// A picture is kept until the time it ends is known, and then only what differs from what the
// viewer already sees is written. Colours are 0xBBGGRR.

#define COLOURS 255        // in one picture; the last place in a table means "leave as it is"
#define SHORTEST 2         // hundredths of a second; browsers slow down anything shorter
#define LONGEST 65535
#define LAST_MS 0xFFFFFFFFull

// Differences between two pictures, in steps of 255 of one of the colours.
#define BLOCK 8            // pixels a side, looked at together
#define CLEAR_STEP 10      // can be a change, when enough pixels do it
#define ENOUGH 3000        // the squares of all steps in the block together
#define SURE_STEP 24       // a change for certain, not the noise of a video
#define FAINT_STEP 3       // in a block with a change, so no pale edges are left behind
#define BESIDE_STEP 5      // in a block next to one with a change
#define NEVER 255
#define SHIFT_STEP 2       // when a whole block moves by this much on average
#define POOR_STEP 8        // off by this much from what it should be, once the picture is at rest
#define REST 6             // pictures a block must stay the same for that

// Choosing colours.
#define BINS (1 << 18)     // 6 bits of each colour
#define CELLS (1 << 15)    // 5 bits of each colour
#define SAMPLE (1u << 22)  // pixels counted, about, in very large pictures
#define FLATS 1024         // places for the colours of flat areas, a power of two
#define FLAT_RUN 4         // pixels in a row of the same colour
#define FLAT_MOST 128      // colours kept exactly for flat areas
#define ROUNDS 3           // of moving the colours to where they fit best

#define CACHE_BITS 15
#define LOSS 120           // a colour this close to the right one may take its place, see `distance`
#define LOOK 32            // words looked through for that
#define SMOOTH_STEP 2      // between neighbours where bands would show
#define PLAIN 12           // no pattern for a colour this close to the right one, see `distance`
#define NEAR 19            // colours to look at in a cell; when there are more, all are looked at
#define PARTNERS 12        // colours that may be mixed with another one
#define WORDS (1u << 13)   // places in the table of the packer, twice its 4096 codes
#define NO_WORD 0xFFFFFFFFu

typedef struct { uint8_t *data; size_t len, cap; } Bytes;
typedef struct { uint32_t count, r, g, b; } Bin;
typedef struct { float r, g, b, weight; } Point;
typedef struct { int32_t from, to, axis; float weight, spread, mean; } Box;
typedef struct { uint32_t colour, count; } Flat;
typedef struct { int count; bool exact; uint32_t colour[256]; int32_t r[256], g[256], b[256]; } Palette;
// How a colour is drawn: `second` in `share` of 16 pixels, `first` in the others.
typedef struct { uint32_t colour, age; uint8_t first, second, share; } Recipe;
typedef struct { uint32_t x, y, w, h; } Area;
// The colours of a palette that can be the nearest one somewhere in a cube of colours.
typedef struct { uint32_t age; uint8_t count, near[NEAR]; } Cell;
typedef struct { uint8_t limit, still; } Block;

struct KliqGif {
    FILE *file;
    uint32_t w, h;
    bool failed, begun, has_next, has_held;
    uint64_t next_at, held_at;   // in hundredths of a second
    uint32_t *next;              // the newest picture
    uint32_t *source;            // what each pixel should have been when it was last drawn
    uint32_t *screen;            // what the viewer sees
    uint32_t *under;             // and what they saw before the last picture
    uint8_t *changed;            // the pixels of `next` to draw
    Block *blocks;
    uint32_t across, down;       // blocks
    uint8_t *index, *other;      // two equally good ways to write each pixel
    Bytes held;                  // the last picture that goes in the file, all but its time
    int held_clear;              // its place for "leave as it is", or -1
    Palette shared, own;
    Bin *bins;
    uint32_t *used;              // the bins that are not empty
    Point *points;
    int bin_count;
    Recipe *recipes;
    Cell *cells;
    uint8_t (*partners)[PARTNERS];
    int partner_count;
    uint32_t age;                // of the recipes and cells; older ones are for another palette
    // The packer.
    uint32_t words[WORDS];
    uint16_t first[4096], brother[4096];   // the words one pixel longer than this one, 0 ends
    uint8_t end[4096];                     // the last pixel of a word
    uint32_t bits;
    int bit_count, block;
    uint8_t chunk[256];
};

static uint32_t min32(uint32_t a, uint32_t b) { return a < b ? a : b; }
static int red(uint32_t c) { return c & 255; }
static int green(uint32_t c) { return c >> 8 & 255; }
static int blue(uint32_t c) { return c >> 16 & 255; }
static uint32_t colour_of(int r, int g, int b) { return (uint32_t)r | (uint32_t)g << 8 | (uint32_t)b << 16; }
static int biggest(int a, int b, int c) { return a > b ? (a > c ? a : c) : (b > c ? b : c); }
static int step_between(uint32_t a, uint32_t b) {
    return biggest(abs(red(a) - red(b)), abs(green(a) - green(b)), abs(blue(a) - blue(b)));
}

// --- Bytes ---

static void put(KliqGif *g, const void *data, size_t len) {
    Bytes *b = &g->held;
    if (g->failed) return;
    if (b->cap - b->len < len) {
        size_t cap = b->cap + b->cap / 2 + len + 4096;
        uint8_t *more = cap > b->cap ? realloc(b->data, cap) : NULL;
        if (!more) { g->failed = true; return; }
        b->data = more;
        b->cap = cap;
    }
    memcpy(b->data + b->len, data, len);
    b->len += len;
}

static void write_out(KliqGif *g, const void *data, size_t len) {
    if (!g->failed && len > 0 && fwrite(data, 1, len, g->file) != len) g->failed = true;
}

static int table_bits(int places) {
    int bits = 1;
    while (1 << bits < places) bits++;
    return bits;
}

static size_t table_bytes(const Palette *p, uint8_t out[768]) {
    size_t places = (size_t)1 << table_bits(p->count + 1);
    memset(out, 0, 768);
    for (int i = 0; i < p->count; i++) {
        out[i * 3] = (uint8_t)red(p->colour[i]);
        out[i * 3 + 1] = (uint8_t)green(p->colour[i]);
        out[i * 3 + 2] = (uint8_t)blue(p->colour[i]);
    }
    return places * 3;
}

// --- What changed ---

static bool far_off(const KliqGif *g, size_t i) {
    return step_between(g->next[i], g->source[i]) >= FAINT_STEP || step_between(g->next[i], g->screen[i]) >= POOR_STEP;
}

static int biggest_step(const uint32_t *a, const uint32_t *b, uint32_t n, uint32_t *energy) {
    const uint8_t *p = (const uint8_t *)a, *q = (const uint8_t *)b;
    uint8_t most = 0;
    uint32_t sum = 0;
    for (uint32_t i = 0; i < n * 4; i++) {
        uint8_t high = p[i] > q[i] ? p[i] : q[i], low = p[i] > q[i] ? q[i] : p[i];
        uint8_t step = (uint8_t)(high - low);
        most = step > most ? step : most;
        sum += (uint32_t)step * step;
    }
    *energy += sum;
    return most;
}

// The step from which on a pixel of this block is drawn again; NEVER for none.
static uint8_t block_limit(const KliqGif *g, uint32_t x0, uint32_t y0) {
    uint32_t n = min32(BLOCK, g->w - x0), y1 = min32(y0 + BLOCK, g->h);
    int most = 0;
    uint32_t energy = 0;
    for (uint32_t y = y0; y < y1; y++) {
        size_t i = (size_t)y * g->w + x0;
        int step = biggest_step(g->next + i, g->source + i, n, &energy);
        most = step > most ? step : most;
    }
    if (most >= CLEAR_STEP && (most >= SURE_STEP || energy >= ENOUGH)) return FAINT_STEP;
    if (most < SHIFT_STEP) return NEVER;
    int32_t r = 0, gr = 0, b = 0;
    for (uint32_t y = y0; y < y1; y++) {
        for (size_t i = (size_t)y * g->w + x0, end = i + n; i < end; i++) {
            uint32_t to = g->next[i], from = g->source[i];
            r += red(to) - red(from);
            gr += green(to) - green(from);
            b += blue(to) - blue(from);
        }
    }
    return biggest(abs(r), abs(gr), abs(b)) >= SHIFT_STEP * (int32_t)(n * (y1 - y0)) ? 1 : NEVER;
}

// What moved seldom ends at the side of a block, so the blocks around it are looked at closely too.
static bool beside_change(const KliqGif *g, uint32_t bx, uint32_t by) {
    for (uint32_t y = by > 0 ? by - 1 : 0; y <= by + 1 && y < g->down; y++) {
        for (uint32_t x = bx > 0 ? bx - 1 : 0; x <= bx + 1 && x < g->across; x++) {
            if (g->blocks[(size_t)y * g->across + x].limit == FAINT_STEP) return true;
        }
    }
    return false;
}

static bool mark_block(KliqGif *g, uint32_t bx, uint32_t by) {
    const Block *b = g->blocks + (size_t)by * g->across + bx;
    uint32_t x0 = bx * BLOCK, y0 = by * BLOCK, x1 = min32(x0 + BLOCK, g->w), y1 = min32(y0 + BLOCK, g->h);
    int limit = b->limit;
    if (limit == NEVER && beside_change(g, bx, by)) limit = BESIDE_STEP;
    // Noise is left alone while things move. At rest the picture becomes as good as it can be, once.
    bool rest = b->still == REST, any = false;
    if (limit == NEVER && !rest) return false;
    for (uint32_t y = y0; y < y1; y++) {
        for (size_t i = (size_t)y * g->w + x0, end = i + x1 - x0; i < end; i++) {
            bool on = step_between(g->next[i], g->source[i]) >= limit || (rest && far_off(g, i));
            g->changed[i] = on;
            any |= on;
        }
    }
    return any;
}

static bool mark_changes(KliqGif *g) {
    size_t all = (size_t)g->w * g->h;
    if (!g->begun) {
        memset(g->changed, 1, all);
        return true;
    }
    memset(g->changed, 0, all);
    for (uint32_t by = 0; by < g->down; by++) {
        size_t from = (size_t)by * BLOCK * g->w, n = (size_t)min32(BLOCK, g->h - by * BLOCK) * g->w;
        bool same = memcmp(g->next + from, g->source + from, n * 4) == 0;
        for (uint32_t bx = 0; bx < g->across; bx++) {
            g->blocks[(size_t)by * g->across + bx].limit = same ? NEVER : block_limit(g, bx * BLOCK, by * BLOCK);
        }
    }
    bool any = false;
    for (uint32_t by = 0; by < g->down; by++) {
        for (uint32_t bx = 0; bx < g->across; bx++) any |= mark_block(g, bx, by);
    }
    return any;
}

// --- Colours ---

static void add_colour(Palette *p, uint32_t c) {
    p->colour[p->count] = c;
    p->r[p->count] = red(c);
    p->g[p->count] = green(c);
    p->b[p->count++] = blue(c);
}

// The eye sees green best and blue least.
static uint32_t distance(const Palette *p, int i, int r, int g, int b) {
    int32_t dr = p->r[i] - r, dg = p->g[i] - g, db = p->b[i] - b;
    return (uint32_t)(dr * dr * 3 + dg * dg * 5 + db * db * 2);
}

// `distance` for two colours.
static uint32_t between(uint32_t a, uint32_t b) {
    int32_t dr = red(a) - red(b), dg = green(a) - green(b), db = blue(a) - blue(b);
    return (uint32_t)(dr * dr * 3 + dg * dg * 5 + db * db * 2);
}

static uint32_t nearest(const Palette *p, int r, int g, int b, uint32_t *far) {
    uint32_t best = UINT32_MAX;
    for (int i = 0; i < p->count; i++) {
        uint32_t d = distance(p, i, r, g, b) << 8 | (uint32_t)i;
        best = d < best ? d : best;
    }
    if (far) *far = best >> 8;
    return best & 255;
}

static uint32_t mix_bits(uint32_t c, int bits) { return c * 2654435761u >> (32 - bits); }

// Every colour of the changed pixels, unless there are too many.
static bool few_colours(KliqGif *g, Palette *p) {
    uint32_t seen[1024];
    memset(seen, 0xFF, sizeof seen);
    p->count = 0;
    size_t all = (size_t)g->w * g->h;
    uint32_t last = NO_WORD;
    for (size_t i = 0; i < all; i++) {
        if (!g->changed[i] || g->next[i] == last) continue;
        last = g->next[i];
        uint32_t at = mix_bits(last, 10);
        while (seen[at] != NO_WORD && seen[at] != last) at = (at + 1) & 1023;
        if (seen[at] == last) continue;
        if (p->count == COLOURS) return false;
        seen[at] = last;
        add_colour(p, last);
    }
    return true;
}

static void count_flat(Flat *flats, int *n, uint32_t c, uint32_t run) {
    uint32_t at = mix_bits(c, 10);
    while (flats[at].count && flats[at].colour != c) at = (at + 1) & (FLATS - 1);
    if (!flats[at].count) {
        if (*n >= FLATS * 3 / 4) return;
        (*n)++;
        flats[at].colour = c;
    }
    flats[at].count += run;
}

static int by_count(const void *a, const void *b) {
    const Flat *x = a, *y = b;
    if (x->count != y->count) return x->count < y->count ? 1 : -1;
    return x->colour < y->colour ? -1 : x->colour > y->colour;
}

static uint32_t bin_of(uint32_t c) { return (c >> 2 & 63) | (c >> 4 & 0xFC0) | (c >> 6 & 0x3F000); }
static uint32_t cell_of(uint32_t c) { return (c >> 3 & 31) | (c >> 6 & 0x3E0) | (c >> 9 & 0x7C00); }

static void count_bin(KliqGif *g, uint32_t c) {
    uint32_t at = bin_of(c);
    Bin *b = g->bins + at;
    if (!b->count) g->used[g->bin_count++] = at;
    b->count++;
    b->r += c & 255;
    b->g += c >> 8 & 255;
    b->b += c >> 16 & 255;
}

// Counts the changed pixels in one of `skip` rows and returns how many it found.
static size_t count_rows(KliqGif *g, uint32_t skip, Flat *flats, int *n) {
    size_t total = 0;
    for (uint32_t y = 0; y < g->h && total < 2 * SAMPLE; y += skip) {
        const uint32_t *row = g->next + (size_t)y * g->w;
        const uint8_t *on = g->changed + (size_t)y * g->w;
        for (uint32_t x = 0; x < g->w;) {
            if (!on[x]) { x++; continue; }
            uint32_t from = x, c = row[x];
            while (x < g->w && on[x] && row[x] == c) {
                count_bin(g, c);
                x++;
            }
            if (x - from >= FLAT_RUN) count_flat(flats, n, c, x - from);
            total += x - from;
        }
    }
    return total;
}

// The colours of flat areas are kept as they are: that is where the eye sees a wrong one.
static void keep_flat(KliqGif *g, Palette *p) {
    Flat flats[FLATS] = {};
    int n = 0;
    uint32_t skip = (uint32_t)((size_t)g->w * g->h / SAMPLE) + 1;
    g->bin_count = 0;
    size_t total = count_rows(g, skip, flats, &n);
    if (total == 0) total = count_rows(g, 1, flats, &n);
    qsort(flats, FLATS, sizeof *flats, by_count);
    p->count = 0;
    for (int i = 0; i < n && p->count < FLAT_MOST && flats[i].count >= 16 && flats[i].count >= total / 2000; i++) {
        bool known = false;
        for (int k = 0; k < p->count && !known; k++) known = step_between(p->colour[k], flats[i].colour) <= 1;
        if (!known) add_colour(p, flats[i].colour);
    }
}

// The averages of the counted colours, without those a flat colour already covers.
static int take_points(KliqGif *g, const Palette *flat) {
    int n = 0;
    for (int i = 0; i < g->bin_count; i++) {
        Bin *b = g->bins + g->used[i];
        float c = (float)b->count;
        Point p = { (float)b->r / c, (float)b->g / c, (float)b->b / c, sqrtf(c) };
        *b = (Bin){};
        uint32_t far = UINT32_MAX;
        if (flat->count > 0) nearest(flat, (int)(p.r + 0.5f), (int)(p.g + 0.5f), (int)(p.b + 0.5f), &far);
        if (far > 20) g->points[n++] = p;
    }
    return n;
}

static float along(const Point *p, int axis) { return axis == 0 ? p->r : axis == 1 ? p->g : p->b; }

static Box measure(const Point *points, int from, int to) {
    static const float eye[3] = { 3, 5, 2 };
    Box b = { .from = from, .to = to };
    float sum[3] = {}, square[3] = {};
    for (int i = from; i < to; i++) {
        const Point *p = points + i;
        b.weight += p->weight;
        for (int a = 0; a < 3; a++) {
            float v = along(p, a);
            sum[a] += v * p->weight;
            square[a] += v * v * p->weight;
        }
    }
    for (int a = 0; a < 3; a++) {
        float mean = sum[a] / b.weight;
        float spread = (square[a] - sum[a] * mean) * eye[a];
        if (a > 0 && spread <= b.spread) continue;
        b.spread = spread;
        b.axis = a;
        b.mean = mean;
    }
    if (to - from < 2) b.spread = 0;
    return b;
}

static int split(Point *points, const Box *b) {
    int lo = b->from, hi = b->to;
    while (lo < hi) {
        if (along(points + lo, b->axis) <= b->mean) { lo++; continue; }
        Point t = points[lo];
        points[lo] = points[--hi];
        points[hi] = t;
    }
    return lo > b->from && lo < b->to ? lo : b->from + (b->to - b->from) / 2;
}

// Cuts the counted colours in as many boxes as there are places left.
static void cut_boxes(Point *points, int n, Palette *p) {
    Box boxes[256];
    int count = 1, room = COLOURS - p->count;
    boxes[0] = measure(points, 0, n);
    while (count < room) {
        int worst = 0;
        for (int i = 1; i < count; i++) if (boxes[i].spread > boxes[worst].spread) worst = i;
        Box b = boxes[worst];
        if (b.spread <= 0) break;
        int middle = split(points, &b);
        boxes[worst] = measure(points, b.from, middle);
        boxes[count++] = measure(points, middle, b.to);
    }
    for (int i = 0; i < count; i++) {
        float r = 0, g = 0, b = 0;
        for (int k = boxes[i].from; k < boxes[i].to; k++) {
            r += points[k].r * points[k].weight;
            g += points[k].g * points[k].weight;
            b += points[k].b * points[k].weight;
        }
        float w = boxes[i].weight;
        add_colour(p, colour_of((int)(r / w + 0.5f), (int)(g / w + 0.5f), (int)(b / w + 0.5f)));
    }
}

// Moves every colour but the flat ones to the middle of the colours nearest to it.
static void settle(const Point *points, int n, Palette *p, int flat) {
    Point sums[256] = {};
    for (int i = 0; i < n; i++) {
        const Point *q = points + i;
        Point *s = sums + nearest(p, (int)(q->r + 0.5f), (int)(q->g + 0.5f), (int)(q->b + 0.5f), NULL);
        s->r += q->r * q->weight;
        s->g += q->g * q->weight;
        s->b += q->b * q->weight;
        s->weight += q->weight;
    }
    int count = p->count;
    p->count = flat;
    for (int i = flat; i < count; i++) {
        const Point *s = sums + i;
        if (s->weight <= 0) continue;
        add_colour(p, colour_of((int)(s->r / s->weight + 0.5f), (int)(s->g / s->weight + 0.5f), (int)(s->b / s->weight + 0.5f)));
    }
}

static void choose_colours(KliqGif *g, Palette *p) {
    p->exact = few_colours(g, p);
    if (p->exact) return;
    keep_flat(g, p);
    int flat = p->count, n = take_points(g, p);
    if (n == 0) return;
    cut_boxes(g->points, n, p);
    for (int i = 0; i < ROUNDS; i++) settle(g->points, n, p, flat);
}

// --- Drawing ---

// Finds for every colour the ones closest to it.
static void find_partners(KliqGif *g, const Palette *p) {
    g->partner_count = p->count - 1 < PARTNERS ? p->count - 1 : PARTNERS;
    for (int i = 0; i < p->count; i++) {
        uint32_t best[PARTNERS + 1];
        int n = 0;
        for (int k = 0; k < p->count; k++) {
            if (k == i) continue;
            uint32_t d = distance(p, k, p->r[i], p->g[i], p->b[i]) << 8 | (uint32_t)k;
            if (n == g->partner_count && d >= best[n - 1]) continue;
            int at = n < g->partner_count ? n++ : n - 1;
            for (; at > 0 && best[at - 1] > d; at--) best[at] = best[at - 1];
            best[at] = d;
        }
        for (int k = 0; k < n; k++) g->partners[i][k] = (uint8_t)best[k];
    }
}

static int32_t from_range(int32_t v, int32_t low, int32_t high) { return v < low ? low - v : v > high ? v - high : 0; }

static void fill_cell(KliqGif *g, const Palette *p, Cell *cell, uint32_t c) {
    uint32_t least[256], closest = UINT32_MAX;
    int32_t r0 = red(c) & ~7, g0 = green(c) & ~7, b0 = blue(c) & ~7;
    for (int i = 0; i < p->count; i++) {
        int32_t dr = from_range(p->r[i], r0, r0 + 7), dg = from_range(p->g[i], g0, g0 + 7), db = from_range(p->b[i], b0, b0 + 7);
        least[i] = (uint32_t)(dr * dr * 3 + dg * dg * 5 + db * db * 2);
        // The furthest corner: no colour in the cell is further from this one.
        dr = biggest(abs(p->r[i] - r0), abs(p->r[i] - r0 - 7), 0);
        dg = biggest(abs(p->g[i] - g0), abs(p->g[i] - g0 - 7), 0);
        db = biggest(abs(p->b[i] - b0), abs(p->b[i] - b0 - 7), 0);
        closest = min32(closest, (uint32_t)(dr * dr * 3 + dg * dg * 5 + db * db * 2));
    }
    cell->age = g->age;
    cell->count = 0;
    for (int i = 0; i < p->count; i++) {
        if (least[i] > closest) continue;
        if (cell->count == NEAR) { cell->count = 255; return; }
        cell->near[cell->count++] = (uint8_t)i;
    }
}

// As `nearest`, for many colours close to each other.
static int nearest_quick(KliqGif *g, const Palette *p, uint32_t c, uint32_t *far) {
    Cell *cell = g->cells + cell_of(c);
    if (cell->age != g->age) fill_cell(g, p, cell, c);
    if (cell->count == 255) return (int)nearest(p, red(c), green(c), blue(c), far);
    uint32_t best = UINT32_MAX;
    for (int i = 0; i < cell->count; i++) best = min32(best, distance(p, cell->near[i], red(c), green(c), blue(c)) << 8 | cell->near[i]);
    *far = best >> 8;
    return best & 255;
}

// Two colours that together look like `c`: as close as possible, but not so far apart that the
// pattern itself is seen.
static void mix_two(const KliqGif *g, const Palette *p, uint32_t c, Recipe *out) {
    const float grain = 0.4f;
    int a = out->first;
    float qr = (float)(red(c) - p->r[a]), qg = (float)(green(c) - p->g[a]), qb = (float)(blue(c) - p->b[a]);
    float most = 0;
    for (int k = 0; k < g->partner_count; k++) {
        int i = g->partners[a][k];
        float vr = (float)(p->r[i] - p->r[a]), vg = (float)(p->g[i] - p->g[a]), vb = (float)(p->b[i] - p->b[a]);
        float s = qr * vr * 3 + qg * vg * 5 + qb * vb * 2, v = vr * vr * 3 + vg * vg * 5 + vb * vb * 2;
        float gain = s * (s / v * (1 + grain) - grain);
        if (s <= 0 || gain <= most) continue;
        most = gain;
        out->second = (uint8_t)i;
        out->share = (uint8_t)(s / v * 16 + 0.5f);
    }
}

static const Recipe *recipe(KliqGif *g, const Palette *p, uint32_t c) {
    Recipe *r = g->recipes + mix_bits(c, CACHE_BITS);
    if (r->colour == c && r->age == g->age) return r;
    uint32_t far;
    int first = nearest_quick(g, p, c, &far);
    *r = (Recipe){ .colour = c, .age = g->age, .first = (uint8_t)first, .second = (uint8_t)first };
    if (far > PLAIN) mix_two(g, p, c, r);
    return r;
}

// Bands show only where the colour changes slowly. Everything else stays without a pattern.
static bool smooth(const KliqGif *g, uint32_t x, uint32_t y) {
    const uint32_t *c = g->next + (size_t)y * g->w + x;
    if (x > 0 && step_between(c[0], c[-1]) > SMOOTH_STEP) return false;
    if (x + 1 < g->w && step_between(c[0], c[1]) > SMOOTH_STEP) return false;
    if (y > 0 && step_between(c[0], *(c - g->w)) > SMOOTH_STEP) return false;
    return y + 1 >= g->h || step_between(c[0], c[g->w]) <= SMOOTH_STEP;
}

// Draws the changed pixels on `screen`. What really looks different ends up in `area`; false when
// nothing does.
static bool draw(KliqGif *g, const Palette *p, Area *area) {
    static const uint8_t pattern[4][4] = { { 0, 8, 2, 10 }, { 12, 4, 14, 6 }, { 3, 11, 1, 9 }, { 15, 7, 13, 5 } };
    uint32_t x0 = g->w, x1 = 0, y0 = g->h, y1 = 0;
    uint8_t clear = (uint8_t)p->count;
    g->age++;
    find_partners(g, p);
    for (uint32_t y = 0; y < g->h; y++) {
        size_t row = (size_t)y * g->w;
        for (uint32_t x = 0; x < g->w; x++) {
            size_t i = row + x;
            if (!g->changed[i]) continue;
            const Recipe *r = recipe(g, p, g->next[i]);
            uint8_t at = r->share > pattern[y & 3][x & 3] && smooth(g, x, y) ? r->second : r->first;
            g->source[i] = g->next[i];
            g->under[i] = g->screen[i];
            g->index[i] = g->other[i] = at;
            if (g->begun && g->screen[i] == p->colour[at]) {
                g->other[i] = clear;
                continue;
            }
            g->screen[i] = p->colour[at];
            x0 = min32(x0, x);
            x1 = x + 1 > x1 ? x + 1 : x1;
            y0 = min32(y0, y);
            y1 = y + 1;
        }
    }
    *area = (Area){ x0, y0, x1 - x0, y1 - y0 };
    return y1 > 0;
}

// The pixels that stay can be left out, or drawn again when that packs better.
static void fill_rest(KliqGif *g, const Palette *p, const Area *a) {
    uint8_t clear = (uint8_t)p->count;
    uint32_t last = NO_WORD;
    uint8_t last_at = clear;
    uint16_t places[1024] = {};
    for (int i = 0; i < p->count; i++) {
        uint32_t at = mix_bits(p->colour[i], 10);
        while (places[at]) at = (at + 1) & 1023;
        places[at] = (uint16_t)(i + 1);
    }
    for (uint32_t y = a->y; y < a->y + a->h; y++) {
        for (size_t i = (size_t)y * g->w + a->x, end = i + a->w; i < end; i++) {
            if (g->changed[i]) continue;
            if (g->screen[i] != last) {
                last = g->screen[i];
                uint32_t at = mix_bits(last, 10);
                while (places[at] && p->colour[places[at] - 1] != last) at = (at + 1) & 1023;
                last_at = places[at] ? (uint8_t)(places[at] - 1) : clear;
            }
            g->index[i] = clear;
            g->other[i] = last_at;
        }
    }
}

// --- Packing (LZW) ---

static void put_code(KliqGif *g, uint32_t code, int size) {
    g->bits |= code << g->bit_count;
    g->bit_count += size;
    while (g->bit_count >= 8) {
        g->chunk[++g->block] = (uint8_t)g->bits;
        g->bits >>= 8;
        g->bit_count -= 8;
        if (g->block < 255) continue;
        g->chunk[0] = 255;
        put(g, g->chunk, 256);
        g->block = 0;
    }
}

static void end_codes(KliqGif *g) {
    if (g->bit_count > 0) put_code(g, 0, 8 - g->bit_count);
    if (g->block > 0) {
        g->chunk[0] = (uint8_t)g->block;
        put(g, g->chunk, (size_t)g->block + 1);
        g->block = 0;
    }
    put(g, "", 1);
}

// The place of the word made of `prefix` and one more pixel, or the free place for it.
static uint32_t find_word(const KliqGif *g, uint32_t prefix, uint32_t pixel) {
    uint32_t key = prefix << 8 | pixel, at = mix_bits(key, 13);
    while (g->words[at] != NO_WORD && g->words[at] >> 12 != key) at = (at + 1) & (WORDS - 1);
    return at;
}

// A longer word that ends in almost the right colour saves a code. Not in flat areas, where one odd
// pixel would be seen.
static uint32_t close_word(KliqGif *g, const Palette *p, uint32_t word, size_t i, bool flat) {
    if (flat || p->exact || !g->changed[i]) return 0;
    uint32_t c = g->next[i], best = LOSS << 12;
    int looked = 0;
    for (uint32_t k = g->first[word]; k && looked < LOOK; k = g->brother[k], looked++) {
        uint32_t colour = g->end[k] == p->count ? g->under[i] : p->colour[g->end[k]];
        uint32_t d = between(colour, c) << 12 | k;
        best = min32(best, d);
    }
    if (best == LOSS << 12) return 0;
    uint32_t k = best & 4095;
    g->screen[i] = g->end[k] == p->count ? g->under[i] : p->colour[g->end[k]];
    return k;
}

static void forget_words(KliqGif *g) {
    memset(g->words, 0xFF, sizeof g->words);
    memset(g->first, 0, sizeof g->first);
}

static void pack(KliqGif *g, const Palette *p, const Area *a, int table) {
    int least = table < 2 ? 2 : table, size = least + 1;
    uint32_t clear = 1u << least, next = clear + 2, word = NO_WORD;
    put(g, &(uint8_t){ (uint8_t)least }, 1);
    forget_words(g);
    put_code(g, clear, size);
    for (uint32_t y = a->y; y < a->y + a->h; y++) {
        for (size_t i = (size_t)y * g->w + a->x, end = i + a->w; i < end; i++) {
            uint8_t pixel = g->index[i];
            if (word == NO_WORD) { word = pixel; continue; }
            uint32_t at = find_word(g, word, pixel);
            if (g->words[at] == NO_WORD && g->other[i] != pixel) {
                uint32_t second = find_word(g, word, g->other[i]);
                if (g->words[second] != NO_WORD) at = second;
            }
            if (g->words[at] != NO_WORD) { word = g->words[at] & 4095; continue; }
            uint32_t near = close_word(g, p, word, i, i > 0 && g->next[i] == g->next[i - 1]);
            if (near) { word = near; continue; }
            put_code(g, word, size);
            if (next < 4096) {
                g->words[at] = (word << 8 | pixel) << 12 | next;
                g->end[next] = pixel;
                g->brother[next] = g->first[word];
                g->first[word] = (uint16_t)next;
                if (next == 1u << size) size++;
                next++;
            } else {
                put_code(g, clear, size);
                forget_words(g);
                size = least + 1;
                next = clear + 2;
            }
            word = pixel;
        }
        if (g->failed) return;
    }
    put_code(g, word, size);
    if (next == 1u << size && size < 12) size++;
    put_code(g, clear + 1, size);
    end_codes(g);
}

// --- The file ---

static void low_high(uint8_t *out, uint32_t v) {
    out[0] = (uint8_t)v;
    out[1] = (uint8_t)(v >> 8);
}

static void write_start(KliqGif *g) {
    uint8_t head[13] = "GIF89a", table[768];
    low_high(head + 6, g->w);
    low_high(head + 8, g->h);
    head[10] = (uint8_t)(0xF0 | (table_bits(g->shared.count + 1) - 1));
    write_out(g, head, sizeof head);
    write_out(g, table, table_bytes(&g->shared, table));
    write_out(g, "\x21\xFF\x0BNETSCAPE2.0\x03\x01\0\0", 19);
}

static void write_control(KliqGif *g, uint64_t time, int clear) {
    uint8_t c[8] = { 0x21, 0xF9, 4, (uint8_t)(1 << 2 | (clear >= 0)) };
    low_high(c + 4, (uint32_t)time);
    c[6] = clear >= 0 ? (uint8_t)clear : 0;
    write_out(g, c, sizeof c);
}

// Writes the held picture, now that it is known when it ends.
static void release(KliqGif *g, uint64_t end) {
    if (!g->has_held) return;
    uint64_t time = end - g->held_at;
    uint64_t now = time;
    if (time > LONGEST) now = time - LONGEST < SHORTEST ? LONGEST - SHORTEST : LONGEST;
    write_control(g, now, g->held_clear);
    write_out(g, g->held.data, g->held.len);
    // Longer than one picture can last: one pixel that leaves everything as it is.
    static const uint8_t empty[] = { 0x2C, 0, 0, 0, 0, 1, 0, 1, 0, 0x80, 0, 0, 0, 0, 0, 0, 2, 2, 0x44, 1, 0 };
    for (time -= now; time > 0 && !g->failed; time -= now) {
        now = time;
        if (time > LONGEST) now = time - LONGEST < SHORTEST ? LONGEST - SHORTEST : LONGEST;
        write_control(g, now, 0);
        write_out(g, empty, sizeof empty);
    }
    g->has_held = false;
}

// A small set of colours is cheaper to write again than to use the wider numbers of the shared one.
static bool shared_will_do(const KliqGif *g, const Palette *p) {
    if (p->count <= 15) return false;
    for (int i = 0; i < p->count; i++) {
        uint32_t far;
        nearest(&g->shared, p->r[i], p->g[i], p->b[i], &far);
        if (far > 0) return false;
    }
    return true;
}

static void hold(KliqGif *g, const Palette *p, const Area *a) {
    bool own = p != &g->shared;
    int bits = table_bits(p->count + 1);
    uint8_t head[10] = { 0x2C }, table[768];
    low_high(head + 1, a->x);
    low_high(head + 3, a->y);
    low_high(head + 5, a->w);
    low_high(head + 7, a->h);
    head[9] = own ? (uint8_t)(0x80 | (bits - 1)) : 0;
    g->held.len = 0;
    put(g, head, sizeof head);
    if (own) put(g, table, table_bytes(p, table));
    pack(g, p, a, bits);
    g->held_clear = g->begun ? p->count : -1;
    g->held_at = g->next_at;
    g->has_held = true;
}

// Takes the newest picture into the file. One without a change only makes the picture before longer.
static void settle_next(KliqGif *g) {
    g->has_next = false;
    for (size_t i = 0; i < (size_t)g->across * g->down; i++) if (g->blocks[i].still < 255) g->blocks[i].still++;
    if (!mark_changes(g)) return;
    Palette *p = g->begun ? &g->own : &g->shared;
    choose_colours(g, p);
    if (g->begun && shared_will_do(g, p)) {
        g->shared.exact = p->exact;
        p = &g->shared;
    }
    Area area;
    if (!draw(g, p, &area)) return;
    release(g, g->next_at);
    if (g->begun) fill_rest(g, p, &area);
    else write_start(g);
    hold(g, p, &area);
    g->begun = true;
}

static uint64_t hundredths(uint64_t ms) { return ((ms < LAST_MS ? ms : LAST_MS) + 5) / 10; }

// Unpacks the picture and notes which blocks are the same as in the one before.
static void take(KliqGif *g, const uint8_t *rgba) {
    uint32_t fresh[BLOCK];
    for (uint32_t y = 0; y < g->h; y++) {
        Block *block = g->blocks + (size_t)(y / BLOCK) * g->across;
        uint32_t *row = g->next + (size_t)y * g->w;
        for (uint32_t x = 0; x < g->w; x += BLOCK, block++) {
            uint32_t n = min32(BLOCK, g->w - x), other = 0;
            for (uint32_t i = 0; i < n; i++, rgba += 4) {
                fresh[i] = (uint32_t)rgba[0] | (uint32_t)rgba[1] << 8 | (uint32_t)rgba[2] << 16;
                other |= fresh[i] ^ row[x + i];
            }
            if (other) {
                block->still = 0;
                memcpy(row + x, fresh, n * sizeof *fresh);
            }
        }
    }
}

static void let_go(KliqGif *g) {
    free(g->next);
    free(g->source);
    free(g->screen);
    free(g->under);
    free(g->changed);
    free(g->index);
    free(g->other);
    free(g->held.data);
    free(g->bins);
    free(g->used);
    free(g->points);
    free(g->recipes);
    free(g->cells);
    free(g->partners);
    free(g->blocks);
    free(g);
}

KliqGif *kliq_gif_open(FILE *file, uint32_t w, uint32_t h) {
    if (!file || w == 0 || h == 0 || w > 65535 || h > 65535 || (uint64_t)w * h > SIZE_MAX / 4) return NULL;
    KliqGif *g = calloc(1, sizeof *g);
    if (!g) return NULL;
    size_t all = (size_t)w * h;
    g->file = file;
    g->w = w;
    g->h = h;
    g->across = (w + BLOCK - 1) / BLOCK;
    g->down = (h + BLOCK - 1) / BLOCK;
    g->next = calloc(all, 4);
    g->source = malloc(all * 4);
    g->screen = calloc(all, 4);
    g->under = malloc(all * 4);
    g->changed = malloc(all);
    g->index = malloc(all);
    g->other = malloc(all);
    g->bins = calloc(BINS, sizeof *g->bins);
    g->used = malloc(BINS * sizeof *g->used);
    g->points = malloc(BINS * sizeof *g->points);
    g->recipes = calloc((size_t)1 << CACHE_BITS, sizeof *g->recipes);
    g->cells = calloc(CELLS, sizeof *g->cells);
    g->partners = calloc(256, sizeof *g->partners);
    g->blocks = calloc((size_t)g->across * g->down, sizeof *g->blocks);
    bool pictures = g->next && g->source && g->screen && g->under && g->changed && g->index && g->other && g->blocks;
    if (pictures && g->bins && g->used && g->points && g->recipes && g->cells && g->partners) return g;
    let_go(g);
    return NULL;
}

bool kliq_gif_add(KliqGif *g, const uint8_t *rgba, uint64_t ms) {
    if (!g || !rgba || g->failed) return false;
    uint64_t at = hundredths(ms);
    // The first picture shows from the very start. One that shows too shortly makes room for this one.
    if (!g->has_next && !g->begun) g->next_at = 0;
    else if (at >= g->next_at + SHORTEST) {
        settle_next(g);
        g->next_at = at;
    }
    take(g, rgba);
    g->has_next = true;
    return !g->failed;
}

bool kliq_gif_close(KliqGif *g, uint64_t ms) {
    if (!g) return false;
    uint64_t end = hundredths(ms);
    if (end < g->next_at + SHORTEST) {
        // The last picture takes what it needs from the one before, so the length stays right.
        if (g->has_held && end >= g->held_at + 2 * SHORTEST) g->next_at = end - SHORTEST;
        else end = g->next_at + SHORTEST;
    }
    if (g->has_next) settle_next(g);
    release(g, end);
    bool ok = g->begun && !g->failed;
    if (ok) ok = fputc(0x3B, g->file) != EOF && fflush(g->file) == 0;
    let_go(g);
    return ok;
}
