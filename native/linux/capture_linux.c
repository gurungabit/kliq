// Displays, windows and screen capture on Linux: X11 directly, or the Screenshot portal and the
// compositor in a Wayland session, where X11 only sees its own windows.
#include "kliq_linux.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <xcb/composite.h>
#include <xcb/randr.h>
#include <xcb/shm.h>

#define MAX_FRAMES 16u

typedef struct Monitor {
    uint32_t id;
    int32_t x, y;
    uint32_t w, h;
    bool primary;
} Monitor;
typedef struct MonitorList { Monitor items[MAX_FRAMES]; uint32_t count; } MonitorList;

typedef struct Frame {
    uint32_t display, w, h;
    uint8_t *rgba;
} Frame;
static Frame g_frames[MAX_FRAMES];
static uint32_t g_frame_count;

// Pixels in a portal picture per X11 unit: above 1 when the desktop scales X11 windows up.
static float g_ratio = 1.0f;

// The primary display comes first, as on the other platforms.
static MonitorList monitors(void) {
    MonitorList list = { 0 };
    xcb_connection_t *x = kliq_linux_x();
    if (!x) return list;
    xcb_randr_get_monitors_reply_t *r = xcb_randr_get_monitors_reply(x, xcb_randr_get_monitors(x, kliq_linux_root(), 1), NULL);
    if (r) {
        for (xcb_randr_monitor_info_iterator_t it = xcb_randr_get_monitors_monitors_iterator(r); it.rem > 0 && list.count < MAX_FRAMES; xcb_randr_monitor_info_next(&it)) {
            const xcb_randr_monitor_info_t *m = it.data;
            if (m->width == 0 || m->height == 0) continue;
            Monitor got = { .id = m->name, .x = m->x, .y = m->y, .w = m->width, .h = m->height, .primary = m->primary != 0 };
            uint32_t at = list.count++;
            if (got.primary && at > 0) {
                list.items[at] = list.items[0];
                at = 0;
            }
            list.items[at] = got;
        }
        free(r);
    }
    if (list.count == 0) {
        xcb_get_geometry_reply_t *g = xcb_get_geometry_reply(x, xcb_get_geometry(x, kliq_linux_root()), NULL);
        if (g) list.items[list.count++] = (Monitor){ .id = 1, .w = g->width, .h = g->height, .primary = true };
        free(g);
    }
    return list;
}

// The toolkit's own scale: the last Xft.dpi among the X resources, over 96, between 1 and 4.
static float ui_scale(void) {
    xcb_connection_t *x = kliq_linux_x();
    float scale = 1.0f;
    xcb_get_property_reply_t *r = xcb_get_property_reply(x,
        xcb_get_property(x, 0, kliq_linux_root(), XCB_ATOM_RESOURCE_MANAGER, XCB_ATOM_STRING, 0, 65536), NULL);
    if (!r) return scale;
    char *text = kliq_linux_text(xcb_get_property_value(r), (size_t)xcb_get_property_value_length(r));
    free(r);
    char *rest = text;
    for (char *line = text ? strsep(&rest, "\n") : NULL; line; line = strsep(&rest, "\n")) {
        if (strncmp(line, "Xft.dpi:", 8) != 0) continue;
        float got = strtof(line + 8, NULL) / 96.0f;
        scale = !isfinite(got) || got < 1.0f ? 1.0f : got > 4.0f ? 4.0f : got;
    }
    free(text);
    return scale;
}

bool kliq_linux_monitor(uint32_t id, int32_t *left, int32_t *top, uint32_t *px_w, uint32_t *px_h) {
    MonitorList list = monitors();
    for (uint32_t i = 0; i < list.count; i++) {
        const Monitor *m = &list.items[i];
        if (m->id != id) continue;
        *left = m->x;
        *top = m->y;
        *px_w = (uint32_t)lroundf((float)m->w * g_ratio);
        *px_h = (uint32_t)lroundf((float)m->h * g_ratio);
        return true;
    }
    return false;
}

