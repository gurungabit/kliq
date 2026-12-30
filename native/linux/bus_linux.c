// Everything Kliq does over the desktop bus: one running Kliq, the tray icon and its menu, the
// portals (screenshots, global shortcuts, file dialogs, light or dark), and showing files. Text
// recognition is here too, because it runs Tesseract the same way.
//
// One thread serves the tray and listens for signals. Calls that wait for an answer use a main
// context of their own, so they work from any thread.
#include "kliq_linux.h"
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <png.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#define APP_ID "app.kliq.Kliq"
#define PORTAL "org.freedesktop.portal.Desktop"
#define PORTAL_PATH "/org/freedesktop/portal/desktop"
#define ITEM_PATH "/StatusNotifierItem"
#define MENU_PATH "/MenuBar"
#define WATCHER "org.kde.StatusNotifierWatcher"

static GDBusConnection *g_bus;
static GMainContext *g_ctx;
static _Atomic bool g_dark;
static bool g_shortcuts;

// Action names for `--do`, in the order of the app's actions.
static const char *const ACTIONS[] = { "area", "repeat", "window", "display", "text", "scroll", "record", "measure", "history" };

static void act(const char *what) {
    for (uint32_t i = 0; i < G_N_ELEMENTS(ACTIONS); i++) {
        if (strcmp(ACTIONS[i], what) != 0) continue;
        kliq_linux_push(KLIQ_EVENT_HOTKEY, i, kliq_now_ns());
        return;
    }
    kliq_linux_push(KLIQ_EVENT_OPEN, 0, kliq_now_ns());
}

static GVariant *call(const char *dest, const char *path, const char *iface, const char *method, GVariant *args, int ms) {
    return g_bus ? g_dbus_connection_call_sync(g_bus, dest, path, iface, method, args, NULL, G_DBUS_CALL_FLAGS_NONE, ms, NULL, NULL) : NULL;
}

// Portal requests: the call returns at once and the answer comes later as a signal.

typedef struct Answer { GMainLoop *loop; GVariant *results; } Answer;

static void on_response(GDBusConnection *c, const char *sender, const char *path, const char *iface, const char *signal, GVariant *args, gpointer data) {
    (void)c; (void)sender; (void)path; (void)iface; (void)signal;
    Answer *a = data;
    guint32 code = 2;
    GVariant *results = NULL;
    g_variant_get(args, "(u@a{sv})", &code, &results);
    if (code == 0) a->results = results;
    else g_variant_unref(results);
    g_main_loop_quit(a->loop);
}

static gboolean on_timeout(gpointer data) {
    g_main_loop_quit(((Answer *)data)->loop);
    return G_SOURCE_REMOVE;
}

// `args` is a tuple whose last value is replaced: `options` plus the request's token. Returns the
// results, or NULL when the user said no, nothing answered in time or there is no such portal.
static GVariant *portal(const char *iface, const char *method, GPtrArray *args, GVariantBuilder *options, guint seconds) {
    static _Atomic uint32_t count;
    if (!g_bus) return NULL;
    char token[32], *path, *me = g_strdup(g_dbus_connection_get_unique_name(g_bus) + 1);
    g_snprintf(token, sizeof token, "kliq%u", atomic_fetch_add(&count, 1u));
    g_strdelimit(me, ".", '_');
    path = g_strdup_printf(PORTAL_PATH "/request/%s/%s", me, token);
    g_free(me);
    g_variant_builder_add(options, "{sv}", "handle_token", g_variant_new_string(token));
    g_ptr_array_add(args, g_variant_builder_end(options));
    GVariant *tuple = g_variant_new_tuple((GVariant *const *)args->pdata, args->len);
    g_ptr_array_free(args, TRUE);

    GMainContext *ctx = g_main_context_new();
    g_main_context_push_thread_default(ctx);
    Answer a = { .loop = g_main_loop_new(ctx, FALSE) };
    guint sub = g_dbus_connection_signal_subscribe(g_bus, PORTAL, "org.freedesktop.portal.Request", "Response", path, NULL,
        G_DBUS_SIGNAL_FLAGS_NO_MATCH_RULE, on_response, &a, NULL);
    // Portals send the answer to this program directly, so no match rule is needed.
    GVariant *handle = call(PORTAL, PORTAL_PATH, iface, method, tuple, 10000);
    if (handle) {
        GSource *stop = g_timeout_source_new_seconds(seconds);
        g_source_set_callback(stop, on_timeout, &a, NULL);
        g_source_attach(stop, ctx);
        g_main_loop_run(a.loop);
        g_source_destroy(stop);
        g_source_unref(stop);
        g_variant_unref(handle);
    }
    g_dbus_connection_signal_unsubscribe(g_bus, sub);
    while (g_main_context_iteration(ctx, FALSE)) {}
    g_main_loop_unref(a.loop);
    g_main_context_pop_thread_default(ctx);
    g_main_context_unref(ctx);
    g_free(path);
    return a.results;
}

static GPtrArray *args_new(void) { return g_ptr_array_new(); }

static uint32_t portal_version(const char *iface) {
    GVariant *r = call(PORTAL, PORTAL_PATH, "org.freedesktop.DBus.Properties", "Get", g_variant_new("(ss)", iface, "version"), 3000), *v = NULL;
    uint32_t n = 0;
    if (!r) return 0;
    g_variant_get(r, "(v)", &v);
    if (g_variant_is_of_type(v, G_VARIANT_TYPE_UINT32)) n = g_variant_get_uint32(v);
    g_variant_unref(v);
    g_variant_unref(r);
    return n;
}

// Screenshots

int32_t kliq_bus_screenshot(uint8_t **rgba, uint32_t *w, uint32_t *h) {
    GVariantBuilder o;
    g_variant_builder_init(&o, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&o, "{sv}", "interactive", g_variant_new_boolean(FALSE));
    GPtrArray *args = args_new();
    g_ptr_array_add(args, g_variant_new_string(""));
    // The first time the desktop may ask the user, so this waits a while.
    GVariant *r = portal("org.freedesktop.portal.Screenshot", "Screenshot", args, &o, 60);
    if (!r) return KLIQ_ERR_PERMISSION;
    const char *uri = NULL;
    int32_t code = KLIQ_ERR_FAILED;
    char *path = g_variant_lookup(r, "uri", "&s", &uri) ? g_filename_from_uri(uri, NULL, NULL) : NULL;
    png_image img = { .version = PNG_IMAGE_VERSION };
    if (path && png_image_begin_read_from_file(&img, path)) {
        img.format = PNG_FORMAT_RGBA;
        uint8_t *px = malloc(PNG_IMAGE_SIZE(img));
        if (px && png_image_finish_read(&img, NULL, px, 0, NULL)) {
            *rgba = px;
            *w = img.width;
            *h = img.height;
            code = KLIQ_OK;
        } else {
            free(px);
            png_image_free(&img);
        }
    }
    // The portal wrote this file for Kliq alone; without this every capture would leave one behind.
    if (path) remove(path);
    g_free(path);
    g_variant_unref(r);
    return code;
}

bool kliq_bus_may_capture(void) {
    GVariant *r = call("org.freedesktop.impl.portal.PermissionStore", "/org/freedesktop/impl/portal/PermissionStore",
        "org.freedesktop.impl.portal.PermissionStore", "Lookup", g_variant_new("(ss)", "screenshot", "screenshot"), 1000);
    if (!r) return false;
    GVariant *apps = g_variant_get_child_value(r, 0);
    const char **got = NULL;
    bool yes = g_variant_lookup(apps, APP_ID, "^a&s", &got) && got[0] && strcmp(got[0], "yes") == 0;
    g_free(got);
    g_variant_unref(apps);
    g_variant_unref(r);
    return yes;
}

// Recording

void kliq_bus_close_session(char *session) {
    GVariant *r = call(PORTAL, session, "org.freedesktop.portal.Session", "Close", NULL, 3000);
    if (r) g_variant_unref(r);
    g_free(session);
}

int kliq_bus_screencast_again(const char *session) {
    GUnixFDList *fds = NULL;
    GVariantBuilder o;
    g_variant_builder_init(&o, G_VARIANT_TYPE_VARDICT);
    GVariant *r = g_dbus_connection_call_with_unix_fd_list_sync(g_bus, PORTAL, PORTAL_PATH, "org.freedesktop.portal.ScreenCast", "OpenPipeWireRemote",
        g_variant_new("(oa{sv})", session, &o), G_VARIANT_TYPE("(h)"), G_DBUS_CALL_FLAGS_NONE, 10000, NULL, &fds, NULL, NULL);
    int fd = -1;
    if (r) {
        gint32 at = 0;
        g_variant_get(r, "(h)", &at);
        if (fds) fd = g_unix_fd_list_get(fds, at, NULL);
        g_variant_unref(r);
    }
    if (fds) g_object_unref(fds);
    return fd;
}

