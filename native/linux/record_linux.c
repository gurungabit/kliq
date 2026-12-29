// Screen recording on Linux with GStreamer's own command, a separate program the user installs.
//
// `gst-launch-1.0` runs for as long as the recording and gets an interrupt to finish the file. It
// writes the MP4 in fragments and turns it into an ordinary one at the end, so a recording survives
// when the computer stops. If Kliq dies, the system sends that interrupt in its place.
//
// The command can't be told to pause. A pause ends it, going on starts it again with a file of its
// own, and at the end the parts are joined without encoding anything again.
#include "kliq_linux.h"
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#define FPS "30/1"
#define FD_IN_CHILD 3
// Sound and picture arrive at different times and wait for each other here. With less room they can
// block each other for good.
#define WAIT "queue max-size-time=10000000000 max-size-bytes=0 max-size-buffers=0"
// Left to itself GStreamer takes its clock from a sound device, and the picture loses frames whenever
// that one stutters.
#define LISTEN "pulsesrc provide-clock=false"

static bool has_element(const char *name) {
    GSubprocess *p = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL, "gst-inspect-1.0", "--exists", name, NULL);
    bool ok = p && g_subprocess_wait_check(p, NULL, NULL);
    if (p) g_object_unref(p);
    return ok;
}

// The first of these elements that is installed, or NULL.
static const char *first_of(const char *const *names) {
    for (; *names; names++) if (has_element(*names)) return *names;
    return NULL;
}

static const char *g_video, *g_sound;  // the encoders; found once and kept
static bool g_mixes, g_joins;

uint32_t kliq_record_can(void) {
    static const char *const video[] = { "x264enc", "vah264enc", "openh264enc", NULL };
    static const char *const sound[] = { "avenc_aac", "fdkaacenc", "voaacenc", "opusenc", NULL };
    if (!g_video) {
        char *program = g_find_program_in_path("gst-launch-1.0");
        bool ready = program && has_element("mp4mux") && has_element("h264parse") && has_element(kliq_linux_wayland() ? "pipewiresrc" : "ximagesrc");
        g_free(program);
        if (ready) g_video = first_of(video);
        if (g_video && has_element("pulsesrc")) g_sound = first_of(sound);
        g_mixes = g_sound && has_element("audiomixer");
        g_joins = g_video && has_element("splitmuxsrc");
    }
    return (g_video ? KLIQ_CAN_RECORD : 0u) | (g_video && g_sound ? KLIQ_CAN_RECORD_SOUND : 0u) | (g_mixes ? KLIQ_CAN_RECORD_MIC : 0u);
}

// Desktops have no switch for it.
uint32_t kliq_mic_access(void) { return g_mixes ? KLIQ_MIC_READY : KLIQ_MIC_NONE; }
void kliq_mic_ask(void) {}

typedef struct Recorder {
    KliqRecord what;
    int32_t left, top;       // of the display on the desktop
    uint32_t px_w, px_h;     // of the whole display
    char *path;
    GThread *thread;
    GMutex mu;
    GCond changed;           // stop or pause
    // Guarded by mu:
    GSubprocess *child;
    bool stop, pause;
    bool cut;                // the child was told to end for a pause
    _Atomic bool over;
} Recorder;
static Recorder *g_recorder;  // only touched on the UI thread

static void add(GPtrArray *a, const char *words) {
    char **each = g_strsplit(words, " ", -1);
    for (char **w = each; *w; w++) g_ptr_array_add(a, g_strdup(*w));
    g_strfreev(each);
}

static void addf(GPtrArray *a, const char *format, ...) G_GNUC_PRINTF(2, 3);
static void addf(GPtrArray *a, const char *format, ...) {
    va_list args;
    va_start(args, format);
    char *words = g_strdup_vprintf(format, args);
    va_end(args);
    add(a, words);
    g_free(words);
}

static void add_encoder(GPtrArray *a) {
    add(a, "!");
    g_ptr_array_add(a, g_strdup(g_sound));
    add(a, "! " WAIT " ! m.");
}

