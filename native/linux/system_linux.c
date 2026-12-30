// Events, X11 hotkeys, the clipboard, folders and starting at login.
//
// Kliq has its own X11 connection next to the toolkit's. One thread waits on it for hotkeys,
// display changes and programs that paste what Kliq copied.
#include "kliq_linux.h"
#include <dlfcn.h>
#include <glib.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>
#include <xcb/randr.h>

// Events

#define QUEUE_CAP 64u
static KliqEvent g_queue[QUEUE_CAP];
static uint32_t g_head, g_count;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_wake = -1;

uint64_t kliq_now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

void kliq_linux_push(uint32_t kind, uint32_t id, uint64_t t_ns) {
    pthread_mutex_lock(&g_mu);
    if (g_count < QUEUE_CAP) {
        g_queue[(g_head + g_count) % QUEUE_CAP] = (KliqEvent){ .kind = kind, .id = id, .t_ns = t_ns };
        g_count++;
    }
    pthread_mutex_unlock(&g_mu);
    uint64_t one = 1;
    if (g_wake >= 0 && write(g_wake, &one, sizeof one) < 0) return;  // full means already awake
}

uint32_t kliq_next_event(KliqEvent *out) {
    pthread_mutex_lock(&g_mu);
    bool got = g_count > 0 && out;
    if (got) {
        *out = g_queue[g_head];
        g_head = (g_head + 1) % QUEUE_CAP;
        g_count--;
    }
    pthread_mutex_unlock(&g_mu);
    return got ? 1u : 0u;
}

int32_t kliq_wake_fd(void) { return g_wake; }
void kliq_wake_drain(void) {
    uint64_t n;
    if (g_wake >= 0 && read(g_wake, &n, sizeof n) < 0) return;  // nothing was waiting
}

// Text

size_t kliq_linux_copy_text(const char *s, uint8_t *out, size_t cap) {
    size_t n = s ? strlen(s) : 0;
    if (out && n > 0 && n <= cap) memcpy(out, s, n);
    return n;
}

char *kliq_linux_text(const uint8_t *bytes, size_t len) {
    char *s = malloc(len + 1);
    if (!s) return NULL;
    if (len > 0) memcpy(s, bytes, len);
    s[len] = 0;
    return s;
}

// X11

static xcb_connection_t *g_x;
static xcb_screen_t *g_screen;
static xcb_window_t g_owner;  // hidden; holds the clipboard
static bool g_wayland;
static char *g_wayland_address;  // the toolkit must not see it, wlr_linux.c needs it

xcb_connection_t *kliq_linux_x(void) { return g_x; }
xcb_window_t kliq_linux_root(void) { return g_screen ? g_screen->root : XCB_NONE; }
bool kliq_linux_wayland(void) { return g_wayland; }
const char *kliq_linux_wayland_address(void) { return g_wayland_address; }

xcb_atom_t kliq_linux_atom(const char *name) {
    // Asking costs a round trip and the answer never changes.
    static struct { char name[40]; xcb_atom_t atom; } known[48];
    static uint32_t count;
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu);
    xcb_atom_t atom = XCB_ATOM_NONE;
    for (uint32_t i = 0; i < count && atom == XCB_ATOM_NONE; i++) if (strcmp(known[i].name, name) == 0) atom = known[i].atom;
    if (atom == XCB_ATOM_NONE) {
        xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(g_x, xcb_intern_atom(g_x, 0, (uint16_t)strlen(name), name), NULL);
        if (r) atom = r->atom;
        free(r);
        if (atom != XCB_ATOM_NONE && count < 48 && strlen(name) < 40) {
            strcpy(known[count].name, name);
            known[count++].atom = atom;
        }
    }
    pthread_mutex_unlock(&mu);
    return atom;
}

uint32_t kliq_linux_prop(xcb_window_t w, xcb_atom_t name, uint32_t *out, uint32_t cap) {
    xcb_get_property_reply_t *r = xcb_get_property_reply(g_x, xcb_get_property(g_x, 0, w, name, XCB_ATOM_ANY, 0, cap), NULL);
    uint32_t n = r && r->format == 32 ? (uint32_t)xcb_get_property_value_length(r) / 4u : 0u;
    if (n > cap) n = cap;
    if (n > 0) memcpy(out, xcb_get_property_value(r), (size_t)n * 4);
    free(r);
    return n;
}

// Hotkeys

#define MAX_KEYS 16u
#define LOCK_COMBOS 4u
// Caps Lock and Num Lock must not get in the way, so every combination is grabbed.
static const uint16_t LOCKS[LOCK_COMBOS] = { 0, XCB_MOD_MASK_LOCK, XCB_MOD_MASK_2, XCB_MOD_MASK_LOCK | XCB_MOD_MASK_2 };
typedef struct Grab { uint32_t id; uint16_t mods; xcb_keycode_t code; bool on; } Grab;
static Grab g_grabs[MAX_KEYS];  // guarded by g_mu

