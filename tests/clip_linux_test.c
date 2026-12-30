// Playing and cutting in native/linux/clip_linux.c, on a recording this makes itself with GStreamer.
// Needs GStreamer and a running PulseAudio or PipeWire, on which it plays a very quiet tone:
//   clang -std=c23 -Inative -Inative/linux tests/clip_linux_test.c native/gif.c $(pkg-config --cflags --libs gio-2.0 xcb) -lm -o /tmp/clip && /tmp/clip
#include "../native/linux/clip_linux.c"
#include <math.h>

#ifndef W
#define W 1280
#define H 720
#endif
enum { SECONDS = 10, BLOCKS = 16 };
#define TONE 3137.0
static int g_failed;
#define CHECK(x) do { if (!(x)) { printf("FAIL %d: %s\n", __LINE__, #x); g_failed++; } } while (0)

// What the rest of Kliq does for the file under test.
static KliqEvent g_events[64];
static uint32_t g_head, g_count;
static GMutex g_queue;
uint64_t kliq_now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}
void kliq_linux_push(uint32_t kind, uint32_t id, uint64_t t_ns) {
    g_mutex_lock(&g_queue);
    if (g_count < 64) g_events[(g_head + g_count++) % 64] = (KliqEvent){ .kind = kind, .id = id, .t_ns = t_ns };
    else { printf("FAIL: an event was lost\n"); g_failed++; }
    g_mutex_unlock(&g_queue);
}
uint32_t kliq_next_event(KliqEvent *out) {
    g_mutex_lock(&g_queue);
    bool got = g_count > 0;
    if (got) { *out = g_events[g_head]; g_head = (g_head + 1) % 64; g_count--; }
    g_mutex_unlock(&g_queue);
    return got;
}
char *kliq_linux_text(const uint8_t *bytes, size_t len) { return strndup((const char *)bytes, len); }

static double now_ms(void) { return (double)kliq_now_ns() / 1e6; }
static uint32_t news(double ms) {
    KliqEvent e;
    for (double end = now_ms() + ms; now_ms() < end; g_usleep(1000))
        while (kliq_next_event(&e)) if (e.kind == KLIQ_EVENT_CLIP) return e.id;
    return 0;
}
static void open_clip(const char *path) { kliq_clip_open((const uint8_t *)path, strlen(path)); }

// The recording: uneven pictures with their number as blocks along the top, a still stretch from 5
// to 8 seconds, and a tone in the first tenth of every second.
static double g_times[1000];
static int g_pictures;

static gpointer tones(gpointer data) {
    Save *s = data;
    enum { N = 1200 };
    float pcm[N * 2];
    GByteArray *head = g_byte_array_new();
    add_text(head, STREAM_START, HELLO);
    add_text(head, CAPS, "audio/x-raw, format=(string)F32LE, rate=(int)48000, channels=(int)2, layout=(string)interleaved, channel-mask=(bitmask)0x3");
    add_segment(head, 0);
    send_all(s->clip, s->sound, head->data, head->len);
    g_byte_array_free(head, TRUE);
    // What an encoder puts late is sent early, so that the tones begin at whole seconds.
    int64_t late = encoder_delay();
    while (s->sent < SECONDS * RATE) {
        for (int i = 0; i < N; i++) {
            int64_t k = s->sent + i + late;
            pcm[2 * i] = pcm[2 * i + 1] = k % RATE < RATE / 10 ? (float)(0.004 * sin(2 * 3.14159265358979 * TONE * (double)k / RATE)) : 0;
        }
        if (!send_sound(s, (const uint8_t *)pcm, N)) break;
    }
    shutdown(s->sound, SHUT_WR);
    return NULL;
}

