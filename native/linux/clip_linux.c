// Reads finished recordings and saves parts of them.
#include "kliq_linux.h"

// To be written.
uint32_t kliq_clip_can(void) { return 0; }
void kliq_clip_open(const uint8_t *path, size_t len) { kliq_linux_push(KLIQ_EVENT_CLIP, KLIQ_CLIP_BROKEN, kliq_now_ns()); }
uint32_t kliq_clip_info(KliqClip *out) { return 0; }
void kliq_clip_want(uint32_t slot, uint64_t ms, uint32_t max_w, uint32_t max_h) {}
uint32_t kliq_clip_picture_info(KliqClipPicture *out) { return 0; }
size_t kliq_clip_picture(uint8_t *out, size_t cap) { return 0; }
uint32_t kliq_clip_save(const KliqClipSave *what, const uint8_t *path, size_t len) { return 0; }
uint32_t kliq_clip_progress(void) { return 0; }
void kliq_clip_cancel(void) {}
void kliq_clip_close(void) {}