static xcb_keycode_t keycode_of(uint32_t key) {
    uint32_t sym = key > 0x100u ? 0xffbeu + (key - 0x101u)          // XK_F1 and on
                 : key >= 'A' && key <= 'Z' ? key + ('a' - 'A') : key;  // letters are listed in lower case
    const xcb_setup_t *setup = xcb_get_setup(g_x);
    uint8_t first = setup->min_keycode, count = (uint8_t)(setup->max_keycode - setup->min_keycode + 1);
    xcb_get_keyboard_mapping_reply_t *r = xcb_get_keyboard_mapping_reply(g_x, xcb_get_keyboard_mapping(g_x, first, count), NULL);
    if (!r) return 0;
    const xcb_keysym_t *syms = xcb_get_keyboard_mapping_keysyms(r);
    xcb_keycode_t found = 0;
    // The plain level first, then the shifted one: French keyboards have their digits there.
    for (uint32_t level = 0; level < 2 && level < r->keysyms_per_keycode && !found; level++)
        for (uint32_t i = 0; i < count && !found; i++)
            if (syms[i * r->keysyms_per_keycode + level] == sym) found = (xcb_keycode_t)(first + i);
    free(r);
    return found;
}

static uint16_t x_mods(uint32_t mods) {
    uint16_t m = 0;
    if (mods & KLIQ_MOD_CMD) m |= XCB_MOD_MASK_4;
    if (mods & KLIQ_MOD_SHIFT) m |= XCB_MOD_MASK_SHIFT;
    if (mods & KLIQ_MOD_ALT) m |= XCB_MOD_MASK_1;
    if (mods & KLIQ_MOD_CTRL) m |= XCB_MOD_MASK_CONTROL;
    return m;
}

static void ungrab(const Grab *g) {
    for (uint32_t i = 0; i < LOCK_COMBOS; i++) xcb_ungrab_key(g_x, g->code, g_screen->root, (uint16_t)(g->mods | LOCKS[i]));
}

void kliq_hotkey_clear(uint32_t id) {
    if (!g_x) return;
    if (g_wayland) {
        kliq_bus_shortcut(id, 0, 0);
        return;
    }
    pthread_mutex_lock(&g_mu);
    Grab old = { 0 };
    for (uint32_t i = 0; i < MAX_KEYS; i++) {
        if (!g_grabs[i].on || g_grabs[i].id != id) continue;
        old = g_grabs[i];
        g_grabs[i].on = false;
    }
    pthread_mutex_unlock(&g_mu);
    if (old.on) {
        ungrab(&old);
        xcb_flush(g_x);
    }
}

// Hyprland knows the shortcuts by name and leaves the keys to its own settings.
uint32_t kliq_hotkeys_elsewhere(void) {
    const char *desktop = getenv("XDG_CURRENT_DESKTOP");
    return g_wayland && desktop && strstr(desktop, "Hyprland") ? 1u : 0u;
}

uint32_t kliq_hotkey_set(uint32_t id, uint32_t key, uint32_t mods) {
    if (!g_x) return 0;
    kliq_hotkey_clear(id);
    if (g_wayland) {
        if (!kliq_bus_has_shortcuts()) return 0;
        kliq_bus_shortcut(id, key, mods);
        return 1;
    }
    Grab g = { .id = id, .mods = x_mods(mods), .code = keycode_of(key), .on = true };
    if (g.code == 0) return 0;
    bool ok = true;
    for (uint32_t i = 0; i < LOCK_COMBOS; i++) {
        xcb_generic_error_t *err = xcb_request_check(g_x, xcb_grab_key_checked(g_x, 0, g_screen->root, (uint16_t)(g.mods | LOCKS[i]),
            g.code, XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC));
        if (err) ok = false;  // another program has it
        free(err);
    }
    bool kept = false;
    pthread_mutex_lock(&g_mu);
    for (uint32_t i = 0; i < MAX_KEYS && ok && !kept; i++) {
        if (g_grabs[i].on) continue;
        g_grabs[i] = g;
        kept = true;
    }
    pthread_mutex_unlock(&g_mu);
    if (!kept) ungrab(&g);
    xcb_flush(g_x);
    return kept ? 1u : 0u;
}

// A key held down repeats as a release and a press at the same instant; only a real press counts.
static void on_key(const xcb_key_press_event_t *e, bool down) {
    static xcb_keycode_t last;
    static xcb_timestamp_t released;
    if (!down) {
        last = e->detail;
        released = e->time;
        return;
    }
    if (last == e->detail && e->time - released < 3u) return;
    uint16_t mods = e->state & (XCB_MOD_MASK_SHIFT | XCB_MOD_MASK_CONTROL | XCB_MOD_MASK_1 | XCB_MOD_MASK_4);
    pthread_mutex_lock(&g_mu);
    int64_t id = -1;
    for (uint32_t i = 0; i < MAX_KEYS; i++) if (g_grabs[i].on && g_grabs[i].code == e->detail && g_grabs[i].mods == mods) id = g_grabs[i].id;
    pthread_mutex_unlock(&g_mu);
    if (id >= 0) kliq_linux_push(KLIQ_EVENT_HOTKEY, (uint32_t)id, kliq_now_ns());
}

// Clipboard. X11 has no store: Kliq keeps the bytes and hands them to whoever asks.

typedef struct Bytes { uint8_t *data; size_t len; } Bytes;

// A file being dragged into another program, with the XDND messages every X11 toolkit speaks.
// Kliq can't take the pointer from its own window, which holds it while the button is down, so a
// thread watches where it goes. All of this is guarded by g_mu.
typedef struct Drag { char *uri; xcb_window_t over; uint32_t version; bool asked, wanted; } Drag;
static Drag g_drag;
static bool g_dragging;
typedef enum Clip { CLIP_TEXT, CLIP_PNG, CLIP_FILE } Clip;
static Bytes g_clip;  // guarded by g_mu, like g_clip_is; for a file its address
static Clip g_clip_is;

