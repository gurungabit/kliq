// How the recorder and the trimmer ask GStreamer for H.264.
#pragma once
#include <glib.h>
#include <string.h>

// One element with its settings, freed with g_free. `again` is for pictures that were encoded before:
// they get room to spare, or the second round could be seen.
//
// A fixed bitrate smudges text that scrolls fast, so x264 and OpenH264 keep a constant quality.
// Measured on made-up text; see PLAN.md.
static inline char *kliq_linux_encoder(const char *name, uint32_t w, uint32_t h, bool again) {
    uint32_t kbits = MAX((uint32_t)((double)w * h * 1.6 / 1000), 1500u);  // what a fixed rate needs for slow text
    // Looking 64 pixels away for what has moved makes scrolling text ten times smaller. The limit is
    // for film over the whole screen, which would get too big and too slow; text doesn't reach it.
    if (strcmp(name, "x264enc") == 0)
        return g_strdup_printf("x264enc speed-preset=veryfast bframes=0 key-int-max=60 pass=qual quantizer=%d bitrate=%u vbv-buf-capacity=2000 option-string=me=umh:merange=64",
            again ? 18 : 20, MIN(kbits * (again ? 12u : 6u), 2048000u));
    // `screen` finds what has scrolled. It is slow, so a picture is made in four pieces at once.
    if (strcmp(name, "openh264enc") == 0)
        return g_strdup("openh264enc gop-size=60 usage-type=screen rate-control=off slice-mode=n-slices num-slices=4 multi-thread=4");
    // Which kinds of constant quality this one has depends on the graphics chip, so it keeps a rate.
    return g_strdup_printf("%s b-frames=0 key-int-max=60 bitrate=%u", name, kbits * (again ? 2 : 1));
}