// The whole command. `node` is the PipeWire stream in a Wayland session.
static GPtrArray *command(const Recorder *r, uint32_t node, const char *path) {
    GPtrArray *a = g_ptr_array_new_with_free_func(g_free);
    const KliqRecord *k = &r->what;
    add(a, "gst-launch-1.0 -e mp4mux name=m fragment-duration=4000 fragment-mode=first-moov-then-finalise ! filesink");
    g_ptr_array_add(a, g_strdup_printf("location=%s", path));  // one word, whatever is in it
    if (kliq_linux_wayland()) {
        // Frames come only when something changes, so the last one is repeated.
        addf(a, "pipewiresrc fd=%d path=%u do-timestamp=true keepalive-time=500 ! videorate", FD_IN_CHILD, node);
        if (k->w < r->px_w || k->h < r->px_h)
            addf(a, "! videocrop left=%u top=%u right=%u bottom=%u", k->x, k->y, r->px_w - k->x - k->w, r->px_h - k->y - k->h);
    } else {
        int32_t x = r->left + (int32_t)k->x, y = r->top + (int32_t)k->y;
        addf(a, "ximagesrc use-damage=false show-pointer=true startx=%d starty=%d endx=%d endy=%d", x, y, x + (int32_t)k->w - 1, y + (int32_t)k->h - 1);
    }
    // What H.264 decoders everywhere can play.
    double big = MAX(k->w, k->h), small = MIN(k->w, k->h), scale = MIN(1.0, MIN(4096.0 / big, 2304.0 / small));
    uint32_t w = MAX((uint32_t)(k->w * scale) / 2 * 2, 16u), h = MAX((uint32_t)(k->h * scale) / 2 * 2, 16u);
    // A computer that is too slow drops frames here instead of falling behind.
    add(a, "! video/x-raw,framerate=" FPS " ! queue leaky=downstream max-size-buffers=5 max-size-bytes=0 max-size-time=0 ! videoconvert ! videoscale");
    addf(a, "! video/x-raw,format=%s,width=%u,height=%u,pixel-aspect-ratio=1/1,colorimetry=bt709", strcmp(g_video, "vah264enc") == 0 ? "NV12" : "I420", w, h);
    uint32_t kbits = MAX((uint32_t)((double)w * h * 1.6 / 1000), 1500u);
    if (strcmp(g_video, "x264enc") == 0) addf(a, "! x264enc speed-preset=veryfast bframes=0 key-int-max=60 bitrate=%u", kbits);
    else if (strcmp(g_video, "vah264enc") == 0) addf(a, "! vah264enc b-frames=0 key-int-max=60 bitrate=%u", kbits);
    else addf(a, "! openh264enc gop-size=60 bitrate=%u", kbits * 1000);
    add(a, "! h264parse ! " WAIT " ! m.");
    static const char plain[] = "! " WAIT " ! audioconvert ! audioresample ! audio/x-raw,rate=48000,channels=2";
    bool computer = k->sound && g_sound, mic = k->microphone && g_mixes;
    // The mixer also puts silence where a device delivers nothing.
    // Its rate is fixed, since it may start before it knows theirs, and parts that differ can't be joined.
    if ((computer || mic) && g_mixes) {
        add(a, "audiomixer name=a ! audio/x-raw,rate=48000,channels=2 ! audioconvert");
        add_encoder(a);
    }
    if (computer) {
        addf(a, LISTEN " device=@DEFAULT_MONITOR@ %s", plain);
        if (g_mixes) add(a, "! a."); else add_encoder(a);
    }
    if (mic) addf(a, LISTEN " device=@DEFAULT_SOURCE@ %s ! a.", plain);
    g_ptr_array_add(a, NULL);
    return a;
}

// Runs in the child before the program starts.
static void end_with_kliq(gpointer data) {
    (void)data;
    prctl(PR_SET_PDEATHSIG, SIGINT);
    signal(SIGPIPE, SIG_IGN);  // it still prints then, and nobody reads it
}

static bool stopped(Recorder *r) {
    g_mutex_lock(&r->mu);
    bool stop = r->stop;
    g_mutex_unlock(&r->mu);
    return stop;
}