// Data too long for one property goes in pieces: the reader deletes each before the next comes.
typedef struct Transfer { xcb_window_t to; xcb_atom_t prop, type; Bytes all; size_t sent; bool on; } Transfer;
static Transfer g_transfers[4];  // only the X11 thread touches these
#define PIECE 65536u

static Bytes clip_copy(Clip *is) {
    pthread_mutex_lock(&g_mu);
    Bytes b = { .data = g_clip.len ? malloc(g_clip.len) : NULL, .len = g_clip.len };
    if (b.data) memcpy(b.data, g_clip.data, b.len);
    else b.len = 0;
    *is = g_clip_is;
    pthread_mutex_unlock(&g_mu);
    return b;
}

static bool give_drag(const xcb_selection_request_event_t *e, xcb_atom_t prop) {
    xcb_atom_t targets = kliq_linux_atom("TARGETS"), uris = kliq_linux_atom("text/uri-list");
    if (e->target == targets) {
        xcb_atom_t can[2] = { targets, uris };
        xcb_change_property(g_x, XCB_PROP_MODE_REPLACE, e->requestor, prop, XCB_ATOM_ATOM, 32, 2, can);
        return true;
    }
    if (e->target != uris) return false;
    pthread_mutex_lock(&g_mu);
    char *uri = g_drag.uri ? strdup(g_drag.uri) : NULL;
    pthread_mutex_unlock(&g_mu);
    if (!uri) return false;
    xcb_change_property(g_x, XCB_PROP_MODE_REPLACE, e->requestor, prop, uris, 8, (uint32_t)strlen(uri), uri);
    free(uri);
    return true;
}

// A copied file, as a list of addresses and in the form that file managers paste.
static bool give_file(const xcb_selection_request_event_t *e, xcb_atom_t prop) {
    xcb_atom_t targets = kliq_linux_atom("TARGETS"), uris = kliq_linux_atom("text/uri-list"), files = kliq_linux_atom("x-special/gnome-copied-files");
    if (e->target == targets) {
        xcb_atom_t can[3] = { targets, uris, files };
        xcb_change_property(g_x, XCB_PROP_MODE_REPLACE, e->requestor, prop, XCB_ATOM_ATOM, 32, 3, can);
        return true;
    }
    if (e->target != uris && e->target != files) return false;
    Clip is;
    Bytes b = clip_copy(&is);
    char *text = b.data && is == CLIP_FILE ? malloc(b.len + 8) : NULL;
    if (text) {
        int n = sprintf(text, e->target == uris ? "%.*s\r\n" : "copy\n%.*s", (int)b.len, (const char *)b.data);
        xcb_change_property(g_x, XCB_PROP_MODE_REPLACE, e->requestor, prop, e->target, 8, (uint32_t)n, text);
    }
    bool ok = text != NULL;
    free(b.data);
    free(text);
    return ok;
}

static bool give(const xcb_selection_request_event_t *e, xcb_atom_t prop) {
    if (e->selection == kliq_linux_atom("XdndSelection")) return give_drag(e, prop);
    Clip is;
    Bytes b = clip_copy(&is);
    if (is == CLIP_FILE) { free(b.data); return give_file(e, prop); }
    bool png = is == CLIP_PNG;
    xcb_atom_t targets = kliq_linux_atom("TARGETS"), utf8 = kliq_linux_atom("UTF8_STRING");
    xcb_atom_t plain = kliq_linux_atom("text/plain;charset=utf-8"), image = kliq_linux_atom("image/png");
    bool ok = false;
    if (e->target == targets) {
        xcb_atom_t can[3] = { targets, png ? image : utf8, plain };
        xcb_change_property(g_x, XCB_PROP_MODE_REPLACE, e->requestor, prop, XCB_ATOM_ATOM, 32, png ? 2 : 3, can);
        ok = true;
    } else if (b.data && (png ? e->target == image : e->target == utf8 || e->target == plain)) {
        if (b.len <= PIECE) {
            xcb_change_property(g_x, XCB_PROP_MODE_REPLACE, e->requestor, prop, e->target, 8, (uint32_t)b.len, b.data);
            ok = true;
        } else {
            for (int i = 0; i < 4 && !ok; i++) {
                if (g_transfers[i].on) continue;
                const uint32_t mask = XCB_EVENT_MASK_PROPERTY_CHANGE | XCB_EVENT_MASK_STRUCTURE_NOTIFY, size = (uint32_t)b.len;
                g_transfers[i] = (Transfer){ .to = e->requestor, .prop = prop, .type = e->target, .all = b, .on = true };
                xcb_change_window_attributes(g_x, e->requestor, XCB_CW_EVENT_MASK, &mask);
                xcb_change_property(g_x, XCB_PROP_MODE_REPLACE, e->requestor, prop, kliq_linux_atom("INCR"), 32, 1, &size);
                b.data = NULL;  // the transfer has it now
                ok = true;
            }
        }
    }
    free(b.data);
    return ok;
}

static void on_request(const xcb_selection_request_event_t *e) {
    xcb_atom_t prop = e->property != XCB_ATOM_NONE ? e->property : e->target;
    bool ok = give(e, prop);
    _Alignas(32) uint8_t raw[32] = { 0 };  // events are always sent as 32 bytes
    xcb_selection_notify_event_t n = { .response_type = XCB_SELECTION_NOTIFY, .time = e->time, .requestor = e->requestor,
        .selection = e->selection, .target = e->target, .property = ok ? prop : XCB_ATOM_NONE };
    memcpy(raw, &n, sizeof n);
    xcb_send_event(g_x, 0, e->requestor, XCB_EVENT_MASK_NO_EVENT, (const char *)raw);
    xcb_flush(g_x);
}