bool kliq_bus_screencast(int *fd, uint32_t *node, char **session) {
    static const char iface[] = "org.freedesktop.portal.ScreenCast";
    GVariantBuilder o;
    g_variant_builder_init(&o, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&o, "{sv}", "session_handle_token", g_variant_new_string("kliqcast"));
    GVariant *r = portal(iface, "CreateSession", args_new(), &o, 10);
    *session = NULL;
    if (!r) return false;
    g_variant_lookup(r, "session_handle", "s", session);
    g_variant_unref(r);
    if (!*session) return false;

    g_variant_builder_init(&o, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&o, "{sv}", "types", g_variant_new_uint32(1));        // whole screens
    g_variant_builder_add(&o, "{sv}", "cursor_mode", g_variant_new_uint32(2));  // drawn into the picture
    GPtrArray *args = args_new();
    g_ptr_array_add(args, g_variant_new_object_path(*session));
    r = portal(iface, "SelectSources", args, &o, 10);
    if (!r) return false;
    g_variant_unref(r);

    // Here the desktop shows its own window.
    g_variant_builder_init(&o, G_VARIANT_TYPE_VARDICT);
    args = args_new();
    g_ptr_array_add(args, g_variant_new_object_path(*session));
    g_ptr_array_add(args, g_variant_new_string(""));
    r = portal(iface, "Start", args, &o, 110);
    if (!r) return false;
    GVariant *streams = g_variant_lookup_value(r, "streams", G_VARIANT_TYPE("a(ua{sv})"));
    bool got = streams && g_variant_n_children(streams) > 0;
    if (got) g_variant_get_child(streams, 0, "(u@a{sv})", node, NULL);
    if (streams) g_variant_unref(streams);
    g_variant_unref(r);
    if (!got) return false;

    *fd = kliq_bus_screencast_again(*session);
    return *fd >= 0;
}

// Desktops differ in which of the two they have; asking both does no harm.
KliqAwake kliq_bus_stay_awake(void) {
    KliqAwake a = { 0 };
    GVariant *r = call("org.freedesktop.ScreenSaver", "/org/freedesktop/ScreenSaver", "org.freedesktop.ScreenSaver", "Inhibit",
        g_variant_new("(ss)", "Kliq", "Recording the screen"), 3000);
    if (r) {
        if (g_variant_is_of_type(r, G_VARIANT_TYPE("(u)"))) g_variant_get(r, "(u)", &a.cookie);
        g_variant_unref(r);
    }
    GVariantBuilder o;
    g_variant_builder_init(&o, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&o, "{sv}", "reason", g_variant_new_string("Recording the screen"));
    r = call(PORTAL, PORTAL_PATH, "org.freedesktop.portal.Inhibit", "Inhibit", g_variant_new("(sua{sv})", "", 4u | 8u, &o), 3000);  // suspend, idle
    if (r) {
        if (g_variant_is_of_type(r, G_VARIANT_TYPE("(o)"))) g_variant_get(r, "(o)", &a.request);
        g_variant_unref(r);
    }
    return a;
}

void kliq_bus_may_sleep(KliqAwake *a) {
    GVariant *r = a->cookie ? call("org.freedesktop.ScreenSaver", "/org/freedesktop/ScreenSaver", "org.freedesktop.ScreenSaver", "UnInhibit", g_variant_new("(u)", a->cookie), 3000) : NULL;
    if (r) g_variant_unref(r);
    r = a->request ? call(PORTAL, a->request, "org.freedesktop.portal.Request", "Close", NULL, 3000) : NULL;
    if (r) g_variant_unref(r);
    g_free(a->request);
    *a = (KliqAwake){ 0 };
}

// Global shortcuts

#define MAX_KEYS 16u
typedef struct Shortcut { uint32_t id, key, mods; } Shortcut;
static Shortcut g_keys[MAX_KEYS];
static GMutex g_keys_mu, g_bind_mu;
static uint32_t g_keys_turn;  // counts changes
static char *g_session;       // guarded by g_keys_mu

bool kliq_bus_has_shortcuts(void) { return g_shortcuts; }

static void bind_all(const Shortcut *keys, uint32_t n) {
    g_mutex_lock(&g_keys_mu);
    char *old = g_session;
    g_session = NULL;
    g_mutex_unlock(&g_keys_mu);
    if (old) {
        GVariant *r = call(PORTAL, old, "org.freedesktop.portal.Session", "Close", NULL, 3000);
        if (r) g_variant_unref(r);
        g_free(old);
    }
    if (n == 0) return;
    GVariantBuilder o;
    g_variant_builder_init(&o, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&o, "{sv}", "session_handle_token", g_variant_new_string("kliq"));
    GVariant *r = portal("org.freedesktop.portal.GlobalShortcuts", "CreateSession", args_new(), &o, 10);
    char *session = NULL;
    if (r) {
        g_variant_lookup(r, "session_handle", "s", &session);
        g_variant_unref(r);
    }
    if (!session) return;
    g_mutex_lock(&g_keys_mu);
    g_session = g_strdup(session);
    g_mutex_unlock(&g_keys_mu);

    GVariantBuilder list;
    g_variant_builder_init(&list, G_VARIANT_TYPE("a(sa{sv})"));
    for (uint32_t i = 0; i < n; i++) {
        char id[16], key[16], *trigger;
        g_snprintf(id, sizeof id, "%u", keys[i].id);
        if (keys[i].key > 0x100u) g_snprintf(key, sizeof key, "F%u", keys[i].key - 0x100u);
        else g_snprintf(key, sizeof key, "%c", (char)g_ascii_tolower((char)keys[i].key));
        uint32_t m = keys[i].mods;
        trigger = g_strdup_printf("%s%s%s%s%s", m & KLIQ_MOD_CTRL ? "CTRL+" : "", m & KLIQ_MOD_ALT ? "ALT+" : "",
            m & KLIQ_MOD_SHIFT ? "SHIFT+" : "", m & KLIQ_MOD_CMD ? "LOGO+" : "", key);
        static const char *const names[] = { "Capture an area", "Repeat the last area", "Capture a window", "Capture a display", "Copy text", "Scrolling capture", "Record the screen", "Measure", "Capture history" };
        GVariantBuilder d;
        g_variant_builder_init(&d, G_VARIANT_TYPE_VARDICT);
        g_variant_builder_add(&d, "{sv}", "description", g_variant_new_string(keys[i].id < G_N_ELEMENTS(names) ? names[keys[i].id] : "Kliq"));
        g_variant_builder_add(&d, "{sv}", "preferred_trigger", g_variant_new_string(trigger));
        g_variant_builder_add(&list, "(sa{sv})", id, &d);
        g_free(trigger);
    }
    GPtrArray *args = args_new();
    g_ptr_array_add(args, g_variant_new_object_path(session));
    g_ptr_array_add(args, g_variant_builder_end(&list));
    g_ptr_array_add(args, g_variant_new_string(""));
    g_variant_builder_init(&o, G_VARIANT_TYPE_VARDICT);
    // The desktop shows its own window to approve these.
    r = portal("org.freedesktop.portal.GlobalShortcuts", "BindShortcuts", args, &o, 300);
    if (r) g_variant_unref(r);
    g_free(session);
}

// The app sets its keys one by one; they are registered together shortly after the last change.
static gpointer bind_later(gpointer data) {
    uint32_t turn = GPOINTER_TO_UINT(data), n = 0;
    Shortcut keys[MAX_KEYS];
    g_usleep(300000);
    g_mutex_lock(&g_bind_mu);
    g_mutex_lock(&g_keys_mu);
    bool newest = turn == g_keys_turn;
    for (uint32_t i = 0; i < MAX_KEYS && newest; i++) if (g_keys[i].key) keys[n++] = g_keys[i];
    g_mutex_unlock(&g_keys_mu);
    if (newest) bind_all(keys, n);
    g_mutex_unlock(&g_bind_mu);
    return NULL;
}

void kliq_bus_shortcut(uint32_t id, uint32_t key, uint32_t mods) {
    if (id >= MAX_KEYS || !g_shortcuts) return;
    g_mutex_lock(&g_keys_mu);
    g_keys[id] = (Shortcut){ id, key, mods };
    uint32_t turn = ++g_keys_turn;
    g_mutex_unlock(&g_keys_mu);
    g_thread_unref(g_thread_new("kliq-keys", bind_later, GUINT_TO_POINTER(turn)));
}

static void on_activated(GDBusConnection *c, const char *sender, const char *path, const char *iface, const char *signal, GVariant *args, gpointer data) {
    (void)c; (void)sender; (void)path; (void)iface; (void)signal; (void)data;
    const char *session = NULL, *id = NULL;
    g_variant_get_child(args, 0, "&o", &session);
    g_variant_get_child(args, 1, "&s", &id);
    g_mutex_lock(&g_keys_mu);
    bool ours = g_session && strcmp(g_session, session) == 0;
    g_mutex_unlock(&g_keys_mu);
    if (ours) kliq_linux_push(KLIQ_EVENT_HOTKEY, (uint32_t)g_ascii_strtoull(id, NULL, 10), kliq_now_ns());
}