size_t kliq_displays(KliqDisplay *out, size_t cap) {
    if (!kliq_linux_x()) return 0;
    MonitorList list = monitors();
    float k = ui_scale();
    xcb_query_pointer_reply_t *p = xcb_query_pointer_reply(kliq_linux_x(), xcb_query_pointer(kliq_linux_x(), kliq_linux_root()), NULL);
    for (uint32_t i = 0; i < list.count && i < cap; i++) {
        const Monitor *m = &list.items[i];
        bool here = p && p->root_x >= m->x && p->root_y >= m->y && p->root_x < m->x + (int32_t)m->w && p->root_y < m->y + (int32_t)m->h;
        out[i] = (KliqDisplay){
            .id = m->id,
            .flags = (m->primary ? KLIQ_DISPLAY_PRIMARY : 0u) | (here ? KLIQ_DISPLAY_POINTER : 0u),
            .x = (float)m->x / k,
            .y = (float)m->y / k,
            .w = (float)m->w / k,
            .h = (float)m->h / k,
            .panel_x = (float)m->x / k,
            .panel_y = (float)m->y / k,
            .scale = k * g_ratio,
            .px_w = (uint32_t)lroundf((float)m->w * g_ratio),
            .px_h = (uint32_t)lroundf((float)m->h * g_ratio),
        };
    }
    free(p);
    return list.count;
}

// Windows

// The window manager's frame around `w`: its ancestor directly under the root.
static xcb_window_t frame_of(xcb_window_t w) {
    xcb_connection_t *x = kliq_linux_x();
    for (int depth = 0; depth < 16; depth++) {
        xcb_query_tree_reply_t *t = xcb_query_tree_reply(x, xcb_query_tree(x, w), NULL);
        if (!t) return XCB_NONE;
        xcb_window_t parent = t->parent, root = t->root;
        free(t);
        if (parent == root || parent == XCB_NONE) return w;
        w = parent;
    }
    return XCB_NONE;
}

typedef struct Box { int32_t x, y, w, h; } Box;

// Where a window's visible part is inside its frame: GTK draws its shadow into the window itself.
static bool visible_part(xcb_window_t client, xcb_window_t frame, Box *at, Box *inside) {
    xcb_connection_t *x = kliq_linux_x();
    xcb_get_geometry_reply_t *g = xcb_get_geometry_reply(x, xcb_get_geometry(x, frame), NULL);
    if (!g) return false;
    int32_t border = g->border_width;
    *at = (Box){ g->x, g->y, g->width + 2 * border, g->height + 2 * border };
    free(g);
    *inside = (Box){ 0, 0, at->w, at->h };
    uint32_t e[4];  // left, right, top, bottom
    if (kliq_linux_prop(client, kliq_linux_atom("_GTK_FRAME_EXTENTS"), e, 4) == 4 &&
        e[0] < 512 && e[1] < 512 && e[2] < 512 && e[3] < 512) {
        *inside = (Box){ (int32_t)e[0], (int32_t)e[2], at->w - (int32_t)(e[0] + e[1]), at->h - (int32_t)(e[2] + e[3]) };
        at->x += inside->x;
        at->y += inside->y;
        at->w = inside->w;
        at->h = inside->h;
    }
    return at->w >= 40 && at->h >= 40;
}

static bool has_atom(xcb_window_t w, const char *prop, const char *value) {
    uint32_t got[32];
    uint32_t n = kliq_linux_prop(w, kliq_linux_atom(prop), got, 32), want = kliq_linux_atom(value);
    for (uint32_t i = 0; i < n; i++) if (got[i] == want) return true;
    return false;
}