static void end_transfer(Transfer *t) {
    free(t->all.data);
    *t = (Transfer){ 0 };
}

static void on_property(const xcb_property_notify_event_t *e) {
    if (e->state != XCB_PROPERTY_DELETE) return;
    for (int i = 0; i < 4; i++) {
        Transfer *t = &g_transfers[i];
        if (!t->on || t->to != e->window || t->prop != e->atom) continue;
        size_t n = t->all.len - t->sent < PIECE ? t->all.len - t->sent : PIECE;
        xcb_change_property(g_x, XCB_PROP_MODE_REPLACE, t->to, t->prop, t->type, 8, (uint32_t)n, t->all.data + t->sent);
        xcb_flush(g_x);
        t->sent += n;
        if (n == 0) end_transfer(t);  // an empty piece is the end
        return;
    }
}

static uint32_t own_clipboard(const uint8_t *bytes, size_t len, Clip is) {
    if (!g_x || !bytes || len == 0 || len > UINT32_MAX) return 0;
    uint8_t *copy = malloc(len);
    if (!copy) return 0;
    memcpy(copy, bytes, len);
    pthread_mutex_lock(&g_mu);
    free(g_clip.data);
    g_clip = (Bytes){ copy, len };
    g_clip_is = is;
    pthread_mutex_unlock(&g_mu);
    xcb_atom_t clipboard = kliq_linux_atom("CLIPBOARD");
    xcb_set_selection_owner(g_x, g_owner, clipboard, XCB_CURRENT_TIME);
    xcb_get_selection_owner_reply_t *r = xcb_get_selection_owner_reply(g_x, xcb_get_selection_owner(g_x, clipboard), NULL);
    bool ok = r && r->owner == g_owner;
    free(r);
    return ok ? 1u : 0u;
}
uint32_t kliq_clipboard_png(const uint8_t *png, size_t len) { return own_clipboard(png, len, CLIP_PNG); }
uint32_t kliq_clipboard_text(const uint8_t *text, size_t len) { return own_clipboard(text, len, CLIP_TEXT); }
uint32_t kliq_clipboard_file(const uint8_t *path, size_t len) {
    char *name = kliq_linux_text(path, len), *uri = name && access(name, R_OK) == 0 ? g_filename_to_uri(name, NULL, NULL) : NULL;
    free(name);
    uint32_t ok = uri ? own_clipboard((const uint8_t *)uri, strlen(uri), CLIP_FILE) : 0;
    g_free(uri);
    return ok;
}

// Whether the program under the pointer would take the file.
static void on_message(const xcb_client_message_event_t *e) {
    if (e->type != kliq_linux_atom("XdndStatus")) return;
    pthread_mutex_lock(&g_mu);
    if (e->data.data32[0] == g_drag.over) {
        g_drag.asked = false;
        g_drag.wanted = (e->data.data32[1] & 1u) != 0;
    }
    pthread_mutex_unlock(&g_mu);
}

// The toolkit calls Kliq's bars and cards notifications. Hyprland sends clicks on those to whatever
// window was used last, so the buttons did nothing; on a dialog they work. It would also give a
// dialog the keyboard when it appears, so the window has to be there first. The windows that let
// clicks through are not in this list and stay as they are.
static const char *const g_clicked[] = { "Kliq preview", "Kliq recording", "Kliq status", "Kliq scrolling capture", "Kliq timer" };

static void *clicks_thread(void *arg) {
    xcb_window_t w = (xcb_window_t)(uintptr_t)arg;
    usleep(250000);
    uint32_t pid = 0;
    if (kliq_linux_prop(w, kliq_linux_atom("_NET_WM_PID"), &pid, 1) != 1 || pid != (uint32_t)getpid()) return NULL;
    xcb_get_property_reply_t *r = xcb_get_property_reply(g_x, xcb_get_property(g_x, 0, w, kliq_linux_atom("_NET_WM_NAME"), XCB_ATOM_ANY, 0, 64), NULL);
    size_t len = r ? (size_t)xcb_get_property_value_length(r) : 0;
    for (size_t i = 0; i < sizeof g_clicked / sizeof g_clicked[0]; i++) {
        if (len != strlen(g_clicked[i]) || memcmp(xcb_get_property_value(r), g_clicked[i], len) != 0) continue;
        xcb_atom_t dialog = kliq_linux_atom("_NET_WM_WINDOW_TYPE_DIALOG");
        xcb_change_property(g_x, XCB_PROP_MODE_REPLACE, w, kliq_linux_atom("_NET_WM_WINDOW_TYPE"), XCB_ATOM_ATOM, 32, 1, &dialog);
        xcb_flush(g_x);
    }
    free(r);
    return NULL;
}