// Light or dark

static bool says_dark(GVariant *v) {
    // The older call wraps the value twice.
    GVariant *in = g_variant_ref(v);
    while (g_variant_is_of_type(in, G_VARIANT_TYPE_VARIANT)) {
        GVariant *next = g_variant_get_variant(in);
        g_variant_unref(in);
        in = next;
    }
    bool dark = g_variant_is_of_type(in, G_VARIANT_TYPE_UINT32) && g_variant_get_uint32(in) == 1;
    g_variant_unref(in);
    return dark;
}

static void on_setting(GDBusConnection *c, const char *sender, const char *path, const char *iface, const char *signal, GVariant *args, gpointer data) {
    (void)c; (void)sender; (void)path; (void)iface; (void)signal; (void)data;
    const char *space = NULL, *key = NULL;
    GVariant *v = NULL;
    g_variant_get(args, "(&s&sv)", &space, &key, &v);
    if (strcmp(space, "org.freedesktop.appearance") == 0 && strcmp(key, "color-scheme") == 0) {
        atomic_store(&g_dark, says_dark(v));
        kliq_linux_push(KLIQ_EVENT_LOOK, 0, kliq_now_ns());
    }
    g_variant_unref(v);
}

uint32_t kliq_dark(void) { return atomic_load(&g_dark) ? 1u : 0u; }

// Tray: a StatusNotifierItem with a dbusmenu, which KDE, Ubuntu's GNOME, XFCE and others show

#define MAX_ITEMS 64u
// `parent` is the number of the submenu's line, or 0 in the menu itself.
typedef struct Line { uint32_t id; char text[96]; bool checked, group; uint32_t parent; GBytes *png; } Line;
static Line g_menu[MAX_ITEMS];
static uint32_t g_menu_count, g_revision = 1, g_group;
static GMutex g_menu_mu;
static bool g_tray_wanted, g_item_there;
static _Atomic bool g_menu_dirty;
static _Atomic int64_t g_recording = -1;  // seconds, or -1
static _Atomic bool g_paused;

static const char ITEM_XML[] =
    "<node><interface name='org.kde.StatusNotifierItem'>"
    "<property name='Category' type='s' access='read'/><property name='Id' type='s' access='read'/>"
    "<property name='Title' type='s' access='read'/><property name='Status' type='s' access='read'/>"
    "<property name='IconName' type='s' access='read'/><property name='IconPixmap' type='a(iiay)' access='read'/>"
    "<property name='ToolTip' type='(sa(iiay)ss)' access='read'/>"
    "<property name='ItemIsMenu' type='b' access='read'/><property name='Menu' type='o' access='read'/>"
    "<method name='Activate'><arg type='i' direction='in'/><arg type='i' direction='in'/></method>"
    "<method name='SecondaryActivate'><arg type='i' direction='in'/><arg type='i' direction='in'/></method>"
    "<method name='ContextMenu'><arg type='i' direction='in'/><arg type='i' direction='in'/></method>"
    "<method name='Scroll'><arg type='i' direction='in'/><arg type='s' direction='in'/></method>"
    "<signal name='NewIcon'/><signal name='NewToolTip'/><signal name='NewStatus'><arg type='s'/></signal>"
    "</interface></node>";

static const char MENU_XML[] =
    "<node><interface name='com.canonical.dbusmenu'>"
    "<property name='Version' type='u' access='read'/><property name='Status' type='s' access='read'/>"
    "<property name='TextDirection' type='s' access='read'/><property name='IconThemePath' type='as' access='read'/>"
    "<method name='GetLayout'><arg type='i' direction='in'/><arg type='i' direction='in'/><arg type='as' direction='in'/>"
    "<arg type='u' direction='out'/><arg type='(ia{sv}av)' direction='out'/></method>"
    "<method name='GetGroupProperties'><arg type='ai' direction='in'/><arg type='as' direction='in'/><arg type='a(ia{sv})' direction='out'/></method>"
    "<method name='GetProperty'><arg type='i' direction='in'/><arg type='s' direction='in'/><arg type='v' direction='out'/></method>"
    "<method name='Event'><arg type='i' direction='in'/><arg type='s' direction='in'/><arg type='v' direction='in'/><arg type='u' direction='in'/></method>"
    "<method name='EventGroup'><arg type='a(isvu)' direction='in'/><arg type='ai' direction='out'/></method>"
    "<method name='AboutToShow'><arg type='i' direction='in'/><arg type='b' direction='out'/></method>"
    "<method name='AboutToShowGroup'><arg type='ai' direction='in'/><arg type='ai' direction='out'/><arg type='ai' direction='out'/></method>"
    "<signal name='LayoutUpdated'><arg type='u'/><arg type='i'/></signal>"
    "<signal name='ItemsPropertiesUpdated'><arg type='a(ia{sv})'/><arg type='a(ias)'/></signal>"
    "</interface></node>";

static const char APP_XML[] = "<node><interface name='" APP_ID "'><method name='Do'><arg type='s' direction='in'/></method></interface></node>";

// Four corners around a dot, the same idea as the icon on macOS, as big-endian ARGB. A recording
// shows a large red dot, and an orange one with two bars while it is paused.
static GVariant *icon_pixels(void) {
    // Only KDE's light panels are light; GNOME's bar is dark either way.
    const char *desk = g_getenv("XDG_CURRENT_DESKTOP");
    bool red = atomic_load(&g_recording) >= 0, paused = atomic_load(&g_paused);
    uint8_t ink = desk && strstr(desk, "KDE") && !atomic_load(&g_dark) ? 0x30 : 0xf0;
    GVariantBuilder all;
    g_variant_builder_init(&all, G_VARIANT_TYPE("a(iiay)"));
    for (int k = 1; k <= 2; k++) {
        int n = 22 * k;
        uint8_t *px = g_malloc0((gsize)n * n * 4);
        for (int y = 0; y < n; y++) {
            for (int x = 0; x < n; x++) {
                int u = x / k, v = y / k, a = u < 11 ? u : 21 - u, b = v < 11 ? v : 21 - v;  // folded onto one corner
                bool corner = (a >= 3 && b >= 3) && ((a < 5 && b < 8) || (b < 5 && a < 8));
                uint8_t *p = px + (y * n + x) * 4;
                int dx = 2 * x + 1 - n, dy = 2 * y + 1 - n;
                if (red) {
                    if (dx * dx + dy * dy > n * n * 6 / 10) continue;
                    bool bar = paused && b >= 6 && a >= 7 && a < 10;
                    memcpy(p, bar ? (const uint8_t[]){ 255, 255, 255, 255 } : paused ? (const uint8_t[]){ 255, 0xff, 0x95, 0 } : (const uint8_t[]){ 255, 0xff, 0x45, 0x3a }, 4);
                } else if (corner || (a >= 9 && b >= 9)) {
                    p[0] = 255;
                    p[1] = p[2] = p[3] = ink;
                }
            }
        }
        g_variant_builder_add(&all, "(ii@ay)", n, n, g_variant_new_from_data(G_VARIANT_TYPE_BYTESTRING, px, (gsize)n * n * 4, TRUE, g_free, px));
    }
    return g_variant_builder_end(&all);
}

static GVariant *item_prop(GDBusConnection *c, const char *sender, const char *path, const char *iface, const char *name, GError **err, gpointer data) {
    (void)c; (void)sender; (void)path; (void)iface; (void)err; (void)data;
    if (strcmp(name, "Category") == 0) return g_variant_new_string("ApplicationStatus");
    if (strcmp(name, "Id") == 0) return g_variant_new_string("kliq");
    if (strcmp(name, "Title") == 0) return g_variant_new_string("Kliq");
    if (strcmp(name, "Status") == 0) return g_variant_new_string("Active");
    if (strcmp(name, "IconPixmap") == 0) return icon_pixels();
    if (strcmp(name, "ToolTip") == 0) {
        char tip[64] = "Kliq";
        int64_t s = atomic_load(&g_recording);
        if (s >= 0) g_snprintf(tip, sizeof tip, "%s: %d:%02d:%02d", atomic_load(&g_paused) ? "Kliq's recording is paused" : "Kliq is recording", (int)(s / 3600), (int)(s / 60 % 60), (int)(s % 60));
        return g_variant_new("(s@a(iiay)ss)", "", g_variant_new_array(G_VARIANT_TYPE("(iiay)"), NULL, 0), tip, "");
    }
    if (strcmp(name, "ItemIsMenu") == 0) return g_variant_new_boolean(TRUE);
    if (strcmp(name, "Menu") == 0) return g_variant_new_object_path(MENU_PATH);
    return g_variant_new_string("");
}

