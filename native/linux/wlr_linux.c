// Reading displays straight from the compositor, on Wayland desktops that offer wlroots' screencopy
// protocol: Hyprland, Sway and others. The Screenshot portal packs every picture into a PNG file
// first, which takes most of a second on a large screen. The user's answer to the portal still
// decides: see kliq_capture.
#include "kliq_linux.h"
#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#define MAX_OUTPUTS 16u
#define WAIT_MS 1000

// The parts of version 1 of wlr-screencopy-unstable-v1 that Kliq uses, as wayland-scanner would
// write them down.
enum { MANAGER_CAPTURE_OUTPUT = 0, FRAME_COPY = 0, FRAME_DESTROY = 1, FRAME_FLAG_Y_INVERT = 1 };
static const struct wl_interface frame_interface;
static const struct wl_interface *const no_types[4] = { NULL };
static const struct wl_interface *const capture_types[] = { &frame_interface, NULL, &wl_output_interface };
static const struct wl_interface *const region_types[] = { &frame_interface, NULL, &wl_output_interface, NULL, NULL, NULL, NULL };
static const struct wl_interface *const copy_types[] = { &wl_buffer_interface };
static const struct wl_message manager_requests[] = {
    { "capture_output", "nio", (const struct wl_interface **)capture_types },
    { "capture_output_region", "nioiiii", (const struct wl_interface **)region_types },
    { "destroy", "", (const struct wl_interface **)no_types },
};
static const struct wl_interface manager_interface = { "zwlr_screencopy_manager_v1", 1, 3, manager_requests, 0, NULL };
static const struct wl_message frame_requests[] = {
    { "copy", "o", (const struct wl_interface **)copy_types },
    { "destroy", "", (const struct wl_interface **)no_types },
};
static const struct wl_message frame_events[] = {
    { "buffer", "uuuu", (const struct wl_interface **)no_types },
    { "flags", "u", (const struct wl_interface **)no_types },
    { "ready", "uuu", (const struct wl_interface **)no_types },
    { "failed", "", (const struct wl_interface **)no_types },
};
static const struct wl_interface frame_interface = { "zwlr_screencopy_frame_v1", 1, 2, frame_requests, 4, frame_events };
typedef struct FrameListener {
    void (*buffer)(void *, struct wl_proxy *, uint32_t format, uint32_t w, uint32_t h, uint32_t stride);
    void (*flags)(void *, struct wl_proxy *, uint32_t flags);
    void (*ready)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t);
    void (*failed)(void *, struct wl_proxy *);
} FrameListener;

typedef struct Output {
    struct wl_output *proxy;
    char name[64];
    int32_t turned;
} Output;

typedef struct Desk {
    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_shm *shm;
    struct wl_proxy *manager;
    Output outputs[MAX_OUTPUTS];
    uint32_t count;
} Desk;

typedef struct Shot {
    Desk *desk;
    struct wl_proxy *frame;
    struct wl_buffer *buffer;
    uint8_t *mem;
    uint32_t format, w, h, stride, flags;
    bool done, failed;
} Shot;

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

// Handles events until `*left` is 0. A compositor that says nothing must not hold Kliq up.
static bool settle(struct wl_display *d, const uint32_t *left) {
    int64_t end = now_ms() + WAIT_MS;
    while (*left > 0) {
        if (wl_display_prepare_read(d) != 0) {
            if (wl_display_dispatch_pending(d) < 0) return false;
            continue;
        }
        wl_display_flush(d);
        struct pollfd p = { .fd = wl_display_get_fd(d), .events = POLLIN };
        int64_t rest = end - now_ms();
        int got = rest > 0 ? poll(&p, 1, (int)rest) : 0;
        if (got <= 0) {
            wl_display_cancel_read(d);
            if (got < 0 && errno == EINTR) continue;
            return false;
        }
        if (wl_display_read_events(d) < 0 || wl_display_dispatch_pending(d) < 0) return false;
    }
    return true;
}

static void on_done(void *data, struct wl_callback *c, uint32_t serial) {
    (void)c; (void)serial;
    *(uint32_t *)data = 0;
}
static const struct wl_callback_listener done_listener = { on_done };