static void *x_thread(void *arg) {
    (void)arg;
    const xcb_query_extension_reply_t *randr = xcb_get_extension_data(g_x, &xcb_randr_id);
    // Not poll(): replies read by the UI thread can bring events along that poll would never see.
    for (xcb_generic_event_t *e; (e = xcb_wait_for_event(g_x)); free(e)) {
        uint8_t kind = e->response_type & 0x7fu;
        switch (kind) {
        case XCB_KEY_PRESS: on_key((const xcb_key_press_event_t *)e, true); break;
        case XCB_KEY_RELEASE: on_key((const xcb_key_press_event_t *)e, false); break;
        case XCB_SELECTION_REQUEST: on_request((const xcb_selection_request_event_t *)e); break;
        case XCB_CLIENT_MESSAGE: on_message((const xcb_client_message_event_t *)e); break;
        case XCB_PROPERTY_NOTIFY: on_property((const xcb_property_notify_event_t *)e); break;
        case XCB_MAP_NOTIFY: {
            const xcb_map_notify_event_t *m = (const xcb_map_notify_event_t *)e;
            pthread_t t;
            if (m->override_redirect && pthread_create(&t, NULL, clicks_thread, (void *)(uintptr_t)m->window) == 0) pthread_detach(t);
            break;
        }
        case XCB_DESTROY_NOTIFY:
            for (int i = 0; i < 4; i++)
                if (g_transfers[i].on && g_transfers[i].to == ((const xcb_destroy_notify_event_t *)e)->window) end_transfer(&g_transfers[i]);
            break;
        default:
            if (randr && randr->present && kind == randr->first_event + XCB_RANDR_SCREEN_CHANGE_NOTIFY) kliq_linux_push(KLIQ_EVENT_DISPLAYS, 0, kliq_now_ns());
        }
    }
    return NULL;
}

// Start

// `kliq --do area` starts a capture, in the Kliq that is already running if there is one. It is
// for desktops without system-wide hotkeys for programs, whose own shortcut settings can run it.
static char *asked(void) {
    char *all = NULL, *out = NULL;
    gsize len = 0;
    if (!g_file_get_contents("/proc/self/cmdline", &all, &len, NULL)) return NULL;
    for (gsize i = 0; i < len; i += strlen(all + i) + 1)
        if (strcmp(all + i, "--do") == 0 && i + 5 < len) out = strdup(all + i + 5);
    g_free(all);
    return out;
}

int32_t kliq_start(void) {
    if (g_x) return KLIQ_OK;
    const char *type = getenv("XDG_SESSION_TYPE");
    g_wayland = getenv("WAYLAND_DISPLAY") || (type && strcmp(type, "wayland") == 0);
    // The toolkit prefers Wayland when it sees it; Kliq needs windows it can place.
    const char *address = getenv("WAYLAND_DISPLAY");
    if (address) g_wayland_address = strdup(address);
    if (getenv("DISPLAY")) unsetenv("WAYLAND_DISPLAY");
    g_wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);

    int number = 0;
    g_x = xcb_connect(NULL, &number);
    if (xcb_connection_has_error(g_x)) {
        xcb_disconnect(g_x);
        g_x = NULL;
        fprintf(stderr, "Kliq needs an X11 display. On Wayland, install or turn on XWayland.\n");
        return KLIQ_ERR_FAILED;
    }
    xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(g_x));
    for (int i = 0; i < number && it.rem > 1; i++) xcb_screen_next(&it);
    g_screen = it.data;
    g_owner = xcb_generate_id(g_x);
    xcb_create_window(g_x, XCB_COPY_FROM_PARENT, g_owner, g_screen->root, -10, -10, 1, 1, 0, XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT, 0, NULL);
    const xcb_query_extension_reply_t *randr = xcb_get_extension_data(g_x, &xcb_randr_id);
    if (randr && randr->present) {
        free(xcb_randr_query_version_reply(g_x, xcb_randr_query_version(g_x, 1, 5), NULL));
        xcb_randr_select_input(g_x, g_screen->root, XCB_RANDR_NOTIFY_MASK_SCREEN_CHANGE);
    }
    uint32_t mask = XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY;  // says when a window appears; see g_clicked
    if (g_wayland) xcb_change_window_attributes(g_x, g_screen->root, XCB_CW_EVENT_MASK, &mask);
    xcb_flush(g_x);

    char *ask = asked();
    bool first = kliq_bus_start(ask);
    free(ask);
    if (!first) return KLIQ_ERR_FAILED;
    pthread_t thread;
    if (pthread_create(&thread, NULL, x_thread, NULL) != 0) return KLIQ_ERR_FAILED;
    pthread_detach(thread);
    return KLIQ_OK;
}

// Folders

static size_t in_folder(const char *base, const char *name, uint8_t *out, size_t cap) {
    if (!base) return 0;
    char *path = g_build_filename(base, name, NULL);
    size_t n = kliq_linux_copy_text(path, out, cap);
    g_free(path);
    return n;
}
uint32_t kliq_lock_folder(const uint8_t *path, size_t len) { return 1; }
size_t kliq_config_dir(uint8_t *out, size_t cap) { return in_folder(g_get_user_config_dir(), "kliq", out, cap); }
size_t kliq_pictures_dir(uint8_t *out, size_t cap) {
    const char *pictures = g_get_user_special_dir(G_USER_DIRECTORY_PICTURES);
    return in_folder(pictures ? pictures : g_get_home_dir(), "Kliq", out, cap);
}

size_t kliq_file_stamp(uint8_t *out, size_t cap) {
    char buf[64];
    struct tm t;
    time_t now = time(NULL);
    if (!localtime_r(&now, &t) || strftime(buf, sizeof buf, "%Y-%m-%d at %H.%M.%S", &t) == 0) return 0;
    return kliq_linux_copy_text(buf, out, cap);
}