size_t kliq_windows(KliqWindow *out, size_t cap) {
    // X11 can't see the windows of Wayland programs, and some would be worse than none.
    if (!kliq_linux_x() || kliq_linux_wayland()) return 0;
    uint32_t list[512], desk, now = 0;
    uint32_t n = kliq_linux_prop(kliq_linux_root(), kliq_linux_atom("_NET_CLIENT_LIST_STACKING"), list, 512);
    bool desks = kliq_linux_prop(kliq_linux_root(), kliq_linux_atom("_NET_CURRENT_DESKTOP"), &now, 1) == 1;
    float k = ui_scale();
    size_t count = 0;
    for (uint32_t i = n; i-- > 0;) {  // the list goes from back to front
        xcb_window_t w = list[i];
        Box at, inside;
        if (desks && kliq_linux_prop(w, kliq_linux_atom("_NET_WM_DESKTOP"), &desk, 1) == 1 && desk != now && desk != UINT32_MAX) continue;
        if (has_atom(w, "_NET_WM_STATE", "_NET_WM_STATE_HIDDEN") || has_atom(w, "_NET_WM_WINDOW_TYPE", "_NET_WM_WINDOW_TYPE_DESKTOP")) continue;
        xcb_window_t frame = frame_of(w);
        if (frame == XCB_NONE || !visible_part(w, frame, &at, &inside)) continue;
        if (count < cap) out[count] = (KliqWindow){ .id = w, .x = (float)at.x / k, .y = (float)at.y / k, .w = (float)at.w / k, .h = (float)at.h / k };
        count++;
    }
    return count;
}

// Pixels

typedef struct Channel { uint32_t shift, bits; } Channel;
static Channel channel(uint32_t mask) {
    return mask ? (Channel){ (uint32_t)__builtin_ctz(mask), (uint32_t)__builtin_popcount(mask) } : (Channel){ 0, 8 };
}

typedef struct Layout { Channel c[3]; bool alpha; } Layout;

// How the pixels of `depth` are laid out, or false for one Kliq doesn't read (16 bits and less).
static bool layout_of(uint8_t depth, Layout *out) {
    const xcb_setup_t *setup = xcb_get_setup(kliq_linux_x());
    if (setup->image_byte_order != XCB_IMAGE_ORDER_LSB_FIRST) return false;
    bool wide = false;
    for (xcb_format_iterator_t f = xcb_setup_pixmap_formats_iterator(setup); f.rem > 0; xcb_format_next(&f))
        if (f.data->depth == depth) wide = f.data->bits_per_pixel == 32;
    if (!wide) return false;
    for (xcb_screen_iterator_t s = xcb_setup_roots_iterator(setup); s.rem > 0; xcb_screen_next(&s)) {
        for (xcb_depth_iterator_t d = xcb_screen_allowed_depths_iterator(s.data); d.rem > 0; xcb_depth_next(&d)) {
            if (d.data->depth != depth) continue;
            for (xcb_visualtype_iterator_t v = xcb_depth_visuals_iterator(d.data); v.rem > 0; xcb_visualtype_next(&v)) {
                if (v.data->_class != XCB_VISUAL_CLASS_TRUE_COLOR) continue;
                *out = (Layout){ { channel(v.data->red_mask), channel(v.data->green_mask), channel(v.data->blue_mask) }, depth == 32 };
                return out->c[0].bits >= 8 && out->c[1].bits >= 8 && out->c[2].bits >= 8;
            }
        }
    }
    return false;
}

static void to_rgba(const uint8_t *src, size_t pixels, const Layout *l, uint8_t *out) {
    for (size_t i = 0; i < pixels; i++, src += 4, out += 4) {
        uint32_t p;
        memcpy(&p, src, 4);
        uint32_t a = l->alpha ? p >> 24 : 255u;
        for (int c = 0; c < 3; c++) {
            uint32_t v = (p >> (l->c[c].shift + l->c[c].bits - 8u)) & 255u;
            // Windows with transparency keep their colours multiplied by it.
            if (a != 255u) v = a == 0 ? 0 : (v * 255u + a / 2u) / a;
            out[c] = (uint8_t)(v > 255u ? 255u : v);
        }
        out[3] = (uint8_t)a;
    }
}