static void item_call(GDBusConnection *c, const char *sender, const char *path, const char *iface, const char *method, GVariant *args, GDBusMethodInvocation *inv, gpointer data) {
    (void)c; (void)sender; (void)path; (void)iface; (void)args; (void)data;
    if (strcmp(method, "Activate") == 0) kliq_linux_push(KLIQ_EVENT_OPEN, 0, kliq_now_ns());
    g_dbus_method_invocation_return_value(inv, NULL);
}

static GVariant *line_props(uint32_t at) {
    GVariantBuilder p;
    g_variant_builder_init(&p, G_VARIANT_TYPE_VARDICT);
    if (!g_menu[at].text[0]) {
        g_variant_builder_add(&p, "{sv}", "type", g_variant_new_string("separator"));
    } else {
        g_variant_builder_add(&p, "{sv}", "label", g_variant_new_string(g_menu[at].text));
        g_variant_builder_add(&p, "{sv}", "enabled", g_variant_new_boolean(g_menu[at].group || g_menu[at].id != 0));
        if (g_menu[at].group) g_variant_builder_add(&p, "{sv}", "children-display", g_variant_new_string("submenu"));
        if (g_menu[at].png) g_variant_builder_add(&p, "{sv}", "icon-data", g_variant_new_from_bytes(G_VARIANT_TYPE_BYTESTRING, g_menu[at].png, TRUE));
        if (g_menu[at].checked) {
            g_variant_builder_add(&p, "{sv}", "toggle-type", g_variant_new_string("checkmark"));
            g_variant_builder_add(&p, "{sv}", "toggle-state", g_variant_new_int32(1));
        }
    }
    g_variant_builder_add(&p, "{sv}", "visible", g_variant_new_boolean(TRUE));
    return g_variant_builder_end(&p);
}

static GVariant *root_props(void) {
    GVariantBuilder p;
    g_variant_builder_init(&p, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&p, "{sv}", "children-display", g_variant_new_string("submenu"));
    return g_variant_builder_end(&p);
}

// Line `at` with what is under it, `deep` levels down; -1 is all of them. The caller holds g_menu_mu.
static GVariant *layout(uint32_t at, int32_t deep) {
    GVariantBuilder kids;
    g_variant_builder_init(&kids, G_VARIANT_TYPE("av"));
    // Lines come after the line they are under, so this ends.
    for (uint32_t i = at; i < g_menu_count && deep != 0; i++)
        if (g_menu[i].parent == at) g_variant_builder_add(&kids, "v", layout(i + 1, deep > 0 ? deep - 1 : deep));
    return g_variant_new("(i@a{sv}@av)", (int32_t)at, at ? line_props(at - 1) : root_props(), g_variant_builder_end(&kids));
}

static void menu_event(int32_t at, const char *what) {
    if (strcmp(what, "clicked") != 0) return;
    g_mutex_lock(&g_menu_mu);
    uint32_t id = at >= 1 && (uint32_t)at <= g_menu_count ? g_menu[at - 1].id : 0;
    g_mutex_unlock(&g_menu_mu);
    if (id != 0) kliq_linux_push(KLIQ_EVENT_MENU, id, kliq_now_ns());
}

// Lines are numbered from 1 in the order they show; 0 is the menu itself.
static void menu_call(GDBusConnection *c, const char *sender, const char *path, const char *iface, const char *method, GVariant *args, GDBusMethodInvocation *inv, gpointer data) {
    (void)c; (void)sender; (void)path; (void)iface; (void)data;
    GVariant *out = NULL;
    if (strcmp(method, "GetLayout") == 0) {
        int32_t from = 0, deep = 0;
        g_variant_get_child(args, 0, "i", &from);
        g_variant_get_child(args, 1, "i", &deep);
        g_mutex_lock(&g_menu_mu);
        bool known = from >= 1 && (uint32_t)from <= g_menu_count;
        out = g_variant_new("(u@(ia{sv}av))", g_revision, layout(known ? (uint32_t)from : 0, deep));
        g_mutex_unlock(&g_menu_mu);
    } else if (strcmp(method, "GetGroupProperties") == 0) {
        GVariantIter *ids = NULL;
        g_variant_get_child(args, 0, "ai", &ids);
        GVariantBuilder list;
        g_variant_builder_init(&list, G_VARIANT_TYPE("a(ia{sv})"));
        g_mutex_lock(&g_menu_mu);
        if (g_variant_iter_n_children(ids) == 0) {  // none named means all of them
            for (uint32_t i = 0; i < g_menu_count; i++) g_variant_builder_add(&list, "(i@a{sv})", (int32_t)i + 1, line_props(i));
        }
        for (int32_t id; g_variant_iter_next(ids, "i", &id);) {
            if (id == 0) g_variant_builder_add(&list, "(i@a{sv})", 0, root_props());
            else if (id > 0 && (uint32_t)id <= g_menu_count) g_variant_builder_add(&list, "(i@a{sv})", id, line_props((uint32_t)id - 1));
        }
        g_mutex_unlock(&g_menu_mu);
        g_variant_iter_free(ids);
        out = g_variant_new("(@a(ia{sv}))", g_variant_builder_end(&list));
    } else if (strcmp(method, "GetProperty") == 0) {
        int32_t id = 0;
        const char *name = NULL;
        g_variant_get(args, "(i&s)", &id, &name);
        g_mutex_lock(&g_menu_mu);
        GVariant *all = g_variant_ref_sink(id >= 1 && (uint32_t)id <= g_menu_count ? line_props((uint32_t)id - 1) : root_props());
        g_mutex_unlock(&g_menu_mu);
        GVariant *v = g_variant_lookup_value(all, name, NULL);
        out = g_variant_new("(v)", v ? v : g_variant_new_string(""));
        if (v) g_variant_unref(v);
        g_variant_unref(all);
    } else if (strcmp(method, "Event") == 0) {
        int32_t id = 0;
        const char *what = NULL;
        g_variant_get_child(args, 0, "i", &id);
        g_variant_get_child(args, 1, "&s", &what);
        menu_event(id, what);
    } else if (strcmp(method, "EventGroup") == 0) {
        GVariantIter *events = NULL;
        g_variant_get_child(args, 0, "a(isvu)", &events);
        int32_t id;
        const char *what;
        GVariant *v;
        guint32 t;
        while (g_variant_iter_next(events, "(i&svu)", &id, &what, &v, &t)) {
            menu_event(id, what);
            g_variant_unref(v);
        }
        g_variant_iter_free(events);
        out = g_variant_new("(@ai)", g_variant_new_array(G_VARIANT_TYPE_INT32, NULL, 0));
    } else if (strcmp(method, "AboutToShow") == 0) {
        out = g_variant_new("(b)", FALSE);
    } else {
        out = g_variant_new("(@ai@ai)", g_variant_new_array(G_VARIANT_TYPE_INT32, NULL, 0), g_variant_new_array(G_VARIANT_TYPE_INT32, NULL, 0));
    }
    g_dbus_method_invocation_return_value(inv, out);
}

static GVariant *menu_prop(GDBusConnection *c, const char *sender, const char *path, const char *iface, const char *name, GError **err, gpointer data) {
    (void)c; (void)sender; (void)path; (void)iface; (void)err; (void)data;
    if (strcmp(name, "Version") == 0) return g_variant_new_uint32(3);
    if (strcmp(name, "TextDirection") == 0) return g_variant_new_string("ltr");
    if (strcmp(name, "IconThemePath") == 0) return g_variant_new_strv(NULL, 0);
    return g_variant_new_string("normal");
}

static void app_call(GDBusConnection *c, const char *sender, const char *path, const char *iface, const char *method, GVariant *args, GDBusMethodInvocation *inv, gpointer data) {
    (void)c; (void)sender; (void)path; (void)iface; (void)method; (void)data;
    const char *what = NULL;
    g_variant_get(args, "(&s)", &what);
    act(what);
    g_dbus_method_invocation_return_value(inv, NULL);
}

static void export(const char *path, const char *xml, const GDBusInterfaceVTable *table) {
    GDBusNodeInfo *info = g_dbus_node_info_new_for_xml(xml, NULL);
    if (!info) return;
    g_dbus_connection_register_object(g_bus, path, info->interfaces[0], table, NULL, NULL, NULL);
    g_dbus_node_info_unref(info);
}

// Runs on the bus thread.
static gboolean show_item(gpointer data) {
    (void)data;
    static const GDBusInterfaceVTable item = { .method_call = item_call, .get_property = item_prop };
    static const GDBusInterfaceVTable menu = { .method_call = menu_call, .get_property = menu_prop };
    if (!g_item_there) {
        export(ITEM_PATH, ITEM_XML, &item);
        export(MENU_PATH, MENU_XML, &menu);
        g_item_there = true;
    }
    g_dbus_connection_call(g_bus, WATCHER, "/StatusNotifierWatcher", WATCHER, "RegisterStatusNotifierItem",
        g_variant_new("(s)", g_dbus_connection_get_unique_name(g_bus)), NULL, G_DBUS_CALL_FLAGS_NONE, 5000, NULL, NULL, NULL);
    return G_SOURCE_REMOVE;
}