static bool round_trip(struct wl_display *d) {
    uint32_t left = 1;
    struct wl_callback *c = wl_display_sync(d);
    if (!c) return false;
    wl_callback_add_listener(c, &done_listener, &left);
    bool ok = settle(d, &left);
    wl_callback_destroy(c);
    return ok;
}

static void on_geometry(void *data, struct wl_output *o, int32_t x, int32_t y, int32_t w, int32_t h, int32_t sub, const char *make, const char *model, int32_t turned) {
    (void)o; (void)x; (void)y; (void)w; (void)h; (void)sub; (void)make; (void)model;
    ((Output *)data)->turned = turned;
}
static void on_mode(void *data, struct wl_output *o, uint32_t flags, int32_t w, int32_t h, int32_t hz) { (void)data; (void)o; (void)flags; (void)w; (void)h; (void)hz; }
static void on_output_done(void *data, struct wl_output *o) { (void)data; (void)o; }
static void on_scale(void *data, struct wl_output *o, int32_t k) { (void)data; (void)o; (void)k; }
static void on_name(void *data, struct wl_output *o, const char *name) {
    (void)o;
    Output *out = data;
    strncpy(out->name, name, sizeof out->name - 1);
}
static void on_description(void *data, struct wl_output *o, const char *text) { (void)data; (void)o; (void)text; }
static const struct wl_output_listener output_listener = { on_geometry, on_mode, on_output_done, on_scale, on_name, on_description };

static void on_global(void *data, struct wl_registry *r, uint32_t id, const char *iface, uint32_t version) {
    Desk *d = data;
    if (strcmp(iface, "wl_shm") == 0 && !d->shm) d->shm = wl_registry_bind(r, id, &wl_shm_interface, 1);
    else if (strcmp(iface, manager_interface.name) == 0 && !d->manager) d->manager = wl_registry_bind(r, id, &manager_interface, 1);
    else if (strcmp(iface, "wl_output") == 0 && version >= 4 && d->count < MAX_OUTPUTS) {  // 4 tells the name
        Output *o = &d->outputs[d->count++];
        o->proxy = wl_registry_bind(r, id, &wl_output_interface, 4);
        wl_output_add_listener(o->proxy, &output_listener, o);
    }
}
static void on_global_remove(void *data, struct wl_registry *r, uint32_t id) { (void)data; (void)r; (void)id; }
static const struct wl_registry_listener registry_listener = { on_global, on_global_remove };

static void on_buffer(void *data, struct wl_proxy *frame, uint32_t format, uint32_t w, uint32_t h, uint32_t stride) {
    Shot *s = data;
    bool known = format == WL_SHM_FORMAT_XRGB8888 || format == WL_SHM_FORMAT_ARGB8888 || format == WL_SHM_FORMAT_XBGR8888 || format == WL_SHM_FORMAT_ABGR8888;
    if (s->mem || !known || w == 0 || h == 0 || w > 32768 || h > 32768 || stride < w * 4 || stride > w * 8) {
        s->failed = true;
        return;
    }
    size_t size = (size_t)stride * h;
    int fd = memfd_create("kliq", MFD_CLOEXEC);
    if (fd < 0 || size > INT32_MAX || ftruncate(fd, (off_t)size) != 0) {
        if (fd >= 0) close(fd);
        s->failed = true;
        return;
    }
    void *mem = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mem == MAP_FAILED) {
        close(fd);
        s->failed = true;
        return;
    }
    s->mem = mem;
    s->format = format;
    s->w = w;
    s->h = h;
    s->stride = stride;
    struct wl_shm_pool *pool = wl_shm_create_pool(s->desk->shm, fd, (int32_t)size);
    s->buffer = wl_shm_pool_create_buffer(pool, 0, (int32_t)w, (int32_t)h, (int32_t)stride, format);
    wl_shm_pool_destroy(pool);
    close(fd);
    wl_proxy_marshal(frame, FRAME_COPY, s->buffer);
}
static void on_flags(void *data, struct wl_proxy *frame, uint32_t flags) { (void)frame; ((Shot *)data)->flags = flags; }
static void on_ready(void *data, struct wl_proxy *frame, uint32_t a, uint32_t b, uint32_t c) { (void)frame; (void)a; (void)b; (void)c; ((Shot *)data)->done = true; }
static void on_failed(void *data, struct wl_proxy *frame) { (void)frame; ((Shot *)data)->failed = true; }
static const FrameListener frame_listener = { on_buffer, on_flags, on_ready, on_failed };