size_t kliq_time_text(uint64_t ms, uint8_t *out, size_t cap) {
    GDateTime *t = g_date_time_new_from_unix_local((gint64)(ms / 1000)), *now = g_date_time_new_now_local();
    size_t n = 0;
    if (t && now) {
        bool today = g_date_time_get_year(t) == g_date_time_get_year(now) && g_date_time_get_day_of_year(t) == g_date_time_get_day_of_year(now);
        char *s = g_date_time_format(t, today ? "%R" : "%x %R");
        n = kliq_linux_copy_text(s, out, cap);
        g_free(s);
    }
    if (t) g_date_time_unref(t);
    if (now) g_date_time_unref(now);
    return n;
}

size_t kliq_day_text(uint64_t ms, uint8_t *out, size_t cap) {
    GDateTime *t = g_date_time_new_from_unix_local((gint64)(ms / 1000)), *now = g_date_time_new_now_local();
    GDateTime *before = now ? g_date_time_add_days(now, -1) : NULL;
    size_t n = 0;
    if (t && before) {
        bool today = g_date_time_get_year(t) == g_date_time_get_year(now) && g_date_time_get_day_of_year(t) == g_date_time_get_day_of_year(now);
        bool yesterday = g_date_time_get_year(t) == g_date_time_get_year(before) && g_date_time_get_day_of_year(t) == g_date_time_get_day_of_year(before);
        char *s = g_date_time_format(t, today ? "Today" : yesterday ? "Yesterday" : "%a, %b %-e");
        n = kliq_linux_copy_text(s, out, cap);
        g_free(s);
    }
    if (t) g_date_time_unref(t);
    if (now) g_date_time_unref(now);
    if (before) g_date_time_unref(before);
    return n;
}

size_t kliq_clock_text(uint64_t ms, uint8_t *out, size_t cap) {
    GDateTime *t = g_date_time_new_from_unix_local((gint64)(ms / 1000));
    char *s = t ? g_date_time_format(t, "%R") : NULL;
    size_t n = s ? kliq_linux_copy_text(s, out, cap) : 0;
    g_free(s);
    if (t) g_date_time_unref(t);
    return n;
}

// Login item

static char *autostart_file(void) { return g_build_filename(g_get_user_config_dir(), "autostart", "app.kliq.Kliq.desktop", NULL); }

uint32_t kliq_login_item(void) {
    char *path = autostart_file();
    bool there = g_file_test(path, G_FILE_TEST_EXISTS);
    g_free(path);
    return there ? 1u : 0u;
}

uint32_t kliq_login_item_set(uint32_t on) {
    char *path = autostart_file();
    bool ok = false;
    if (!on) {
        ok = unlink(path) == 0 || !g_file_test(path, G_FILE_TEST_EXISTS);
    } else {
        // An AppImage runs from a temporary mount; the variable names the real file.
        const char *image = getenv("APPIMAGE");
        char *exe = image ? g_strdup(image) : g_file_read_link("/proc/self/exe", NULL);
        char *dir = g_path_get_dirname(path);
        if (exe && !strpbrk(exe, "\"`$\\%\n") && g_mkdir_with_parents(dir, 0700) == 0) {
            char *text = g_strdup_printf("[Desktop Entry]\nType=Application\nName=Kliq\nExec=\"%s\" --login\nX-GNOME-Autostart-enabled=true\n", exe);
            ok = g_file_set_contents(path, text, -1, NULL);
            g_free(text);
        }
        g_free(dir);
        g_free(exe);
    }
    g_free(path);
    return ok ? 1u : 0u;
}

// Windows

static xcb_window_t titled(xcb_window_t under, const char *title, size_t len, int depth) {
    xcb_get_property_reply_t *r = xcb_get_property_reply(g_x, xcb_get_property(g_x, 0, under, kliq_linux_atom("_NET_WM_NAME"),
        XCB_ATOM_ANY, 0, 64), NULL);
    bool same = r && (size_t)xcb_get_property_value_length(r) == len && memcmp(xcb_get_property_value(r), title, len) == 0;
    free(r);
    uint32_t pid = 0;
    if (same && kliq_linux_prop(under, kliq_linux_atom("_NET_WM_PID"), &pid, 1) == 1 && pid == (uint32_t)getpid()) return under;
    if (depth == 0) return XCB_NONE;
    xcb_query_tree_reply_t *t = xcb_query_tree_reply(g_x, xcb_query_tree(g_x, under), NULL);
    xcb_window_t found = XCB_NONE;
    if (t) {
        const xcb_window_t *kids = xcb_query_tree_children(t);
        for (int i = xcb_query_tree_children_length(t); i-- > 0 && found == XCB_NONE;) found = titled(kids[i], title, len, depth - 1);
    }
    free(t);
    return found;
}

static void tell_manager(xcb_window_t w, const char *type, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    xcb_client_message_event_t m = { .response_type = XCB_CLIENT_MESSAGE, .format = 32, .window = w, .type = kliq_linux_atom(type),
        .data.data32 = { a, b, c, d } };
    xcb_send_event(g_x, 0, g_screen->root, XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY, (const char *)&m);
}

