// The clock and the sound of a recording, for the systems where Kliq writes the file itself: macOS
// and Windows. Nothing here is safe to use from two threads at once.
#ifndef KLIQ_MIX_H
#define KLIQ_MIX_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define KLIQ_MIX_RATE 48000
#define KLIQ_MIX_LATE 250000000ll  // sound this old, in nanoseconds, has arrived from every source

// Turns the time of `kliq_now_ns` into the time in the recording, which stands still in a pause.
typedef struct KliqClock {
    int64_t from;       // the first moment since the start or the last pause
    int64_t out;        // what to take off a time to get its place in the recording
    int64_t paused_at;
    bool paused;
} KliqClock;
KliqClock kliq_clock(int64_t now);
void kliq_clock_pause(KliqClock *c, int64_t now);
void kliq_clock_resume(KliqClock *c, int64_t now);
int64_t kliq_clock_place(const KliqClock *c, int64_t t);

// The part of a packet of sound that belongs in the recording.
typedef struct KliqCut { int64_t at, skip, frames; } KliqCut;
KliqCut kliq_clock_cut(const KliqClock *c, int64_t t, int64_t frames);

// Adds two sources up into one stereo track without holes. A source that is silent, late or gone
// leaves silence and never holds up the other one.
enum { KLIQ_MIX_COMPUTER, KLIQ_MIX_MICROPHONE, KLIQ_MIX_SOURCES };
typedef struct KliqMix {
    float *ring;
    int64_t done;                    // frames taken out so far
    int64_t next[KLIQ_MIX_SOURCES];  // where each source goes on, or -1
} KliqMix;
bool kliq_mix_open(KliqMix *m);
void kliq_mix_close(KliqMix *m);
// After a pause: the next packets go exactly where their time says.
void kliq_mix_rejoin(KliqMix *m);
// `at` is the packet's first frame in the recording, or -1 to go on after the last one. Samples are
// `step` floats apart; no samples mean silence.
void kliq_mix_add(KliqMix *m, int source, int64_t at, const float *left, const float *right, size_t step, int64_t frames);
// Takes out at most `cap` frames of interleaved stereo before the frame `until`. Returns how many.
int64_t kliq_mix_take(KliqMix *m, int64_t until, float *out, int64_t cap);
#endif