static bool record(const char *path, bool sound) {
    Clip c = { .fd = -1, .children = g_ptr_array_new() };
    Track v = { .w = W, .h = H };
    g_clip = &c;
    int file = open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644), pictures[2], sounds[2] = { -1, -1 };
    socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pictures);
    if (sound) socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sounds);
    if (!(kliq_clip_can() & KLIQ_CAN_PLAY) || !g_video || !g_sound) return false;
    char *line = encoder(&v, sound);
    Child enc;
    bool ok = start(&enc, &c, LOOKING, line, (int[]){ file, pictures[1], sounds[1] }, sound ? 3 : 2);
    g_free(line);
    if (!ok) return false;
    Save s = { .clip = &c, .sound = sounds[0] };
    GThread *also = sound ? g_thread_new("tones", tones, &s) : NULL;
    GByteArray *head = g_byte_array_new();
    add_text(head, STREAM_START, HELLO);
    char *caps = g_strdup_printf("video/x-raw, format=(string)I420, width=(int)%d, height=(int)%d, framerate=(fraction)30/1, pixel-aspect-ratio=(fraction)1/1, colorimetry=(string)bt709", W, H);
    add_text(head, CAPS, caps);
    add_segment(head, 0);
    ok = send_all(&c, pictures[0], head->data, head->len);
    g_byte_array_free(head, TRUE);
    g_free(caps);
    static uint8_t p[W * H * 3 / 2];
    g_pictures = 0;
    for (double at = 0, next; ok && at < SECONDS; at = next) {
        next = at + (at >= 5 && at < 8 ? 1.0 : 0.028 + (g_pictures * 7 % 11) * 0.001);
        for (int y = 0; y < H; y++) for (int x = 0; x < W; x++)
            p[y * W + x] = y < H / 16 ? ((g_pictures >> (x * BLOCKS / W)) & 1 ? 235 : 16) : (uint8_t)(60 + (x + g_pictures * 5) / 8 % 100);
        memset(p + W * H, 128, W * H / 2);
        ok = send_buffer(&c, pictures[0], p, sizeof p, (uint64_t)(at * SECOND), (uint64_t)((next - at) * SECOND));
        g_times[g_pictures++] = at;
    }
    shutdown(pictures[0], SHUT_WR);
    if (also) g_thread_join(also);
    ok = finish(&enc, false) && ok;
    close(pictures[0]);
    if (sound) close(sounds[0]);
    g_ptr_array_free(c.children, TRUE);
    g_clip = NULL;
    return ok;
}

static int number_at(double t) {
    int n = 0;
    while (n + 1 < g_pictures && g_times[n + 1] <= t) n++;
    return n;
}

static int take(KliqClipPicture is) {
    static uint8_t rgba[W * H * 4];
    CHECK(kliq_clip_picture(rgba, sizeof rgba) == (size_t)is.w * is.h * 4);
    int n = 0;
    for (uint32_t k = 0; k < BLOCKS; k++) n |= (rgba[(is.h / 32 * is.w + (2 * k + 1) * is.w / (2 * BLOCKS)) * 4] > 128) << k;
    return n;
}

// Plays a part and looks at everything that comes. Returns the clock's reading at the recording's 0.
static double watch(uint64_t from, uint64_t to, double most_off) {
    CHECK(kliq_clip_play(from, to, 640, 640));
    double off[2000], began = now_ms(), low = 1e30, high = -1e30;
    int pictures = 0, wrong = 0;
    uint64_t last = from, gap = 0;
    KliqClipPicture is;
    uint32_t what;
    while ((what = news(3000)) == KLIQ_CLIP_PICTURE) {
        while (kliq_clip_picture_info(&is) && pictures < 2000) {
            off[pictures] = now_ms() - (double)is.ms;
            CHECK(is.slot == 0 && is.ms >= last && is.ms < to);
            gap = MAX(gap, is.ms - last);
            last = is.ms;
            wrong += abs(take(is) - number_at(((double)is.ms + 0.6) / 1000)) > 1;
            if (pictures++ == 0) printf("    first picture after %.0f ms\n", now_ms() - began);
        }
    }
    double sum = 0;
    int from_i = MIN(10, pictures / 2);  // the speakers need a moment to start
    for (int i = from_i; i < pictures; i++) { low = MIN(low, off[i]); high = MAX(high, off[i]); sum += off[i]; }
    double middle = sum / MAX(1, pictures - from_i);
    printf("    %d pictures in %.0f ms for %u, %.0f ms early to %.0f late, at most %u apart, %d wrong\n", pictures, now_ms() - began, (unsigned)(to - from), middle - low, high - middle, (unsigned)gap, wrong);
    CHECK(what == KLIQ_CLIP_PLAYED && wrong == 0 && last + 100 > to && gap < 130 && high - middle < most_off && middle - low < most_off);
    kliq_clip_pause();
    return middle;
}