// The panel started, or started again and forgot every icon.
static void on_watcher(GDBusConnection *c, const char *name, const char *owner, gpointer data) {
    (void)c; (void)name; (void)owner;
    if (g_tray_wanted) show_item(data);
}

uint32_t kliq_tray_show(void) {
    if (!g_bus) return 0;
    if (!g_tray_wanted) {
        g_tray_wanted = true;
        g_main_context_invoke(g_ctx, show_item, NULL);
    }
    GVariant *r = call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "NameHasOwner", g_variant_new("(s)", WATCHER), 2000);
    gboolean there = FALSE;
    if (r) {
        g_variant_get(r, "(b)", &there);
        g_variant_unref(r);
    }
    return there ? 1u : 0u;
}

void kliq_tray_recording(int64_t seconds, uint32_t paused) {
    int64_t was = atomic_exchange(&g_recording, seconds);
    bool turned = atomic_exchange(&g_paused, paused != 0) != (paused != 0);
    if (!g_bus || !g_tray_wanted || (was == seconds && !turned)) return;
    if ((was < 0) != (seconds < 0) || turned) g_dbus_connection_emit_signal(g_bus, NULL, ITEM_PATH, "org.kde.StatusNotifierItem", "NewIcon", NULL, NULL);
    g_dbus_connection_emit_signal(g_bus, NULL, ITEM_PATH, "org.kde.StatusNotifierItem", "NewToolTip", NULL, NULL);
}

static gboolean menu_changed(gpointer data) {
    (void)data;
    atomic_store(&g_menu_dirty, false);
    g_mutex_lock(&g_menu_mu);
    uint32_t revision = ++g_revision;
    g_mutex_unlock(&g_menu_mu);
    g_dbus_connection_emit_signal(g_bus, NULL, MENU_PATH, "com.canonical.dbusmenu", "LayoutUpdated", g_variant_new("(ui)", revision, 0), NULL);
    return G_SOURCE_REMOVE;
}

static void touch_menu(void) {
    if (!g_bus || atomic_exchange(&g_menu_dirty, true)) return;
    // A moment later, when all the lines are in.
    GSource *s = g_timeout_source_new(50);
    g_source_set_callback(s, menu_changed, NULL, NULL);
    g_source_attach(s, g_ctx);
    g_source_unref(s);
}

void kliq_tray_reset(void) {
    g_mutex_lock(&g_menu_mu);
    for (uint32_t i = 0; i < g_menu_count; i++) if (g_menu[i].png) g_bytes_unref(g_menu[i].png);
    g_menu_count = g_group = 0;
    g_mutex_unlock(&g_menu_mu);
    touch_menu();
}

static void add_line(Line line, const uint8_t *label, size_t len) {
    char *text = kliq_linux_text(label, len);
    if (!text) return;
    g_strlcpy(line.text, text, sizeof line.text);
    free(text);
    g_mutex_lock(&g_menu_mu);
    if (g_menu_count < MAX_ITEMS) {
        line.parent = g_group;
        g_menu[g_menu_count++] = line;
        if (line.group) g_group = g_menu_count;
    }
    g_mutex_unlock(&g_menu_mu);
    touch_menu();
}

void kliq_tray_group(const uint8_t *label, size_t label_len) { add_line((Line){ .group = true }, label, label_len); }
void kliq_tray_group_end(void) {
    g_mutex_lock(&g_menu_mu);
    g_group = 0;
    g_mutex_unlock(&g_menu_mu);
}

void kliq_tray_picture(const uint8_t *rgba, size_t len, uint32_t w, uint32_t h) {
    if (!rgba || w == 0 || h == 0 || len < (size_t)w * h * 4) return;
    png_image img = { .version = PNG_IMAGE_VERSION, .width = w, .height = h, .format = PNG_FORMAT_RGBA };
    png_alloc_size_t n = PNG_IMAGE_PNG_SIZE_MAX(img);
    uint8_t *png = malloc(n);
    if (!png) return;
    bool ok = png_image_write_to_memory(&img, png, &n, 0, rgba, 0, NULL) != 0;
    GBytes *bytes = ok ? g_bytes_new(png, n) : NULL;
    free(png);
    g_mutex_lock(&g_menu_mu);
    if (bytes && g_menu_count > 0 && !g_menu[g_menu_count - 1].png) {
        g_menu[g_menu_count - 1].png = bytes;
        bytes = NULL;
    }
    g_mutex_unlock(&g_menu_mu);
    if (bytes) g_bytes_unref(bytes);
}

void kliq_tray_item(uint32_t id, const uint8_t *label, size_t label_len, uint32_t key, uint32_t mods, uint32_t checked) {
    (void)key;  // panels show dbusmenu shortcuts badly or not at all; Settings lists them
    (void)mods;
    add_line((Line){ .id = id, .checked = checked != 0 }, label, label_len);
}

// Start

static gpointer bus_thread(gpointer data) {
    (void)data;
    g_main_context_push_thread_default(g_ctx);
    static const GDBusInterfaceVTable app = { .method_call = app_call };
    export("/app/kliq/Kliq", APP_XML, &app);
    g_bus_watch_name_on_connection(g_bus, WATCHER, G_BUS_NAME_WATCHER_FLAGS_NONE, on_watcher, NULL, NULL, NULL);
    g_dbus_connection_signal_subscribe(g_bus, PORTAL, "org.freedesktop.portal.Settings", "SettingChanged", PORTAL_PATH, NULL,
        G_DBUS_SIGNAL_FLAGS_NONE, on_setting, NULL, NULL);
    g_dbus_connection_signal_subscribe(g_bus, PORTAL, "org.freedesktop.portal.GlobalShortcuts", "Activated", PORTAL_PATH, NULL,
        G_DBUS_SIGNAL_FLAGS_NONE, on_activated, NULL, NULL);
    g_main_loop_run(g_main_loop_new(g_ctx, FALSE));
    return NULL;
}

bool kliq_bus_start(const char *ask) {
    g_bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    if (!g_bus) {  // no tray, dialogs or portals, but X11 captures still work
        if (ask) act(ask);
        return true;
    }
    g_dbus_connection_set_exit_on_close(g_bus, FALSE);
    // 4: don't wait in line. The answer 1 means the name is ours.
    GVariant *r = call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName", g_variant_new("(su)", APP_ID, 4u), 5000);
    guint32 got = 1;
    if (r) {
        g_variant_get(r, "(u)", &got);
        g_variant_unref(r);
    }
    if (got != 1) {
        r = call(APP_ID, "/app/kliq/Kliq", APP_ID, "Do", g_variant_new("(s)", ask ? ask : ""), 5000);
        if (r) g_variant_unref(r);
        return false;
    }
    // Newer portals want to know which program is asking; older ones don't have this call.
    r = call(PORTAL, PORTAL_PATH, "org.freedesktop.host.portal.Registry", "Register",
        g_variant_new("(s@a{sv})", APP_ID, g_variant_new_array(G_VARIANT_TYPE("{sv}"), NULL, 0)), 3000);
    if (r) g_variant_unref(r);
    r = call(PORTAL, PORTAL_PATH, "org.freedesktop.portal.Settings", "Read", g_variant_new("(ss)", "org.freedesktop.appearance", "color-scheme"), 3000);
    if (r) {
        GVariant *v = g_variant_get_child_value(r, 0);
        atomic_store(&g_dark, says_dark(v));
        g_variant_unref(v);
        g_variant_unref(r);
    }
    g_shortcuts = kliq_linux_wayland() && portal_version("org.freedesktop.portal.GlobalShortcuts") > 0;
    g_ctx = g_main_context_new();
    g_thread_unref(g_thread_new("kliq-bus", bus_thread, NULL));
    if (ask) act(ask);
    return true;
}

// File dialogs

static size_t chosen(GVariant *r, uint8_t *out, size_t cap) {
    if (!r) return 0;
    const char **uris = NULL;
    size_t n = 0;
    if (g_variant_lookup(r, "uris", "^a&s", &uris) && uris[0]) {
        char *path = g_filename_from_uri(uris[0], NULL, NULL);
        n = kliq_linux_copy_text(path, out, cap);
        g_free(path);
    }
    g_free(uris);
    g_variant_unref(r);
    return n;
}

static void start_in(GVariantBuilder *o, const uint8_t *dir, size_t len) {
    char *path = kliq_linux_text(dir, len);
    if (path && path[0]) g_variant_builder_add(o, "{sv}", "current_folder", g_variant_new_bytestring(path));
    free(path);
}

