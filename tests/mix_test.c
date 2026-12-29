// The rules of native/mix.c: cc -std=c23 -Wall -Wextra -Inative tests/mix_test.c native/mix.c -o /tmp/mix && /tmp/mix
#include "mix.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#define S 1000000000ll
static int g_failed;
#define CHECK(x) do { if (!(x)) { printf("FAIL %d: %s\n", __LINE__, #x); g_failed++; } } while (0)

static void a_pause_takes_no_time(void) {
    KliqClock c = kliq_clock(100 * S);
    CHECK(kliq_clock_place(&c, 103 * S) == 3 * S);
    kliq_clock_pause(&c, 103 * S);
    CHECK(kliq_clock_place(&c, 150 * S) == 3 * S);
    // Heard across the start of the pause: only what came before it.
    KliqCut cut = kliq_clock_cut(&c, 103 * S - S / 100, 960);
    CHECK(cut.at == 3 * 48000 - 480 && cut.skip == 0 && cut.frames == 480);
    CHECK(kliq_clock_cut(&c, 110 * S, 960).frames == 0);
    kliq_clock_resume(&c, 160 * S);
    int64_t on = kliq_clock_place(&c, 160 * S);
    CHECK(on > 3 * S && on <= 3 * S + S / 60);
    CHECK(kliq_clock_cut(&c, 159 * S, 960).frames == 0);
    cut = kliq_clock_cut(&c, 160 * S - S / 100, 960);
    CHECK(cut.skip == 480 && cut.frames == 480 && llabs(cut.at - on * 48000 / S) <= 1);
    CHECK(kliq_clock_place(&c, 159 * S) == on);
}

static void two_sources_add_up_and_silence_fills_holes(void) {
    KliqMix m;
    CHECK(kliq_mix_open(&m));
    float half[960], out[4800 * 2];
    for (int i = 0; i < 960; i++) half[i] = 0.5f;
    kliq_mix_add(&m, 0, 0, half, half, 1, 960);
    kliq_mix_add(&m, 1, 480, half, half, 1, 960);
    kliq_mix_add(&m, 1, 9600, half, half, 1, 960);
    CHECK(kliq_mix_take(&m, 2400, out, 4800) == 2400);
    CHECK(out[0] == 0.5f && out[480 * 2] == 1.0f && out[959 * 2 + 1] == 1.0f && out[960 * 2] == 0.5f && out[1440 * 2] == 0.0f);
    // Too late: that part was already taken.
    kliq_mix_rejoin(&m);
    kliq_mix_add(&m, 0, 2300, half, half, 1, 200);
    CHECK(kliq_mix_take(&m, 4800, out, 4800) == 2400 && out[99 * 2] == 0.5f && out[100 * 2] == 0.0f);
    CHECK(kliq_mix_take(&m, 4800, out, 4800) == 0);
    // Louder than full scale is cut off.
    for (int i = 0; i < 3; i++) { kliq_mix_rejoin(&m); kliq_mix_add(&m, 0, 5000, half, half, 1, 10); }
    CHECK(kliq_mix_take(&m, 5010, out, 4800) == 210 && out[205 * 2] == 1.0f);
    // The microphone is in the middle, the computer's sound keeps its sides.
    float none[10] = { 0 };
    kliq_mix_rejoin(&m);
    kliq_mix_add(&m, 1, 5010, half, none, 1, 10);
    kliq_mix_add(&m, 0, 5020, half, none, 1, 10);
    CHECK(kliq_mix_take(&m, 5030, out, 4800) == 20 && out[0] == 0.25f && out[1] == 0.25f && out[20] == 0.5f && out[21] == 0.0f);
    kliq_mix_close(&m);
}

// A microphone whose clock runs 0.05% fast or slow, for ten minutes.
static void a_device_with_its_own_clock_stays_in_place(double speed) {
    KliqMix m;
    CHECK(kliq_mix_open(&m));
    static float in[480], out[4800 * 2];
    double worst = 0, phase = 0, last = 0, step = 0;
    for (int64_t k = 0; k < 60000; k++) {
        for (int i = 0; i < 480; i++) { in[i] = (float)(0.5 * sin(phase)); phase += 2 * 3.14159265358979 * 100 / 48000; }
        int64_t at = (int64_t)((double)(k * 480) / speed);
        kliq_mix_add(&m, 1, at, in, in, 1, 480);
        worst = fmax(worst, fabs((double)(m.next[1] - at - 480)));
        int64_t n = kliq_mix_take(&m, at - 4800, out, 4800);
        for (int64_t i = 0; i < n; i++) { step = fmax(step, fabs(out[i * 2] - last)); last = out[i * 2]; }
    }
    CHECK(worst < 250);  // 5 ms
    // The largest step a clean 100 Hz tone makes is 0.0066; two frames' worth is the slip itself.
    CHECK(step < 0.0135);
    kliq_mix_close(&m);
}

int main(void) {
    a_pause_takes_no_time();
    two_sources_add_up_and_silence_fills_holes();
    a_device_with_its_own_clock_stays_in_place(1.0005);
    a_device_with_its_own_clock_stays_in_place(0.9995);
    puts(g_failed ? "mix: failed" : "mix: passed");
    return g_failed != 0;
}