// Listens to what goes to the speakers.
static _Atomic bool g_listen;
static double g_loud[64];  // when the tone began
static int g_tones;
static _Atomic bool g_ears;
static gpointer listen_thread(gpointer data) {
    open_speakers();  // loads it
    int (*take_in)(void *, void *, size_t, int *) = NULL;
    void *lib = dlopen("libpulse-simple.so.0", RTLD_NOW);
    if (lib) *(void **)&take_in = dlsym(lib, "pa_simple_read");
    PulseForm form = { .format = 5, .rate = RATE, .channels = 1 };
    enum { N = 240 };  // 5 ms
    PulseRoom room = { .most = UINT32_MAX, .keep = UINT32_MAX, .begin = UINT32_MAX, .ask = UINT32_MAX, .record = N * 4 };
    void *in = take_in ? g_pulse.open(NULL, "Kliq test", 2, "@DEFAULT_MONITOR@", "ears", &form, NULL, &room, NULL) : NULL;
    if (!in) printf("    can't listen\n");
    // Right after waking up the server is wrong about how late it is. So places are counted in samples,
    // and the time comes from the end.
    double block = 0, quiet_since = -1000, start = 0;
    float x[N];
    while (in && atomic_load(&g_listen) && take_in(in, x, sizeof x, NULL) >= 0) {
        atomic_store(&g_ears, true);
        double t = 5 * block++, re = 0, im = 0;
        start = now_ms() - (double)g_pulse.latency(in, NULL) / 1000 - 5 * block;
        for (int i = 0; i < N; i++) {
            double a = 2 * 3.14159265358979 * TONE * i / RATE;
            re += x[i] * cos(a);
            im += x[i] * sin(a);
        }
        if (2 * sqrt(re * re + im * im) / N < 0.0006) continue;
        if (t - quiet_since > 300 && g_tones < 64) g_loud[g_tones++] = t;
        quiet_since = t;
    }
    for (int i = 0; i < g_tones; i++) g_loud[i] += start;
    if (in) g_pulse.close(in);
    return NULL;
}

typedef struct Heard { int64_t at, last, tones[16]; int count; } Heard;
static bool note(void *who, const uint8_t *data, int64_t frames) {
    Heard *h = who;
    for (int64_t i = 0; i < frames; i++, h->at++) {
        if (!data || fabsf(((const float *)data)[2 * i]) < 0.0015f) continue;
        if (h->at - h->last > RATE / 4 && h->count < 16) h->tones[h->count++] = h->at;
        h->last = h->at;
    }
    return true;
}