// Hyprland hands the keyboard over before XWayland shows the window, and it gets lost: Escape would
// go nowhere. So this waits for the window and takes the keyboard when none of Kliq's have it.
static void *keyboard_thread(void *arg) {
    xcb_window_t w = (xcb_window_t)(uintptr_t)arg;
    for (int i = 0; i < 50; i++, usleep(20000)) {
        xcb_get_window_attributes_reply_t *a = xcb_get_window_attributes_reply(g_x, xcb_get_window_attributes(g_x, w), NULL);
        bool shown = a && a->map_state == XCB_MAP_STATE_VIEWABLE;
        free(a);
        if (!shown) continue;
        xcb_get_input_focus_reply_t *r = xcb_get_input_focus_reply(g_x, xcb_get_input_focus(g_x), NULL);
        uint32_t pid = 0;
        bool ours = r && r->focus > XCB_INPUT_FOCUS_POINTER_ROOT &&
            kliq_linux_prop(r->focus, kliq_linux_atom("_NET_WM_PID"), &pid, 1) == 1 && pid == (uint32_t)getpid();
        free(r);
        if (ours) continue;
        xcb_set_input_focus(g_x, XCB_INPUT_FOCUS_POINTER_ROOT, w, XCB_CURRENT_TIME);
        xcb_flush(g_x);
    }
    return NULL;
}

// The window manager covers panels and docks only for a full-screen window, and gives the keyboard
// to the one it is asked to activate. A tiling one would also move the user's windows to make room;
// it leaves them alone for a dialog, which it must know before the overlay appears.
static uint32_t raise_window(const uint8_t *title, size_t len, bool whole) {
    if (!g_x) return 0;
    xcb_window_t w = titled(g_screen->root, (const char *)title, len, 3);
    if (w == XCB_NONE) return 0;
    xcb_atom_t dialog = kliq_linux_atom("_NET_WM_WINDOW_TYPE_DIALOG");
    xcb_change_property(g_x, XCB_PROP_MODE_REPLACE, w, kliq_linux_atom("_NET_WM_WINDOW_TYPE"), XCB_ATOM_ATOM, 32, 1, &dialog);
    if (!whole) {
        // The panel draws its own edge. Flags 2: only the decorations are said, and there are none.
        const uint32_t bare[5] = { 2, 0, 0, 0, 0 };
        xcb_atom_t hints = kliq_linux_atom("_MOTIF_WM_HINTS");
        xcb_change_property(g_x, XCB_PROP_MODE_REPLACE, w, hints, hints, 32, 5, bare);
        tell_manager(w, "_NET_WM_STATE", 1, kliq_linux_atom("_NET_WM_STATE_SKIP_TASKBAR"), kliq_linux_atom("_NET_WM_STATE_SKIP_PAGER"), 1);
    }
    tell_manager(w, "_NET_WM_STATE", 1, kliq_linux_atom("_NET_WM_STATE_ABOVE"), whole ? kliq_linux_atom("_NET_WM_STATE_FULLSCREEN") : 0, 1);
    tell_manager(w, "_NET_ACTIVE_WINDOW", 2, XCB_CURRENT_TIME, 0, 0);
    xcb_flush(g_x);
    pthread_t t;
    if (g_wayland && pthread_create(&t, NULL, keyboard_thread, (void *)(uintptr_t)w) == 0) pthread_detach(t);
    return 1;
}

uint32_t kliq_window_overlay(const uint8_t *title, size_t len) { return raise_window(title, len, true); }
uint32_t kliq_window_panel(const uint8_t *title, size_t len) { return raise_window(title, len, false); }

uint32_t kliq_window_keyboard(const uint8_t *title, size_t len) {
    if (!g_x) return 0;
    xcb_window_t w = titled(g_screen->root, (const char *)title, len, 3);
    xcb_get_input_focus_reply_t *r = xcb_get_input_focus_reply(g_x, xcb_get_input_focus(g_x), NULL);
    bool here = r && w != XCB_NONE && r->focus == w;
    free(r);
    return here ? 1u : 0u;
}

void kliq_app_listed(uint32_t on) { (void)on; }  // docks list windows, not programs
void kliq_app_activate(void) {}  // the toolkit asks for the keyboard when it opens a window

// Dragging a file out

static void say_drag(xcb_window_t to, const char *type, uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    xcb_client_message_event_t m = { .response_type = XCB_CLIENT_MESSAGE, .format = 32, .window = to, .type = kliq_linux_atom(type),
        .data.data32 = { g_owner, a, b, c, d } };
    xcb_send_event(g_x, 0, to, XCB_EVENT_MASK_NO_EVENT, (const char *)&m);
}

// The window under the pointer that takes drops, with the version of XDND it speaks.
static xcb_window_t drop_window(xcb_window_t top, uint32_t *version) {
    xcb_atom_t aware = kliq_linux_atom("XdndAware");
    for (xcb_window_t w = top; w != XCB_NONE;) {
        if (kliq_linux_prop(w, aware, version, 1) == 1) return w;
        xcb_query_pointer_reply_t *p = xcb_query_pointer_reply(g_x, xcb_query_pointer(g_x, w), NULL);
        w = p ? p->child : XCB_NONE;
        free(p);
    }
    return XCB_NONE;
}