size_t kliq_save_dialog(const uint8_t *name, size_t name_len, const uint8_t *dir, size_t dir_len, uint8_t *out, size_t cap) {
    GVariantBuilder o;
    g_variant_builder_init(&o, G_VARIANT_TYPE_VARDICT);
    char *file = kliq_linux_text(name, name_len);
    if (file) g_variant_builder_add(&o, "{sv}", "current_name", g_variant_new_string(file));
    free(file);
    start_in(&o, dir, dir_len);
    GPtrArray *args = args_new();
    g_ptr_array_add(args, g_variant_new_string(""));
    g_ptr_array_add(args, g_variant_new_string("Save screenshot"));
    return chosen(portal("org.freedesktop.portal.FileChooser", "SaveFile", args, &o, 3600), out, cap);
}

size_t kliq_folder_dialog(const uint8_t *dir, size_t dir_len, uint8_t *out, size_t cap) {
    GVariantBuilder o;
    g_variant_builder_init(&o, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&o, "{sv}", "directory", g_variant_new_boolean(TRUE));
    start_in(&o, dir, dir_len);
    GPtrArray *args = args_new();
    g_ptr_array_add(args, g_variant_new_string(""));
    g_ptr_array_add(args, g_variant_new_string("Choose a folder"));
    return chosen(portal("org.freedesktop.portal.FileChooser", "OpenFile", args, &o, 3600), out, cap);
}

void kliq_reveal(const uint8_t *path, size_t len) {
    char *p = kliq_linux_text(path, len), *uri = p ? g_filename_to_uri(p, NULL, NULL) : NULL;
    if (uri) {
        const char *uris[] = { uri, NULL };
        bool folder = g_file_test(p, G_FILE_TEST_IS_DIR);
        GVariant *r = call("org.freedesktop.FileManager1", "/org/freedesktop/FileManager1", "org.freedesktop.FileManager1",
            folder ? "ShowFolders" : "ShowItems", g_variant_new("(^ass)", uris, ""), 5000);
        if (r) g_variant_unref(r);
        else if (folder) g_app_info_launch_default_for_uri(uri, NULL, NULL);
    }
    g_free(uri);
    free(p);
}

// Text recognition with Tesseract, a separate program the user installs

typedef struct Picture { const uint8_t *rgba; int32_t w, h; } Picture;
// A word, or for a moment a line: a place in the picture and its text.
typedef struct Found { uint32_t line; int32_t x0, y0, x1, y1; char *text; } Found;
typedef struct OcrJob { uint32_t ticket; Picture all; bool exact; } OcrJob;
static GMutex g_ocr_mu;
static char *g_ocr_text, *g_ocr_words;
static uint32_t g_ocr_ticket, g_ocr_done;

static const uint8_t *pixel(Picture p, int32_t x, int32_t y) { return p.rgba + ((size_t)y * (size_t)p.w + (size_t)x) * 4; }
static int32_t apart(const uint8_t *a, const uint8_t *b) { return MAX(MAX(abs(a[0] - b[0]), abs(a[1] - b[1])), abs(a[2] - b[2])); }

static void forget_word(gpointer w) { g_free(((Found *)w)->text); }

// Runs Tesseract over a picture in one of the plain formats. Its answer holds the text, and a table
// with the places.
static char *tesseract(GBytes *picture, bool exact) {
    static const char *const usual[] = { "tesseract", "stdin", "stdout", "-c", "tessedit_create_txt=1", "-c", "tessedit_create_tsv=1", NULL };
    // 11: text in any place and no order, which is what a screen is. Without the lists of words.
    static const char *const letters[] = { "tesseract", "stdin", "stdout", "--psm", "11", "-c", "load_system_dawg=0", "-c", "load_freq_dawg=0", "-c", "tessedit_create_tsv=1", NULL };
    GSubprocessLauncher *l = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE);
    // Parts are read at the same time. One of them is no quicker with more threads.
    if (exact) g_subprocess_launcher_setenv(l, "OMP_THREAD_LIMIT", "1", TRUE);
    GSubprocess *p = g_subprocess_launcher_spawnv(l, exact ? letters : usual, NULL);
    GBytes *said = NULL;
    char *out = NULL;
    if (p && g_subprocess_communicate(p, picture, NULL, &said, NULL, NULL) && g_subprocess_get_successful(p) && said) {
        gsize n = 0;
        const char *s = g_bytes_get_data(said, &n);
        out = g_utf8_make_valid(s ? s : "", (gssize)n);
    }
    if (said) g_bytes_unref(said);
    if (p) g_object_unref(p);
    g_object_unref(l);
    return out;
}

// Splits an answer into its text and its words. The table has twelve columns: the kind of row, five
// numbers that count, the place, how sure it is, and the word.
static char *split_answer(const char *said, GArray *words) {
    GString *text = g_string_new(NULL);
    char **rows = g_strsplit(said, "\n", -1), last[64] = "";
    uint32_t line = 0;
    for (char **r = rows; *r; r++) {
        char **c = g_strsplit(*r, "\t", 12);
        if (g_strv_length(c) < 12) {
            g_string_append(text, *r);
            if (r[1]) g_string_append_c(text, '\n');
        } else if (strcmp(c[0], "5") == 0) {
            char here[64];
            g_snprintf(here, sizeof here, "%s %s %s", c[2], c[3], c[4]);
            int32_t x = atoi(c[6]), y = atoi(c[7]);
            GString *word = g_string_new(NULL);
            for (const char *t = c[11]; *t; t = g_utf8_next_char(t)) if (!g_unichar_isspace(g_utf8_get_char(t))) g_string_append_unichar(word, g_utf8_get_char(t));
            if (word->len > 0) {
                if (words->len > 0 && strcmp(here, last) != 0) line++;
                g_strlcpy(last, here, sizeof last);
                g_array_append_val(words, ((Found){ .line = line, .x0 = x, .y0 = y, .x1 = x + atoi(c[8]), .y1 = y + atoi(c[9]), .text = g_strdup(word->str) }));
            }
            g_string_free(word, TRUE);
        }
        g_strfreev(c);
    }
    g_strfreev(rows);
    return g_strstrip(g_string_free(text, FALSE));
}

// Places. Tesseract is often wrong by some pixels, and by whole letters where it cuts a word in two.
// The picture shows better where the ink is: a row or a column that is all one colour has none.

static bool inked(Picture p, int32_t x, int32_t y, int32_t dx, int32_t dy, int32_t n) {
    if (x < 0 || y < 0 || x >= p.w || y >= p.h) return false;
    uint8_t low[3] = { 255, 255, 255 }, high[3] = { 0, 0, 0 };
    for (; n-- > 0 && x < p.w && y < p.h; x += dx, y += dy) {
        const uint8_t *c = pixel(p, x, y);
        for (int k = 0; k < 3; k++) { low[k] = MIN(low[k], c[k]); high[k] = MAX(high[k], c[k]); }
    }
    return apart(low, high) > 24;
}

// Moves an edge outwards over the ink that follows, across gaps of up to `gap`, at most to `end`.
static int32_t follow(Picture p, int32_t from, int32_t end, int32_t y, int32_t n, int32_t gap) {
    int32_t step = end < from ? -1 : 1, edge = from;
    for (int32_t x = from; x != end && abs(x - edge) <= gap; x += step)
        if (inked(p, step < 0 ? x - 1 : x, y, 0, 1, n)) edge = x + step;
    return edge;
}

static int by_size(const void *a, const void *b) { return *(const int32_t *)a - *(const int32_t *)b; }

// Whether two words that stand this close are parts of one, `high` being the height of the line. A
// space is hardly ever less than a quarter of that. Typewriter fonts have wide gaps beside narrow
// signs, so there what the words say helps: a sentence doesn't go on in small letters after its dot.
static bool belongs_together(const char *a, const char *b, int32_t gap, int32_t high) {
    static const char links[] = "-_@=/";
    bool plain = true;  // two ordinary words, which small print can bring close
    for (const char *c = a; *c; c++) plain = plain && !g_ascii_isdigit(*c) && !g_ascii_ispunct(*c);
    for (const char *c = b; *c; c++) plain = plain && !g_ascii_isdigit(*c) && !g_ascii_ispunct(*c);
    if (gap <= MAX(high / (plain ? 9 : 5), 1)) return true;
    char end = a[strlen(a) - 1];
    if (gap * 20 > high * 9 || !a[1] || !b[1]) return false;
    return (end == '.' && (g_ascii_islower(*b) || g_ascii_isdigit(*b) || strchr(b, '@'))) || strchr(links, end) || strchr(links, *b);
}

