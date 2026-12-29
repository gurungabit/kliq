// Shared by the Linux half of kliq_native.h.
//
// Kliq's windows are X11 windows on every Linux desktop, through XWayland on a Wayland one:
// Wayland has no way to place a window over a display or a pin at a point. What X11 can't do
// there, reading the screen and system-wide hotkeys, goes through the desktop's portals.
#pragma once
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdbool.h>
#include <xcb/xcb.h>
#include "kliq_native.h"

// Queues an event from any thread.
void kliq_linux_push(uint32_t kind, uint32_t id, uint64_t t_ns);
// Copies `s` into `out` when it fits and returns its full length.
size_t kliq_linux_copy_text(const char *s, uint8_t *out, size_t cap);
// The same bytes with a terminator; the caller frees it.
char *kliq_linux_text(const uint8_t *bytes, size_t len);

// The X11 connection and root window; NULL before kliq_start.
xcb_connection_t *kliq_linux_x(void);
xcb_window_t kliq_linux_root(void);
xcb_atom_t kliq_linux_atom(const char *name);
// A 32-bit property of `w` as up to `cap` values; returns how many there are, at most `cap`.
uint32_t kliq_linux_prop(xcb_window_t w, xcb_atom_t name, uint32_t *out, uint32_t cap);

// True in a Wayland session.
bool kliq_linux_wayland(void);

// A display's corner on the X11 desktop and its size in the pixels Kliq captures.
bool kliq_linux_monitor(uint32_t id, int32_t *left, int32_t *top, uint32_t *px_w, uint32_t *px_h);

// The desktop bus (bus_linux.c). `ask` is what this start was asked to do, or NULL. Returns false
// when another Kliq is running; that one then gets the request.
bool kliq_bus_start(const char *ask);
// A picture of all displays from the Screenshot portal, freed by the caller.
int32_t kliq_bus_screenshot(uint8_t **rgba, uint32_t *w, uint32_t *h);
// Asks the user for a screen to record. `fd` is the connection to PipeWire and `node` the stream on
// it; both live until the session is closed, which also frees its name.
bool kliq_bus_screencast(int *fd, uint32_t *node, char **session);
// Another connection for the same screen, without asking again. Returns -1 when that fails.
int kliq_bus_screencast_again(const char *session);
void kliq_bus_close_session(char *session);
// Keeps the computer and its screen from falling asleep.
typedef struct KliqAwake { uint32_t cookie; char *request; } KliqAwake;
KliqAwake kliq_bus_stay_awake(void);
void kliq_bus_may_sleep(KliqAwake *a);
// Global shortcuts through the portal; false when this desktop has none.
bool kliq_bus_has_shortcuts(void);
void kliq_bus_shortcut(uint32_t id, uint32_t key, uint32_t mods);  // key 0 clears
