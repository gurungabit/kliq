// Writes an animated GIF, for all systems. Not safe to use from two threads at once.
#ifndef KLIQ_GIF_H
#define KLIQ_GIF_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef struct KliqGif KliqGif;
// Starts a GIF of `w` by `h` pixels, at most 65535 each, that repeats forever. `file` is open for
// writing in binary and stays the caller's to close. NULL when that fails.
KliqGif *kliq_gif_open(FILE *file, uint32_t w, uint32_t h);
// Adds the picture that shows from `ms` on, counted from the start; times go up. `rgba` is tightly
// packed and taken as opaque. False when writing failed; every later call then fails too.
bool kliq_gif_add(KliqGif *g, const uint8_t *rgba, uint64_t ms);
// Ends the last picture at `ms`, completes the file and frees `g`. False when any write failed.
bool kliq_gif_close(KliqGif *g, uint64_t ms);
#endif
