// Shared by the Windows half of kliq_native.h.
#pragma once
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <windows.h>
#include <stdbool.h>
#include "kliq_native.h"

// Queues an event from any thread.
void kliq_win_push(uint32_t kind, uint32_t id, uint64_t t_ns);
// UTF-8 to UTF-16 with a terminator; the caller frees it. NULL when it isn't valid UTF-8.
wchar_t *kliq_win_wide(const uint8_t *bytes, size_t len);
// The same for a path, with backslashes.
wchar_t *kliq_win_wide_path(const uint8_t *bytes, size_t len);
// Copies `s` as UTF-8 into `out` when it fits and returns its full length.
size_t kliq_win_copy_text(const wchar_t *s, uint8_t *out, size_t cap);
// The same for a path, with forward slashes, which Windows accepts everywhere Kliq uses them.
size_t kliq_win_copy_path(const wchar_t *s, uint8_t *out, size_t cap);
// The place of a display on the desktop; false when it isn't there any more.
bool kliq_win_monitor(uint32_t id, RECT *px);
// The visible frame of a window.
bool kliq_win_window_rect(HWND hwnd, RECT *r);
// Keeps all of Kliq's windows out of every capture, also those that open later, or stops that.
void kliq_win_leave_out_own(bool on);
// The hidden window whose thread owns the hotkeys and the tray icon.
HWND kliq_win_host(void);
// Newer versions (update_win.c). A Kliq that takes over from an older one waits for it to end, and
// takes away what is left of it.
void kliq_win_await_last(void);
void kliq_win_updated(void);
