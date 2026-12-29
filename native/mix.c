#include "mix.h"
#include <stdlib.h>
#include <string.h>

#define NS 1000000000ll
#define ROOM (KLIQ_MIX_RATE * 4ll)
#define JUMP (KLIQ_MIX_RATE / 20)   // a packet further off than this really is somewhere else
#define DRIFT (KLIQ_MIX_RATE / 250)  // less than this is a time stamp that isn't exact
#define STRETCH 240                 // one frame in this many is moved to get back in place
// A frame of the video ends the pause, so the picture on both sides of it needs two places.
#define SEAM (NS / 60)

static int64_t min64(int64_t a, int64_t b) { return a < b ? a : b; }
static int64_t max64(int64_t a, int64_t b) { return a > b ? a : b; }

KliqClock kliq_clock(int64_t now) { return (KliqClock){ .from = now, .out = now }; }

void kliq_clock_pause(KliqClock *c, int64_t now) {
    if (c->paused) return;
    c->paused = true;
    c->paused_at = max64(now, c->from);
}

void kliq_clock_resume(KliqClock *c, int64_t now) {
    if (!c->paused) return;
    c->paused = false;
    c->from = max64(now, c->paused_at);
    c->out += max64(c->from - c->paused_at - SEAM, 0);
}

int64_t kliq_clock_place(const KliqClock *c, int64_t t) { return max64(c->paused ? min64(t, c->paused_at) : t, c->from) - c->out; }

KliqCut kliq_clock_cut(const KliqClock *c, int64_t t, int64_t frames) {
    // Rounded up, so nothing from the pause gets in.
    int64_t skip = t < c->from ? ((c->from - t) * KLIQ_MIX_RATE + NS - 1) / NS : 0;
    int64_t end = c->paused ? max64(c->paused_at - t, 0) * KLIQ_MIX_RATE / NS : frames;
    KliqCut cut = { .skip = skip, .frames = max64(min64(end, frames) - skip, 0) };
    cut.at = (t + skip * NS / KLIQ_MIX_RATE - c->out) * KLIQ_MIX_RATE / NS;
    return cut;
}

bool kliq_mix_open(KliqMix *m) {
    *m = (KliqMix){ .ring = calloc((size_t)ROOM * 2, sizeof(float)) };
    kliq_mix_rejoin(m);
    return m->ring != NULL;
}

void kliq_mix_close(KliqMix *m) {
    free(m->ring);
    m->ring = NULL;
}

void kliq_mix_rejoin(KliqMix *m) { for (int i = 0; i < KLIQ_MIX_SOURCES; i++) m->next[i] = -1; }

static void put(KliqMix *m, int source, int64_t at, float left, float right) {
    if (at < m->done || at >= m->done + ROOM) return;
    // A voice belongs in the middle, also from a device with two inputs and one microphone.
    if (source == KLIQ_MIX_MICROPHONE) left = right = (left + right) / 2;
    float *f = m->ring + (at % ROOM) * 2;
    f[0] += left;
    f[1] += right;
}

void kliq_mix_add(KliqMix *m, int source, int64_t at, const float *left, const float *right, size_t step, int64_t frames) {
    if (!m->ring || frames <= 0) return;
    int64_t *next = &m->next[source];
    int64_t skip = 0, out = frames;
    if (*next < 0) {
        at = max64(at, 0);
    } else if (at >= 0) {
        // Two devices never run equally fast. A packet made a little longer or shorter can't be heard
        // and keeps them together; only a real gap or overlap moves the sound at once.
        int64_t gap = at - *next;
        if (gap <= JUMP) at = *next;
        if (gap < -JUMP) skip = min64(-gap, frames);
        else if (gap < -DRIFT) out -= max64(frames / STRETCH, 1);
        else if (gap > DRIFT && gap <= JUMP) out += max64(frames / STRETCH, 1);
    } else {
        at = *next;
    }
    out -= skip;
    if (left) {
        for (int64_t i = 0; i < out; i++) {
            size_t from = (size_t)(skip + i * (frames - skip) / out) * step;
            put(m, source, at + i, left[from], right[from]);
        }
    }
    *next = at + out;
}

static float clip(float x) { return x > 1.0f ? 1.0f : x < -1.0f ? -1.0f : x; }

int64_t kliq_mix_take(KliqMix *m, int64_t until, float *out, int64_t cap) {
    int64_t n = m->ring ? min64(until - m->done, cap) : 0;
    if (n <= 0) return 0;
    for (int64_t i = 0; i < n; i++) {
        float *f = m->ring + ((m->done + i) % ROOM) * 2;
        out[i * 2] = clip(f[0]);
        out[i * 2 + 1] = clip(f[1]);
        f[0] = f[1] = 0;
    }
    m->done += n;
    return n;
}