// Puts the words of one line where their ink is. With `join`, two of them become one when there is
// no room for a space in between.
static void tidy_line(Picture p, GArray *out, Found *w, uint32_t n, bool join) {
    int32_t top = p.h, bottom = 0, *highs = g_new(int32_t, n);
    for (uint32_t i = 0; i < n; i++) highs[i] = w[i].y1 - w[i].y0;
    qsort(highs, n, sizeof *highs, by_size);
    int32_t high = MAX(highs[n / 2], 4);
    g_free(highs);
    for (uint32_t i = 0; i < n; i++) {
        if (w[i].y1 - w[i].y0 > high * 2) continue;
        top = MIN(top, w[i].y0);
        bottom = MAX(bottom, w[i].y1);
    }
    high = MAX(bottom - top, 4);
    // A little more than the line, or a letter as high as the line looks like one colour.
    top = MAX(top - 2, 0);
    bottom = MIN(bottom + 2, p.h);
    w[0].x0 = follow(p, w[0].x0, MAX(w[0].x0 - high * 3 / 2, 0), top, bottom - top, high / 3);
    w[n - 1].x1 = follow(p, w[n - 1].x1, MIN(w[n - 1].x1 + high * 3 / 2, p.w), top, bottom - top, high / 3);
    uint32_t begin = out->len;
    g_array_append_val(out, w[0]);
    for (uint32_t i = 1; i < n; i++) {
        Found *a = &g_array_index(out, Found, out->len - 1), *b = &w[i];
        // The widest gap that touches the space between the two is where one ends and the other begins.
        int32_t from = MAX(a->x1 - high / 2, a->x0), to = MIN(b->x0 + high / 2, b->x1), best = 0, best_at = a->x1, run = 0;
        for (int32_t x = from; x <= to; x++) {
            if (x < to && !inked(p, x, top, 0, 1, bottom - top)) { run++; continue; }
            if (run > best && x > a->x1 - 1 && x - run < b->x0 + 1) { best = run; best_at = x - run; }
            run = 0;
        }
        if (join && belongs_together(a->text, b->text, best, high)) {
            char *both = g_strconcat(a->text, b->text, NULL);
            g_free(a->text);
            g_free(b->text);
            *a = (Found){ .line = a->line, .x0 = a->x0, .y0 = MIN(a->y0, b->y0), .x1 = MAX(a->x1, b->x1), .y1 = MAX(a->y1, b->y1), .text = both };
            continue;
        }
        if (best > 0) {
            a->x1 = MAX(a->x1, best_at);
            b->x0 = MIN(b->x0, best_at + best);
        }
        g_array_append_val(out, *b);
    }
    for (uint32_t i = begin; i < out->len; i++) {
        Found *a = &g_array_index(out, Found, i);
        for (int32_t k = 0; k < high / 3 && inked(p, a->x0, a->y0 - 1, 1, 0, a->x1 - a->x0); k++) a->y0--;
        for (int32_t k = 0; k < high / 3 && inked(p, a->x0, a->y1, 1, 0, a->x1 - a->x0); k++) a->y1++;
        // The palest edge of a letter.
        a->x0 = MAX(a->x0 - 1, 0);
        a->y0 = MAX(a->y0 - 1, 0);
        a->x1 = MIN(a->x1 + 1, p.w);
        a->y1 = MIN(a->y1 + 1, p.h);
    }
}

static GArray *tidy(Picture p, GArray *words, bool join) {
    GArray *out = g_array_new(FALSE, FALSE, sizeof(Found));
    g_array_set_clear_func(out, forget_word);
    for (uint32_t i = 0, n; i < words->len; i += n) {
        Found *w = &g_array_index(words, Found, i);
        for (n = 1; i + n < words->len && w[n].line == w->line; n++) {}
        tidy_line(p, out, w, n, join);
    }
    g_array_free(words, TRUE);  // its texts live on in `out`
    return out;
}

// Reading exactly. A screen has light and dark parts, buttons and bubbles, and Tesseract looks for
// dark text on light paper. So everything becomes that first: how far each pixel is from the colour
// behind it. That colour is the one of the nearest small square without any drawing in it; lines of
// letters are thinner than such a square.

#define SQUARE 6

static uint8_t *on_paper(Picture p) {
    size_t w = (size_t)p.w, size = w * (size_t)p.h;
    uint32_t *behind = g_try_malloc_n(size, 4);
    uint16_t *far = g_try_malloc_n(size, 2);
    uint8_t *out = g_try_malloc(size);
    int32_t *rows = g_new0(int32_t, w);
    if (!behind || !far || !out) { g_free(behind); g_free(far); g_free(out); g_free(rows); return NULL; }
    memset(far, 0xff, size * 2);
    for (int32_t y = 0; y < p.h; y++) {
        int32_t same = 0;
        for (int32_t x = p.w - 1; x >= 0; x--) {
            const uint8_t *c = pixel(p, x, y);
            same = x + 1 < p.w && apart(c, c + 4) <= 3 ? same + 1 : 1;
            rows[x] = same < SQUARE ? 0 : y > 0 && rows[x] > 0 && apart(c, c - w * 4) <= 3 ? rows[x] + 1 : 1;
            for (int32_t up = rows[x] < SQUARE ? SQUARE : rows[x] == SQUARE ? SQUARE - 1 : 0; up >= 0 && up < SQUARE; up--)
                for (int32_t k = 0; k < SQUARE; k++) {
                    size_t at = (size_t)(y - up) * w + (size_t)(x + k);
                    if (far[at] == 0) continue;
                    far[at] = 0;
                    memcpy(&behind[at], pixel(p, x + k, y - up), 4);
                }
        }
    }
    g_free(rows);
    // The nearest square is found by passing it on, once in each direction.
#define PASS(from) do { size_t f = (from); if (far[f] < 0xfffe && far[f] + 1 < far[at]) { far[at] = (uint16_t)(far[f] + 1); behind[at] = behind[f]; } } while (0)
    for (size_t at = 0; at < size; at++) {
        if (at >= w) PASS(at - w);
        if (at % w > 0) PASS(at - 1);
    }
    for (size_t at = size; at-- > 0;) {
        if (at + w < size) PASS(at + w);
        if (at % w + 1 < w) PASS(at + 1);
    }
#undef PASS
    for (size_t at = 0; at < size; at++)
        out[at] = far[at] == 0xffff ? p.rgba[at * 4 + 1] : (uint8_t)(255 - MAX(apart(p.rgba + at * 4, (const uint8_t *)&behind[at]) - 4, 0));
    g_free(behind);
    g_free(far);
    return out;
}

// Pale print next to black print gets lost, so it is made darker where nothing around it is dark.
static void darken_pale(uint8_t *paper, int32_t w, int32_t h) {
    const int32_t wide = 32, tall = 16, across = (w + wide - 1) / wide, down = (h + tall - 1) / tall;
    uint8_t *ink = g_malloc0((size_t)across * (size_t)down);
    for (int32_t y = 0; y < h; y++)
        for (int32_t x = 0; x < w; x++) {
            uint8_t *most = &ink[(y / tall) * across + x / wide];
            *most = MAX(*most, (uint8_t)(255 - paper[(size_t)y * (size_t)w + (size_t)x]));
        }
    for (int32_t ty = 0; ty < down; ty++)
        for (int32_t tx = 0; tx < across; tx++) {
            int32_t most = 0;
            for (int32_t y = MAX(ty - 1, 0); y <= MIN(ty + 1, down - 1); y++)
                for (int32_t x = MAX(tx - 1, 0); x <= MIN(tx + 1, across - 1); x++) most = MAX(most, ink[y * across + x]);
            if (most < 20 || most >= 200) continue;
            for (int32_t y = ty * tall; y < MIN((ty + 1) * tall, h); y++)
                for (int32_t x = tx * wide; x < MIN((tx + 1) * wide, w); x++) {
                    uint8_t *c = &paper[(size_t)y * (size_t)w + (size_t)x];
                    *c = (uint8_t)(255 - (255 - *c) * 200 / most);
                }
        }
    g_free(ink);
}

// Whether the text is small: Tesseract reads best when lines are about 25 pixels high. In strips a few
// letters wide, rows with ink that follow each other are as high as the letters.
static bool is_small(const uint8_t *paper, int32_t w, int32_t h) {
    uint32_t count[64] = { 0 }, all = 0;
    for (int32_t left = 0; left < w; left += 48) {
        int32_t run = 0;
        for (int32_t y = 0; y <= h; y++) {
            uint32_t ink = 0;
            for (int32_t x = left; y < h && x < MIN(left + 48, w); x++) ink += paper[(size_t)y * (size_t)w + (size_t)x] < 160;
            if (ink > 0) { run++; continue; }
            if (run >= 5 && run < 64) { count[run]++; all++; }
            run = 0;
        }
    }
    uint32_t below = 0;
    int32_t middle = 0;
    while (middle < 63 && below * 2 < all) below += count[++middle];
    return middle < 16;
}