// Reads part of a window or pixmap; through shared memory when the server is on this computer.
static uint8_t *read_pixels(xcb_drawable_t from, int32_t px, int32_t py, uint32_t w, uint32_t h, uint8_t depth) {
    xcb_connection_t *x = kliq_linux_x();
    Layout layout;
    if (w == 0 || h == 0 || w > UINT16_MAX || h > UINT16_MAX || !layout_of(depth, &layout)) return NULL;
    size_t bytes = (size_t)w * h * 4;
    uint8_t *rgba = malloc(bytes);
    if (!rgba) return NULL;
    bool done = false;

    int shm = shmget(IPC_PRIVATE, bytes, IPC_CREAT | 0600);
    void *mem = shm >= 0 ? shmat(shm, NULL, 0) : (void *)-1;
    if (mem != (void *)-1) {
        xcb_shm_seg_t seg = xcb_generate_id(x);
        xcb_generic_error_t *err = xcb_request_check(x, xcb_shm_attach_checked(x, seg, (uint32_t)shm, 0));
        if (!err) {
            xcb_shm_get_image_reply_t *r = xcb_shm_get_image_reply(x, xcb_shm_get_image(x, from, (int16_t)px, (int16_t)py,
                (uint16_t)w, (uint16_t)h, UINT32_MAX, XCB_IMAGE_FORMAT_Z_PIXMAP, seg, 0), NULL);
            if (r) {
                to_rgba(mem, (size_t)w * h, &layout, rgba);
                done = true;
                free(r);
            }
            xcb_shm_detach(x, seg);
            xcb_flush(x);
        }
        free(err);
        shmdt(mem);
    }
    if (shm >= 0) shmctl(shm, IPC_RMID, NULL);

    if (!done) {
        xcb_get_image_reply_t *r = xcb_get_image_reply(x, xcb_get_image(x, XCB_IMAGE_FORMAT_Z_PIXMAP, from, (int16_t)px, (int16_t)py,
            (uint16_t)w, (uint16_t)h, UINT32_MAX), NULL);
        if (r && (size_t)xcb_get_image_data_length(r) >= bytes) {
            to_rgba(xcb_get_image_data(r), (size_t)w * h, &layout, rgba);
            done = true;
        }
        free(r);
    }
    if (done) return rgba;
    free(rgba);
    return NULL;
}

static uint8_t root_depth(void) {
    xcb_get_geometry_reply_t *g = xcb_get_geometry_reply(kliq_linux_x(), xcb_get_geometry(kliq_linux_x(), kliq_linux_root()), NULL);
    uint8_t depth = g ? g->depth : 0;
    free(g);
    return depth;
}

// The compositor, which blends windows, owns this name.
void kliq_leave_out(const uint8_t *title, size_t len) { (void)title; (void)len; }

uint32_t kliq_see_through(void) {
    xcb_connection_t *x = kliq_linux_x();
    if (!x || kliq_linux_wayland()) return 1;
    xcb_get_selection_owner_reply_t *r = xcb_get_selection_owner_reply(x, xcb_get_selection_owner(x, kliq_linux_atom("_NET_WM_CM_S0")), NULL);
    bool there = r && r->owner != XCB_NONE;
    free(r);
    return there ? 1u : 0u;
}

// Permission: X11 has none, and the portal asks by itself the first time.
uint32_t kliq_capture_allowed(void) { return 1; }
void kliq_capture_request(void) {}
void kliq_capture_open_settings(void) {}

void kliq_frames_release(void) {
    for (uint32_t i = 0; i < g_frame_count; i++) free(g_frames[i].rgba);
    g_frame_count = 0;
}

static void add_frame(uint32_t display, uint32_t w, uint32_t h, uint8_t *rgba) {
    g_frames[g_frame_count++] = (Frame){ .display = display, .w = w, .h = h, .rgba = rgba };
}