// Saves a part of the open recording and looks at what is in it.
static void save_part(void) {
    const char *to = "/tmp/kliq-part.mp4";
    KliqClipSave what = { .from_ms = 1500, .to_ms = 4700, .kind = KLIQ_CLIP_MP4 };
    unlink(to);
    CHECK(kliq_clip_save(&what, (const uint8_t *)to, strlen(to)) && news(30000) == KLIQ_CLIP_SAVED);
    open_clip(to);
    CHECK(news(20000) == KLIQ_CLIP_OPENED);
    KliqClip is;
    CHECK(kliq_clip_info(&is) && is.sound && llabs((int64_t)is.ms - 3200) < 50);
    Heard h = { .last = -RATE };
    CHECK(read_sound(g_clip, LOOKING, 0, g_clip->movie.length, 0, note, &h));
    printf("    %u ms, with tones at", (unsigned)is.ms);
    for (int i = 0; i < h.count; i++) printf(" %.1f", (double)h.tones[i] * 1000 / RATE);
    printf(" ms, made at 500 1500 2500\n");
    CHECK(h.count == 3);
    // The part may begin with a picture up to 20 ms away.
    for (int i = 0; i < h.count; i++) CHECK(fabs((double)h.tones[i] * 1000 / RATE - 500 - 1000 * i) < 25);
    CHECK(!unlink(to));
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    CHECK(record("/tmp/kliq-loud.mp4", true) && record("/tmp/kliq-silent.mp4", false));
    KliqClipPicture is;

    printf("without sound\n");
    open_clip("/tmp/kliq-silent.mp4");
    CHECK(news(20000) == KLIQ_CLIP_OPENED);
    CHECK(!kliq_clip_play(2000, 2000, 640, 640) && !kliq_clip_play(99000, 100000, 640, 640) && !kliq_clip_play(0, 10, 0, 640));
    watch(1500, 3500, 60);
    printf("a still stretch\n");
    watch(5200, 7800, 60);

    printf("with sound\n");
    open_clip("/tmp/kliq-loud.mp4");
    CHECK(news(20000) == KLIQ_CLIP_OPENED);
    atomic_store(&g_listen, true);
    GThread *ears = g_thread_new("ears", listen_thread, NULL);
    for (int i = 0; !g_ears && i < 500; i++) g_usleep(10000);  // speakers that sleep wake up now
    double zero = watch(1500, 4700, 60);
    g_usleep(300000);
    atomic_store(&g_listen, false);
    g_thread_join(ears);
    if (g_ears) {
        printf("    heard %d tones:", g_tones);
        for (int i = 0; i < g_tones; i++) printf(" %.0f", g_loud[i] - zero);
        printf(" ms, made at 2000 3000 4000\n");
        CHECK(g_tones == 3);
        // PipeWire lets others listen before the sound device's own delay, 64 ms in a virtual machine,
        // which Kliq allows for. PulseAudio counts it in.
        for (int i = 0; i < 3 && i < g_tones; i++) CHECK(g_loud[i] - zero - 2000 - 1000 * i > -130 && g_loud[i] - zero - 2000 - 1000 * i < 80);
    }

    printf("stopping\n");
    CHECK(kliq_clip_play(1000, 9000, 640, 640) && news(5000) == KLIQ_CLIP_PICTURE);
    kliq_clip_pause();
    CHECK(!kliq_clip_picture_info(&is));
    while (kliq_next_event(&(KliqEvent){ 0 })) {}
    kliq_clip_want(0, 3000, 640, 640);
    CHECK(news(5000) == KLIQ_CLIP_PICTURE && kliq_clip_picture_info(&is) && take(is) == number_at(3.0005));
    CHECK(news(300) == 0);
    for (int i = 0; i < 12; i++) { CHECK(kliq_clip_play((uint64_t)i * 500, 9000, 640, 640)); g_usleep(40000 * (gulong)(i % 4)); }
    kliq_clip_pause();
    while (kliq_next_event(&(KliqEvent){ 0 })) {}
    printf("saving\n");
    save_part();
    CHECK(kliq_clip_play(0, 3000, 640, 640) && news(5000) == KLIQ_CLIP_PICTURE);
    double before = now_ms();
    kliq_clip_close();
    printf("    closed in %.0f ms\n", now_ms() - before);
    CHECK(news(300) == 0 && !kliq_clip_play(0, 1000, 640, 640));
    CHECK(!unlink("/tmp/kliq-loud.mp4") && !unlink("/tmp/kliq-silent.mp4"));
    printf(g_failed ? "%d failed\n" : "all good\n", g_failed);
    return g_failed != 0;
}