static void *drag_thread(void *arg) {
    (void)arg;
    xcb_atom_t uris = kliq_linux_atom("text/uri-list"), copy = kliq_linux_atom("XdndActionCopy");
    for (bool down = true; down; usleep(15000)) {
        xcb_query_pointer_reply_t *p = xcb_query_pointer_reply(g_x, xcb_query_pointer(g_x, g_screen->root), NULL);
        if (!p) break;
        down = (p->mask & XCB_BUTTON_MASK_1) != 0;
        uint32_t version = 0;
        xcb_window_t over = drop_window(p->child, &version);
        if (version > 5) version = 5;
        pthread_mutex_lock(&g_mu);
        Drag was = g_drag;
        if (down && over != was.over) g_drag = (Drag){ .uri = was.uri, .over = over, .version = version };
        bool ask = down && over != XCB_NONE && !g_drag.asked;
        if (ask) g_drag.asked = true;
        pthread_mutex_unlock(&g_mu);
        if (down && over != was.over) {
            if (was.over != XCB_NONE) say_drag(was.over, "XdndLeave", 0, 0, 0, 0);
            if (over != XCB_NONE) say_drag(over, "XdndEnter", version << 24, uris, 0, 0);
        }
        // One question at a time: the next goes out after the answer.
        if (ask) say_drag(over, "XdndPosition", 0, (uint32_t)(uint16_t)p->root_x << 16 | (uint16_t)p->root_y, XCB_CURRENT_TIME, copy);
        if (!down && was.over != XCB_NONE) say_drag(was.over, was.wanted ? "XdndDrop" : "XdndLeave", 0, XCB_CURRENT_TIME, 0, 0);
        xcb_flush(g_x);
        free(p);
    }
    // The address stays: the other program asks for it after the drop.
    pthread_mutex_lock(&g_mu);
    g_drag = (Drag){ .uri = g_drag.uri };
    g_dragging = false;
    pthread_mutex_unlock(&g_mu);
    return NULL;
}

uint32_t kliq_drag_file(const uint8_t *path, size_t len) {
    if (!g_x) return 0;
    char *name = kliq_linux_text(path, len), *uri = name ? g_filename_to_uri(name, NULL, NULL) : NULL;
    free(name);
    if (!uri) return 0;
    pthread_mutex_lock(&g_mu);
    bool busy = g_dragging;
    if (!busy) {
        free(g_drag.uri);
        g_drag = (Drag){ .uri = malloc(strlen(uri) + 3) };
        if (g_drag.uri) sprintf(g_drag.uri, "%s\r\n", uri);
        g_dragging = true;
    }
    pthread_mutex_unlock(&g_mu);
    g_free(uri);
    if (busy) return 0;
    xcb_set_selection_owner(g_x, g_owner, kliq_linux_atom("XdndSelection"), XCB_CURRENT_TIME);
    pthread_t thread;
    if (pthread_create(&thread, NULL, drag_thread, NULL) != 0) {
        pthread_mutex_lock(&g_mu);
        g_dragging = false;
        pthread_mutex_unlock(&g_mu);
        return 0;
    }
    pthread_detach(thread);
    return 1;
}

// Scrolling other apps, through the X server's test extension. Its library is on nearly every
// desktop, but Kliq starts without it.

typedef xcb_void_cookie_t (*FakeInput)(xcb_connection_t *, uint8_t, uint8_t, uint32_t, xcb_window_t, int16_t, int16_t, uint8_t);

// Pixels the pointer may wander before the user is taken to want it back.
#define POINTER_SLACK 60
// What programs scroll for one turn of the wheel, more or less.
#define NOTCH 100
static int32_t g_scroll_x, g_scroll_y, g_left_x, g_left_y;

static FakeInput fake_input(void) {
    static bool looked;
    static FakeInput found;
    if (!looked) {
        looked = true;
        void *lib = dlopen("libxcb-xtest.so.0", RTLD_NOW | RTLD_LOCAL);
        if (lib) found = (FakeInput)dlsym(lib, "xcb_test_fake_input");
    }
    return found;
}

uint32_t kliq_scroll_access(void) { return g_x && !kliq_linux_wayland() && fake_input() ? KLIQ_SCROLL_READY : KLIQ_SCROLL_NEVER; }
void kliq_scroll_ask(void) {}

void kliq_scroll_begin(uint32_t display, uint32_t x, uint32_t y) {
    int32_t left, top;
    uint32_t w, h;
    if (!g_x || !kliq_linux_monitor(display, &left, &top, &w, &h)) return;
    g_scroll_x = left + (int32_t)x;
    g_scroll_y = top + (int32_t)y;
    g_left_x = g_left_y = 0;
    xcb_warp_pointer(g_x, XCB_NONE, g_screen->root, 0, 0, 0, 0, (int16_t)g_scroll_x, (int16_t)g_scroll_y);
    xcb_flush(g_x);
}

// Turns the wheel for every whole notch in `left` and keeps the rest.
static void turn_wheel(int32_t *left, uint8_t back, uint8_t on) {
    while (abs(*left) >= NOTCH) {
        uint8_t button = *left > 0 ? on : back;
        fake_input()(g_x, XCB_BUTTON_PRESS, button, XCB_CURRENT_TIME, XCB_NONE, 0, 0, 0);
        fake_input()(g_x, XCB_BUTTON_RELEASE, button, XCB_CURRENT_TIME, XCB_NONE, 0, 0, 0);
        *left += *left > 0 ? -NOTCH : NOTCH;
    }
}

uint32_t kliq_scroll(int32_t dx, int32_t dy) {
    if (kliq_scroll_access() != KLIQ_SCROLL_READY) return 0;
    xcb_query_pointer_reply_t *p = xcb_query_pointer_reply(g_x, xcb_query_pointer(g_x, g_screen->root), NULL);
    bool here = p && abs(p->root_x - g_scroll_x) <= POINTER_SLACK && abs(p->root_y - g_scroll_y) <= POINTER_SLACK;
    free(p);
    if (!here) return 0;
    g_left_x += dx;
    g_left_y += dy;
    turn_wheel(&g_left_y, 4, 5);
    turn_wheel(&g_left_x, 6, 7);
    xcb_flush(g_x);
    return 1;
}