// The displays as the compositor has them, once the user has allowed Kliq at the portal. Taking that
// permission back there stops this too. False when only the portal can do it.
static bool ask_compositor(const Monitor *items, uint32_t count, KliqPicture *out) {
    xcb_connection_t *x = kliq_linux_x();
    char names[MAX_FRAMES][64] = { 0 };
    const char *list[MAX_FRAMES];
    if (!kliq_bus_may_capture()) return false;
    for (uint32_t i = 0; i < count; i++) {  // XWayland gives its displays the compositor's names
        xcb_get_atom_name_reply_t *r = xcb_get_atom_name_reply(x, xcb_get_atom_name(x, items[i].id), NULL);
        int n = r ? xcb_get_atom_name_name_length(r) : 0;
        if (n > 0 && n < 64) memcpy(names[i], xcb_get_atom_name_name(r), (size_t)n);
        free(r);
        if (names[i][0] == 0) return false;
        list[i] = names[i];
    }
    if (!kliq_wlr_capture(list, out, count)) return false;
    float ratio = (float)out[0].w / (float)items[0].w;
    bool fits = true;
    for (uint32_t i = 0; i < count; i++) {
        if (lroundf((float)items[i].w * ratio) != (long)out[i].w || lroundf((float)items[i].h * ratio) != (long)out[i].h) fits = false;
    }
    if (fits) g_ratio = ratio;
    else for (uint32_t i = 0; i < count; i++) free(out[i].rgba);
    return fits;
}

// Cuts every display out of one picture of the whole desktop, so all of them show one moment.
int32_t kliq_capture(void) {
    kliq_frames_release();
    if (!kliq_linux_x()) return KLIQ_ERR_FAILED;
    MonitorList list = monitors();
    int32_t left = INT32_MAX, top = INT32_MAX, right = INT32_MIN, bottom = INT32_MIN;
    for (uint32_t i = 0; i < list.count; i++) {
        const Monitor *m = &list.items[i];
        if (m->x < left) left = m->x;
        if (m->y < top) top = m->y;
        if (m->x + (int32_t)m->w > right) right = m->x + (int32_t)m->w;
        if (m->y + (int32_t)m->h > bottom) bottom = m->y + (int32_t)m->h;
    }
    if (list.count == 0) return KLIQ_ERR_FAILED;
    KliqPicture direct[MAX_FRAMES];
    if (kliq_linux_wayland() && ask_compositor(list.items, list.count, direct)) {
        for (uint32_t i = 0; i < list.count; i++) add_frame(list.items[i].id, direct[i].w, direct[i].h, direct[i].rgba);
        return (int32_t)g_frame_count;
    }
    uint32_t w = (uint32_t)(right - left), h = (uint32_t)(bottom - top);
    uint8_t *all = NULL;
    if (kliq_linux_wayland()) {
        uint32_t units = w;
        int32_t code = kliq_bus_screenshot(&all, &w, &h);
        if (code < 0) return code;
        g_ratio = (float)w / (float)units;
    } else {
        all = read_pixels(kliq_linux_root(), left, top, w, h, root_depth());
        if (!all) return KLIQ_ERR_FAILED;
        g_ratio = 1.0f;
    }
    for (uint32_t i = 0; i < list.count; i++) {
        const Monitor *m = &list.items[i];
        uint32_t x0 = (uint32_t)lroundf((float)(m->x - left) * g_ratio), y0 = (uint32_t)lroundf((float)(m->y - top) * g_ratio);
        uint32_t fw = (uint32_t)lroundf((float)m->w * g_ratio), fh = (uint32_t)lroundf((float)m->h * g_ratio);
        if (x0 >= w || y0 >= h) continue;
        if (fw > w - x0) fw = w - x0;
        if (fh > h - y0) fh = h - y0;
        uint8_t *rgba = malloc((size_t)fw * fh * 4);
        if (!rgba) continue;
        for (uint32_t y = 0; y < fh; y++) memcpy(rgba + (size_t)y * fw * 4, all + ((size_t)(y0 + y) * w + x0) * 4, (size_t)fw * 4);
        add_frame(m->id, fw, fh, rgba);
    }
    free(all);
    return g_frame_count > 0 ? (int32_t)g_frame_count : KLIQ_ERR_FAILED;
}