// Runs the command to its end for one part of the recording. Returns how it went.
static uint32_t run(Recorder *r, int fd, uint32_t node, const char *path, bool first) {
    GSubprocessLauncher *l = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE);
    g_subprocess_launcher_setenv(l, "LC_ALL", "C", TRUE);  // its messages are read below
    // The signal comes when this thread ends, which waits for the child.
    g_subprocess_launcher_set_child_setup(l, end_with_kliq, NULL, NULL);
    if (fd >= 0) g_subprocess_launcher_take_fd(l, fd, FD_IN_CHILD);
    GPtrArray *args = command(r, node, path);
    GSubprocess *p = g_subprocess_launcher_spawnv(l, (const gchar *const *)args->pdata, NULL);
    g_ptr_array_free(args, TRUE);
    g_object_unref(l);
    if (!p) return KLIQ_RECORD_FAILED;
    g_mutex_lock(&r->mu);
    r->child = p;
    r->cut = r->pause;
    if (r->stop || r->pause) g_subprocess_send_signal(p, SIGINT);
    g_mutex_unlock(&r->mu);

    bool started = false;
    GDataInputStream *out = g_data_input_stream_new(g_subprocess_get_stdout_pipe(p));
    for (char *line; (line = g_data_input_stream_read_line(out, NULL, NULL, NULL)); g_free(line)) {
        if (started || !strstr(line, "to PLAYING")) continue;
        started = true;
        kliq_linux_push(KLIQ_EVENT_RECORD, first ? KLIQ_RECORD_STARTED : KLIQ_RECORD_RESUMED, kliq_now_ns());
    }
    g_object_unref(out);
    bool ok = g_subprocess_wait_check(p, NULL, NULL);
    g_mutex_lock(&r->mu);
    r->child = NULL;
    bool stop = r->stop, cut = r->cut;
    g_mutex_unlock(&r->mu);
    g_object_unref(p);
    if (!started) return KLIQ_RECORD_FAILED;
    if (ok) return stop ? KLIQ_RECORD_DONE : cut ? KLIQ_RECORD_PAUSED : KLIQ_RECORD_CUT;
    // Stopped by an error: the fragments still play, if there are any.
    struct stat st;
    return stat(path, &st) == 0 && st.st_size > 10000 ? KLIQ_RECORD_CUT : KLIQ_RECORD_FAILED;
}

// The file of a part. The names are plain, so a crash leaves files that can be found and played.
static char *part_path(const Recorder *r, guint n) {
    if (n == 0) return g_strdup(r->path);
    const char *dot = strrchr(r->path, '.');
    int stem = dot ? (int)(dot - r->path) : (int)strlen(r->path);
    return g_strdup_printf("%.*s part %u%s", stem, r->path, n + 1, dot ? dot : "");
}

// Makes one file of the parts. They stay as they are when that fails.
static bool join(const Recorder *r, GPtrArray *parts) {
    uint64_t size = 0;
    char *folder = g_dir_make_tmp("kliq-XXXXXX", NULL), *dir = g_path_get_dirname(r->path), *base = g_path_get_basename(r->path);
    char *whole = g_strdup_printf("%s/.%s.part", dir, base);
    bool ok = folder && g_joins;
    // The parts are found by a pattern, in the order of their names.
    for (guint i = 0; ok && i < parts->len; i++) {
        struct stat st;
        char *name = g_strdup_printf("%s/%06u.mp4", folder, i);
        ok = stat(parts->pdata[i], &st) == 0 && symlink(parts->pdata[i], name) == 0;
        if (ok) size += (uint64_t)st.st_size;
        g_free(name);
    }
    ok = ok && kliq_free_space((const uint8_t *)dir, strlen(dir)) > size + 500000000;
    if (ok) {
        GPtrArray *a = g_ptr_array_new_with_free_func(g_free);
        add(a, "gst-launch-1.0 mp4mux name=m ! filesink");
        g_ptr_array_add(a, g_strdup_printf("location=%s", whole));
        add(a, "splitmuxsrc name=s");
        g_ptr_array_add(a, g_strdup_printf("location=%s/*.mp4", folder));
        // Its outputs have other names in other versions, so they are told apart by what is in them.
        add(a, "s. ! video/x-h264 ! queue ! h264parse ! m.");
        if ((r->what.sound && g_sound) || (r->what.microphone && g_mixes)) add(a, strcmp(g_sound, "opusenc") == 0 ? "s. ! audio/x-opus ! queue ! opusparse ! m." : "s. ! audio/mpeg ! queue ! aacparse ! m.");
        g_ptr_array_add(a, NULL);
        GSubprocess *p = g_subprocess_newv((const gchar *const *)a->pdata, G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL);
        // A file that has stopped growing means that something is stuck.
        off_t grown = 0;
        for (int still = 0; p && g_subprocess_get_identifier(p); still++) {
            struct stat st;
            if (stat(whole, &st) == 0 && st.st_size != grown) { grown = st.st_size; still = 0; }
            if (still > 400) g_subprocess_force_exit(p);
            g_usleep(50000);
        }
        ok = p && g_subprocess_wait_check(p, NULL, NULL);
        if (p) g_object_unref(p);
        g_ptr_array_free(a, TRUE);
        ok = ok && rename(whole, r->path) == 0;
        if (!ok) unlink(whole);
    }
    for (guint i = 0; i < parts->len; i++) {
        char *name = folder ? g_strdup_printf("%s/%06u.mp4", folder, i) : NULL;
        if (name) unlink(name);
        g_free(name);
        if (ok && i > 0) unlink(parts->pdata[i]);
    }
    if (folder) rmdir(folder);
    g_free(folder);
    g_free(dir);
    g_free(base);
    g_free(whole);
    return ok;
}

