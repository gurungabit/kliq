// Newer versions: fetching with curl, and the install script that comes in every download.
#include "kliq_linux.h"
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static atomic_bool g_busy;

static void finish(uint32_t id) {
    atomic_store(&g_busy, false);
    kliq_linux_push(KLIQ_EVENT_UPDATE, id, kliq_now_ns());
}

// Where install.sh puts the program. Any other copy stays as it is.
static char *home_of_kliq(void) { return g_build_filename(g_get_home_dir(), ".local", "opt", "kliq", "kliq", NULL); }

static bool installed(void) {
    char *want = home_of_kliq(), *folder = g_path_get_dirname(want);
    struct stat here, there;
    bool ok = stat("/proc/self/exe", &here) == 0 && stat(want, &there) == 0 && here.st_ino == there.st_ino && here.st_dev == there.st_dev
        && access(folder, W_OK) == 0;
    g_free(folder);
    g_free(want);
    return ok;
}

size_t kliq_update_ending(uint8_t *out, size_t cap) {
#ifdef __aarch64__
    const char *ending = "-linux-aarch64.tar.gz";
#else
    const char *ending = "-linux-x86_64.tar.gz";
#endif
    return kliq_linux_copy_text(installed() ? ending : "", out, cap);
}

static bool run(const char *const *args) {
    GSubprocess *p = g_subprocess_newv(args, G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL);
    bool ok = p && g_subprocess_wait_check(p, NULL, NULL);
    if (p) g_object_unref(p);
    return ok;
}

typedef struct Fetch { char *url, *path; uint64_t most; } Fetch;

static void *fetch_thread(void *arg) {
    Fetch *f = arg;
    char most[32];
    g_snprintf(most, sizeof most, "%" G_GUINT64_FORMAT, (guint64)f->most);
    const char *only = g_str_has_prefix(f->url, "http://127.0.0.1:") ? "=http" : "=https";
    const char *args[] = { "curl", "-q", "-fsSL", "--proto", only, "--proto-redir", only, "--connect-timeout", "30", "--max-time", "900",
        "--max-filesize", most, "-A", "Kliq", "-o", f->path, "--", f->url, NULL };
    struct stat st;
    // An older curl only looks at the size the server gives.
    bool ok = run(args) && stat(f->path, &st) == 0 && (uint64_t)st.st_size <= f->most;
    if (!ok) unlink(f->path);
    free(f->url);
    free(f->path);
    free(f);
    finish(ok ? KLIQ_UPDATE_FETCHED : KLIQ_UPDATE_LOST);
    return NULL;
}

static bool start(void *(*what)(void *), void *arg) {
    pthread_t thread;
    if (pthread_create(&thread, NULL, what, arg) != 0) return false;
    pthread_detach(thread);
    return true;
}

uint32_t kliq_fetch(const uint8_t *url, size_t url_len, const uint8_t *path, size_t path_len, uint64_t most) {
    char *from = kliq_linux_text(url, url_len), *to = kliq_linux_text(path, path_len);
    Fetch *f = calloc(1, sizeof *f);
    bool allowed = from && to && f && (g_str_has_prefix(from, "https://") || g_str_has_prefix(from, "http://127.0.0.1:"));
    if (allowed && !atomic_exchange(&g_busy, true)) {
        *f = (Fetch){ from, to, most };
        if (start(fetch_thread, f)) return 1;
        atomic_store(&g_busy, false);
    }
    free(from);
    free(to);
    free(f);
    return 0;
}

static void *place_thread(void *arg) {
    char *file = arg, *above = g_path_get_dirname(file), *dir = g_build_filename(above, "unpacked", NULL);
    char *script = g_build_filename(dir, "install.sh", NULL);
    const char *clear[] = { "rm", "-rf", "--", dir, NULL };
    // The archive has one folder with everything in it.
    const char *unpack[] = { "tar", "-xzf", file, "-C", dir, "--strip-components=1", "--no-same-owner", NULL };
    const char *install[] = { "sh", script, NULL };
    run(clear);
    bool ok = g_mkdir_with_parents(dir, 0700) == 0 && run(unpack) && run(install);
    run(clear);
    g_free(script);
    g_free(dir);
    g_free(above);
    free(file);
    finish(ok ? KLIQ_UPDATE_PLACED : KLIQ_UPDATE_REFUSED);
    return NULL;
}

uint32_t kliq_update_place(const uint8_t *file, size_t len) {
    char *path = installed() ? kliq_linux_text(file, len) : NULL;
    if (path && !atomic_exchange(&g_busy, true)) {
        if (start(place_thread, path)) return 1;
        atomic_store(&g_busy, false);
    }
    free(path);
    return 0;
}

uint32_t kliq_update_restart(void) {
    char pid[16], *program = home_of_kliq();
    g_snprintf(pid, sizeof pid, "%d", (int)getpid());
    // A session of its own, so that it doesn't end with this program.
    const char *args[] = { "setsid", "sh", "-c", "while kill -0 \"$1\" 2>/dev/null; do sleep 0.2; done; exec \"$2\" --login", "kliq-update", pid, program, NULL };
    // The toolkit was kept from seeing Wayland; the next Kliq has to find it again.
    GSubprocessLauncher *l = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE);
    if (kliq_linux_wayland_address()) g_subprocess_launcher_setenv(l, "WAYLAND_DISPLAY", kliq_linux_wayland_address(), TRUE);
    GSubprocess *p = g_subprocess_launcher_spawnv(l, args, NULL);
    g_object_unref(l);
    g_free(program);
    if (!p) return 0;
    g_object_unref(p);
    return 1;
}

void kliq_open_page(const uint8_t *url, size_t len) {
    char *page = kliq_linux_text(url, len);
    if (page && g_str_has_prefix(page, "http")) g_app_info_launch_default_for_uri(page, NULL, NULL);
    free(page);
}