static uint8_t *to_rgba(const Shot *s) {
    uint8_t *out = malloc((size_t)s->w * s->h * 4);
    if (!out) return NULL;
    bool red_low = s->format == WL_SHM_FORMAT_XBGR8888 || s->format == WL_SHM_FORMAT_ABGR8888;
    for (uint32_t y = 0; y < s->h; y++) {
        const uint8_t *from = s->mem + (size_t)(s->flags & FRAME_FLAG_Y_INVERT ? s->h - 1 - y : y) * s->stride;
        uint8_t *to = out + (size_t)y * s->w * 4;
        for (uint32_t x = 0; x < s->w; x++, from += 4, to += 4) {
            to[0] = from[red_low ? 0 : 2];
            to[1] = from[1];
            to[2] = from[red_low ? 2 : 0];
            to[3] = 255;
        }
    }
    return out;
}

static bool take(Desk *d, const char *const *names, KliqPicture *out, uint32_t count) {
    d->display = wl_display_connect(kliq_linux_wayland_address());
    if (!d->display) return false;
    d->registry = wl_display_get_registry(d->display);
    wl_registry_add_listener(d->registry, &registry_listener, d);
    // The first round lists what there is, the second one brings the displays' names.
    if (!round_trip(d->display) || !d->manager || !d->shm || !round_trip(d->display)) return false;

    Shot shots[MAX_OUTPUTS] = { 0 };
    bool ok = true;
    // All are asked for at once, so they show one moment.
    for (uint32_t i = 0; i < count && ok; i++) {
        const Output *o = NULL;
        for (uint32_t k = 0; k < d->count; k++) if (strcmp(d->outputs[k].name, names[i]) == 0) o = &d->outputs[k];
        // A turned display comes unturned; the portal sorts that out.
        if (!o || o->turned != WL_OUTPUT_TRANSFORM_NORMAL) {
            ok = false;
            break;
        }
        shots[i].desk = d;
        shots[i].frame = wl_proxy_marshal_constructor(d->manager, MANAGER_CAPTURE_OUTPUT, &frame_interface, NULL, 0, o->proxy);
        if (!shots[i].frame) ok = false;
        else wl_proxy_add_listener(shots[i].frame, (void (**)(void))(uintptr_t)&frame_listener, &shots[i]);
    }
    int64_t end = now_ms() + WAIT_MS;
    for (uint32_t i = 0; i < count && ok;) {
        if (shots[i].failed || now_ms() > end) ok = false;
        else if (shots[i].done) i++;
        else ok = round_trip(d->display);
    }
    for (uint32_t i = 0; i < count; i++) {
        Shot *s = &shots[i];
        if (ok) {
            out[i] = (KliqPicture){ .w = s->w, .h = s->h, .rgba = to_rgba(s) };
            if (!out[i].rgba) ok = false;
        }
        if (s->buffer) wl_buffer_destroy(s->buffer);
        if (s->mem) munmap(s->mem, (size_t)s->stride * s->h);
        if (s->frame) {
            wl_proxy_marshal(s->frame, FRAME_DESTROY);
            wl_proxy_destroy(s->frame);
        }
    }
    return ok;
}

bool kliq_wlr_capture(const char *const *names, KliqPicture *out, uint32_t count) {
    if (count == 0 || count > MAX_OUTPUTS) return false;
    for (uint32_t i = 0; i < count; i++) out[i] = (KliqPicture){ 0 };
    Desk d = { 0 };
    bool ok = take(&d, names, out, count);
    if (!ok) {
        for (uint32_t i = 0; i < count; i++) {
            free(out[i].rgba);
            out[i].rgba = NULL;
        }
    }
    for (uint32_t i = 0; i < d.count; i++) wl_proxy_destroy((struct wl_proxy *)d.outputs[i].proxy);
    if (d.manager) wl_proxy_destroy(d.manager);
    if (d.shm) wl_shm_destroy(d.shm);
    if (d.registry) wl_registry_destroy(d.registry);
    if (d.display) wl_display_disconnect(d.display);
    return ok;
}