uint32_t kliq_frame_info(uint32_t index, KliqFrame *out) {
    if (index >= g_frame_count || !out) return 0;
    const Frame *f = &g_frames[index];
    *out = (KliqFrame){ .display = f->display, .px_w = f->w, .px_h = f->h };
    return 1;
}

size_t kliq_frame_copy(uint32_t index, uint8_t *out, size_t cap) {
    if (index >= g_frame_count) return 0;
    const Frame *f = &g_frames[index];
    size_t n = (size_t)f->w * f->h * 4;
    if (out && n <= cap) memcpy(out, f->rgba, n);
    return n;
}

// The compositor keeps every window's own picture, whatever covers it. Without a compositor the
// caller falls back to what the frozen screen shows.
int32_t kliq_capture_window(uint64_t id) {
    kliq_frames_release();
    xcb_connection_t *x = kliq_linux_x();
    if (!x || kliq_linux_wayland()) return KLIQ_ERR_UNSUPPORTED;
    xcb_window_t client = (xcb_window_t)id, frame = frame_of(client);
    Box at, inside;
    if (frame == XCB_NONE || !visible_part(client, frame, &at, &inside)) return KLIQ_ERR_FAILED;
    const xcb_query_extension_reply_t *ext = xcb_get_extension_data(x, &xcb_composite_id);
    if (!ext || !ext->present) return KLIQ_ERR_UNSUPPORTED;
    free(xcb_composite_query_version_reply(x, xcb_composite_query_version(x, 0, 4), NULL));
    xcb_pixmap_t pix = xcb_generate_id(x);
    xcb_generic_error_t *err = xcb_request_check(x, xcb_composite_name_window_pixmap_checked(x, frame, pix));
    if (err) {
        free(err);
        return KLIQ_ERR_UNSUPPORTED;
    }
    int32_t code = KLIQ_ERR_FAILED;
    xcb_get_geometry_reply_t *g = xcb_get_geometry_reply(x, xcb_get_geometry(x, pix), NULL);
    if (g && inside.x + inside.w <= g->width && inside.y + inside.h <= g->height) {
        uint8_t *rgba = read_pixels(pix, inside.x, inside.y, (uint32_t)inside.w, (uint32_t)inside.h, g->depth);
        if (rgba) {
            add_frame(0, (uint32_t)inside.w, (uint32_t)inside.h, rgba);
            code = 1;
        }
    }
    free(g);
    xcb_free_pixmap(x, pix);
    xcb_flush(x);
    return code;
}

// The portal takes whole pictures, slowly and with a flash on some desktops, so in a Wayland session
// there is scrolling capture only where the compositor answers by itself.
int32_t kliq_capture_area(uint32_t display, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint8_t *out, size_t cap) {
    if (!kliq_linux_x() || !out || cap < (size_t)w * h * 4) return KLIQ_ERR_FAILED;
    MonitorList list = monitors();
    for (uint32_t i = 0; i < list.count; i++) {
        const Monitor *m = &list.items[i];
        if (m->id != display) continue;
        if (kliq_linux_wayland()) {
            KliqPicture all;
            if (!ask_compositor(m, 1, &all)) return KLIQ_ERR_UNSUPPORTED;
            bool fits = x < all.w && y < all.h && w <= all.w - x && h <= all.h - y;
            for (uint32_t row = 0; row < h && fits; row++) {
                memcpy(out + (size_t)row * w * 4, all.rgba + ((size_t)(y + row) * all.w + x) * 4, (size_t)w * 4);
            }
            free(all.rgba);
            return fits ? KLIQ_OK : KLIQ_ERR_FAILED;
        }
        if (x >= m->w || y >= m->h || w > m->w - x || h > m->h - y) return KLIQ_ERR_FAILED;
        uint8_t *rgba = read_pixels(kliq_linux_root(), m->x + (int32_t)x, m->y + (int32_t)y, w, h, root_depth());
        if (!rgba) return KLIQ_ERR_FAILED;
        memcpy(out, rgba, (size_t)w * h * 4);
        free(rgba);
        return KLIQ_OK;
    }
    return KLIQ_ERR_FAILED;
}