// The paper as a file, twice as large if `twice`, with a soft step between pixels.
static GBytes *enlarged(const uint8_t *paper, int32_t w, int32_t h, bool twice) {
    int32_t by = twice ? 2 : 1;
    char head[48];
    size_t n = (size_t)g_snprintf(head, sizeof head, "P5 %d %d 255\n", w * by, h * by), size = (size_t)(w * by) * (size_t)(h * by);
    uint8_t *file = g_try_malloc(n + size), *to = file + n;
    if (!file) return NULL;
    memcpy(file, head, n);
    if (!twice) memcpy(to, paper, size);
    for (int32_t y = 0; twice && y < h * 2; y++) {
        const uint8_t *near = paper + (size_t)(y / 2) * (size_t)w, *next = paper + (size_t)CLAMP(y / 2 + (y % 2 ? 1 : -1), 0, h - 1) * (size_t)w;
        for (int32_t x = 0; x < w * 2; x++) {
            int32_t a = x / 2, b = CLAMP(a + (x % 2 ? 1 : -1), 0, w - 1);
            *to++ = (uint8_t)((9 * near[a] + 3 * near[b] + 3 * next[a] + next[b] + 8) / 16);
        }
    }
    return g_bytes_new_take(file, n + size);
}

// Part of a picture between two of its rows, and the words in it.
typedef struct Part { Picture all; int32_t top, bottom; GArray *words; } Part;

static void read_part(gpointer data, gpointer unused) {
    (void)unused;
    Part *t = data;
    // Some rows more on both sides, so that a line beside the cut is whole in the part it belongs to.
    int32_t from = MAX(t->top - 40, 0), to = MIN(t->bottom + 40, t->all.h);
    Picture p = { pixel(t->all, 0, from), t->all.w, to - from };
    uint8_t *paper = on_paper(p);
    if (!paper) return;
    darken_pale(paper, p.w, p.h);
    bool twice = is_small(paper, p.w, p.h);
    GBytes *file = enlarged(paper, p.w, p.h, twice);
    g_free(paper);
    char *said = file ? tesseract(file, true) : NULL;
    if (file) g_bytes_unref(file);
    if (!said) return;
    GArray *words = g_array_new(FALSE, FALSE, sizeof(Found));
    g_free(split_answer(said, words));
    g_free(said);
    for (guint i = 0; i < words->len;) {
        Found *w = &g_array_index(words, Found, i);
        if (twice) { w->x0 /= 2; w->y0 /= 2; w->x1 = (w->x1 + 1) / 2; w->y1 = (w->y1 + 1) / 2; }
        w->y0 += from;
        w->y1 += from;
        int32_t middle = (w->y0 + w->y1) / 2;
        if (middle >= t->top && middle < t->bottom) { i++; continue; }
        g_free(w->text);
        g_array_remove_index(words, i);
    }
    t->words = tidy(t->all, words, true);
}

// Where to cut below `top`: a row without anything in it if there is one, else the calmest.
static int32_t cut_below(Picture p, int32_t top) {
    const int32_t least = 200, most = 400;
    if (p.h - top <= most) return p.h;
    int32_t best = 0;
    uint32_t calmest = UINT32_MAX;
    for (int32_t y = top + most; y > top + least && calmest > 0; y--) {
        uint32_t steps = 0;
        for (int32_t x = 1; x < p.w; x++) steps += apart(pixel(p, x, y), pixel(p, x - 1, y)) > 12;
        if (steps < calmest) { calmest = steps; best = y; }
    }
    return best;
}

// A tall picture is read in parts at the same time. False when a part could not be read.
static bool read_exactly(Picture p, GArray **words) {
    GArray *parts = g_array_new(FALSE, FALSE, sizeof(Part));
    for (int32_t top = 0, next; top < p.h; top = next) {
        next = cut_below(p, top);
        g_array_append_val(parts, ((Part){ .all = p, .top = top, .bottom = next }));
    }
    GThreadPool *pool = g_thread_pool_new(read_part, NULL, (gint)CLAMP(g_get_num_processors(), 1u, 4u), FALSE, NULL);
    for (guint i = 0; i < parts->len; i++) g_thread_pool_push(pool, &g_array_index(parts, Part, i), NULL);
    g_thread_pool_free(pool, FALSE, TRUE);
    bool ok = true;
    uint32_t line = 0;
    for (guint i = 0; i < parts->len; i++) {
        GArray *some = g_array_index(parts, Part, i).words;
        if (!some) { ok = false; continue; }
        uint32_t first = line;
        for (guint k = 0; k < some->len; k++) {
            Found w = g_array_index(some, Found, k);
            w.line += first;
            line = w.line + 1;
            g_array_append_val(*words, w);
        }
        g_array_set_clear_func(some, NULL);
        g_array_free(some, TRUE);
    }
    g_array_free(parts, TRUE);
    return ok;
}

static char *read_usually(Picture p, GArray **words) {
    // The simplest format there is: a line of text, then the raw colours.
    char head[48];
    size_t n = (size_t)g_snprintf(head, sizeof head, "P6 %d %d 255\n", p.w, p.h), size = (size_t)p.w * (size_t)p.h;
    uint8_t *ppm = g_malloc(n + size * 3);
    memcpy(ppm, head, n);
    for (size_t i = 0; i < size; i++) memcpy(ppm + n + i * 3, p.rgba + i * 4, 3);
    GBytes *file = g_bytes_new_take(ppm, n + size * 3);
    char *said = tesseract(file, false), *text = NULL;
    g_bytes_unref(file);
    if (!said) return NULL;
    GArray *raw = g_array_new(FALSE, FALSE, sizeof(Found));
    text = split_answer(said, raw);
    g_free(said);
    g_array_free(*words, TRUE);
    *words = tidy(p, raw, false);
    return text;
}

static gpointer ocr_thread(gpointer data) {
    OcrJob *job = data;
    GArray *words = g_array_new(FALSE, FALSE, sizeof(Found));
    g_array_set_clear_func(words, forget_word);
    GString *lines = g_string_new(NULL), *rows = g_string_new(NULL);
    char *text = NULL;
    bool ok = true;
    if (job->exact) ok = read_exactly(job->all, &words); else ok = (text = read_usually(job->all, &words)) != NULL;
    for (guint i = 0; i < words->len; i++) {
        const Found *w = &g_array_index(words, Found, i);
        g_string_append_printf(rows, "%u %d %d %d %d %s\n", w->line, w->x0, w->y0, w->x1 - w->x0, w->y1 - w->y0, w->text);
        if (i > 0) g_string_append_c(lines, w[-1].line == w->line ? ' ' : '\n');
        g_string_append(lines, w->text);
    }
    if (job->exact && ok) text = g_strdup(lines->str);
    g_string_free(lines, TRUE);
    g_array_free(words, TRUE);
    g_mutex_lock(&g_ocr_mu);
    // An earlier one that took longer doesn't replace a later one.
    if (job->ticket > g_ocr_done) {
        g_ocr_done = job->ticket;
        g_free(g_ocr_text);
        g_free(g_ocr_words);
        g_ocr_text = text;
        g_ocr_words = ok ? g_strdup(rows->str) : NULL;
        text = NULL;
    }
    g_mutex_unlock(&g_ocr_mu);
    g_free(text);
    g_string_free(rows, TRUE);
    kliq_linux_push(KLIQ_EVENT_OCR, job->ticket, kliq_now_ns());
    free((void *)job->all.rgba);
    g_free(job);
    return NULL;
}

uint32_t kliq_ocr_start(const uint8_t *rgba, size_t len, uint32_t w, uint32_t h, uint32_t exact) {
    if (!rgba || w == 0 || h == 0 || w > INT32_MAX / 4 || h > INT32_MAX / 4 || len < (size_t)w * h * 4) return 0;
    char *program = g_find_program_in_path("tesseract");
    if (!program) return 0;
    g_free(program);
    size_t size = (size_t)w * h * 4;
    uint8_t *copy = malloc(size);
    if (!copy) return 0;
    memcpy(copy, rgba, size);
    OcrJob *job = g_new0(OcrJob, 1);
    *job = (OcrJob){ .ticket = ++g_ocr_ticket, .all = { copy, (int32_t)w, (int32_t)h }, .exact = exact != 0 };
    uint32_t ticket = job->ticket;
    g_thread_unref(g_thread_new("kliq-ocr", ocr_thread, job));
    return ticket;
}

static size_t ocr_answer(char *const *which, uint8_t *out, size_t cap) {
    g_mutex_lock(&g_ocr_mu);
    size_t n = kliq_linux_copy_text(*which, out, cap);
    g_mutex_unlock(&g_ocr_mu);
    return n;
}

size_t kliq_ocr_text(uint8_t *out, size_t cap) { return ocr_answer(&g_ocr_text, out, cap); }
size_t kliq_ocr_words(uint8_t *out, size_t cap) { return ocr_answer(&g_ocr_words, out, cap); }