static gpointer record_thread(gpointer data) {
    Recorder *r = data;
    int fd = -1;
    uint32_t node = 0, how = KLIQ_RECORD_FAILED;
    char *session = NULL;
    GPtrArray *parts = g_ptr_array_new_with_free_func(g_free);
    // In a Wayland session the desktop asks the user which screen to share.
    bool ready = !kliq_linux_wayland() || kliq_bus_screencast(&fd, &node, &session);
    if (ready && !stopped(r)) {
        KliqAwake awake = kliq_bus_stay_awake();
        for (;;) {
            char *path = part_path(r, parts->len);
            how = run(r, fd, node, path, parts->len == 0);
            fd = -1;
            if (how == KLIQ_RECORD_FAILED) {
                unlink(path);
                g_free(path);
                // What was recorded before the pause is still good.
                if (parts->len > 0) how = stopped(r) ? KLIQ_RECORD_DONE : KLIQ_RECORD_CUT;
                break;
            }
            g_ptr_array_add(parts, path);
            if (how != KLIQ_RECORD_PAUSED) break;
            kliq_linux_push(KLIQ_EVENT_RECORD, KLIQ_RECORD_PAUSED, kliq_now_ns());
            g_mutex_lock(&r->mu);
            while (r->pause && !r->stop) g_cond_wait(&r->changed, &r->mu);
            bool stop = r->stop;
            g_mutex_unlock(&r->mu);
            how = KLIQ_RECORD_DONE;
            if (stop) break;
            if (session && (fd = kliq_bus_screencast_again(session)) < 0) { how = KLIQ_RECORD_CUT; break; }
        }
        if (parts->len > 1 && !join(r, parts)) how = KLIQ_RECORD_CUT;
        kliq_bus_may_sleep(&awake);
    } else if (fd >= 0) {
        close(fd);
    }
    if (session) kliq_bus_close_session(session);
    g_ptr_array_free(parts, TRUE);
    atomic_store(&r->over, true);
    kliq_linux_push(KLIQ_EVENT_RECORD, how, kliq_now_ns());
    return NULL;
}

static void forget(void) {
    Recorder *r = g_recorder;
    if (!r) return;
    g_thread_join(r->thread);
    g_mutex_clear(&r->mu);
    g_cond_clear(&r->changed);
    free(r->path);
    g_free(r);
    g_recorder = NULL;
}

int32_t kliq_record_start(const KliqRecord *what, const uint8_t *path, size_t len) {
    if (!what || !g_video || (g_recorder && !atomic_load(&g_recorder->over))) return KLIQ_ERR_FAILED;
    forget();
    int32_t left, top;
    uint32_t px_w, px_h;
    if (!kliq_linux_monitor(what->display, &left, &top, &px_w, &px_h)) return KLIQ_ERR_FAILED;
    if (what->x + what->w > px_w || what->y + what->h > px_h) return KLIQ_ERR_FAILED;
    Recorder *r = g_new0(Recorder, 1);
    *r = (Recorder){ .what = *what, .left = left, .top = top, .px_w = px_w, .px_h = px_h, .path = kliq_linux_text(path, len) };
    g_mutex_init(&r->mu);
    g_cond_init(&r->changed);
    g_recorder = r;
    r->thread = g_thread_new("kliq-record", record_thread, r);
    return KLIQ_OK;
}

void kliq_record_pause(uint32_t on) {
    Recorder *r = g_recorder;
    if (!r) return;
    g_mutex_lock(&r->mu);
    if (!r->stop && r->pause != (on != 0)) {
        r->pause = on != 0;
        if (r->pause && r->child) {
            r->cut = true;
            g_subprocess_send_signal(r->child, SIGINT);
        }
        g_cond_signal(&r->changed);
    }
    g_mutex_unlock(&r->mu);
}

void kliq_record_stop(void) {
    Recorder *r = g_recorder;
    if (!r) return;
    g_mutex_lock(&r->mu);
    if (!r->stop && r->child) g_subprocess_send_signal(r->child, SIGINT);
    r->stop = true;
    g_cond_signal(&r->changed);
    g_mutex_unlock(&r->mu);
}

void kliq_record_wait(void) {
    for (int i = 0; g_recorder && !atomic_load(&g_recorder->over) && i < 600; i++) g_usleep(100000);
}

uint64_t kliq_free_space(const uint8_t *path, size_t len) {
    char *p = kliq_linux_text(path, len);
    struct statvfs s;
    bool ok = p && statvfs(p, &s) == 0;
    free(p);
    return ok ? (uint64_t)s.f_bavail * s.f_frsize : 0;
}
