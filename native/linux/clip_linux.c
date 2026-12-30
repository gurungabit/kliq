// Reads finished recordings and saves parts of them, with the same GStreamer command that records.
//
// `gst-launch-1.0` can't jump to a place in a file. So Kliq reads the index of the MP4 itself, hands
// the decoder just the pieces a picture needs, and gets plain pictures and sound back. A part is
// saved the same way: decoded, cut here to the picture and the sample, and encoded again, so nothing
// from outside it can reach the new file. Everything goes through sockets in GStreamer's own packet
// format (`gdpdepay`), which carries the times along.
#include "kliq_linux.h"
#include "encode_linux.h"
#include "gif.h"
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define SECOND 1000000000ll
#define MS 1000000ll
#define NEVER UINT64_MAX

// The index of an MP4

typedef struct Bytes { const uint8_t *p; size_t n; } Bytes;  // empty when it is missing

typedef struct Sample {
    uint64_t at;
    int64_t pts;  // in the track's own units
    uint32_t size, key;
} Sample;

typedef struct Track {
    uint32_t id, scale, w, h;
    char *caps;              // what it is, as GStreamer writes it; NULL when Kliq can't read it
    Sample *all;
    uint32_t count, room;
    int64_t until;           // the end of the last sample, in the track's units
    int64_t shift;           // from the track's time to the film's, in nanoseconds
    int64_t limit;           // the film's time after which nothing shows, or 0
    uint32_t each_time, each_size, each_flags;  // for files in fragments
    uint32_t *order, *rank;  // from shown to stored and back; NULL when these are the same
} Track;

typedef struct Movie { Track video, sound; int64_t length; } Movie;

static uint64_t number(Bytes b, size_t at, size_t size) {
    if (at > b.n || size > b.n - at) return 0;
    uint64_t v = 0;
    for (size_t i = 0; i < size; i++) v = v << 8 | b.p[at + i];
    return v;
}
static uint32_t u32(Bytes b, size_t at) { return (uint32_t)number(b, at, 4); }
static Bytes after(Bytes b, size_t at) { return at < b.n ? (Bytes){ b.p + at, b.n - at } : (Bytes){ NULL, 0 }; }

// The content of the `nth` box of this type directly inside `b`.
static Bytes box(Bytes b, const char *type, uint32_t nth) {
    while (b.n >= 8) {
        uint64_t size = u32(b, 0), head = 8;
        if (size == 1) { size = number(b, 8, 8); head = 16; }
        if (size == 0) size = b.n;
        if (size < head || size > b.n) break;
        if (memcmp(b.p + 4, type, 4) == 0 && nth-- == 0) return (Bytes){ b.p + head, (size_t)(size - head) };
        b = after(b, (size_t)size);
    }
    return (Bytes){ NULL, 0 };
}

static int64_t scaled(int64_t v, int64_t to, int64_t from) { return from ? (int64_t)((__int128)v * to / from) : 0; }
static int64_t when(const Track *t, uint32_t i) { return scaled(t->all[i].pts, SECOND, t->scale) + t->shift; }

static bool add_sample(Track *t, Sample s, uint64_t file) {
    if (s.size > file || s.at > file - s.size) return false;  // the file was cut short here
    if (t->count == t->room) {
        t->room = t->room ? t->room * 2 : 1024;
        t->all = g_renew(Sample, t->all, t->room);
    }
    t->all[t->count++] = s;
    return true;
}

static char *hex(Bytes b) {
    GString *s = g_string_new(NULL);
    for (size_t i = 0; i < b.n && i < 65536; i++) g_string_append_printf(s, "%02x", b.p[i]);
    return g_string_free(s, FALSE);
}

// The decoder's settings inside an `esds` box: parts in parts, each a tag and a length.
static Bytes sound_settings(Bytes b) {
    b = after(b, 4);
    while (b.n > 2) {
        uint8_t tag = b.p[0];
        size_t at = 1, size = 0;
        while (at < b.n && at < 5) {
            uint8_t c = b.p[at++];
            size = size << 7 | (c & 0x7fu);
            if (!(c & 0x80u)) break;
        }
        b = after(b, at);
        if (tag == 5) return size <= b.n ? (Bytes){ b.p, size } : (Bytes){ NULL, 0 };
        if (tag == 3) b = after(b, 3);
        else if (tag == 4) b = after(b, 13);
        else b = after(b, size);
    }
    return (Bytes){ NULL, 0 };
}

static void describe(Track *t, Bytes stsd) {
    Bytes kinds = after(stsd, 8), b = box(kinds, "avc1", 0), other;
    // GStreamer writes a first entry of 16 by 16 when the pictures begin later than the sound.
    for (uint32_t i = 1; i < 4 && (other = box(kinds, "avc1", i)).n; i++) if (number(other, 24, 2) > number(b, 24, 2)) b = other;
    if (b.n) {
        t->w = (uint32_t)number(b, 24, 2);
        t->h = (uint32_t)number(b, 26, 2);
        Bytes set = box(after(b, 78), "avcC", 0);
        if (!set.n || !t->w || !t->h) return;
        char *data = hex(set);
        t->caps = g_strdup_printf("video/x-h264, stream-format=(string)avc, alignment=(string)au, codec_data=(buffer)%s, "
            "width=(int)%u, height=(int)%u, framerate=(fraction)30/1, pixel-aspect-ratio=(fraction)1/1", data, t->w, t->h);
        g_free(data);
    } else if ((b = box(kinds, "mp4a", 0)).n) {
        Bytes set = sound_settings(box(after(b, 28), "esds", 0));
        if (!set.n) return;
        char *data = hex(set);
        t->caps = g_strdup_printf("audio/mpeg, mpegversion=(int)4, framed=(boolean)true, stream-format=(string)raw, codec_data=(buffer)%s, "
            "rate=(int)%u, channels=(int)%u", data, u32(b, 24) >> 16, (uint32_t)number(b, 16, 2));
        g_free(data);
    } else if ((b = box(kinds, "Opus", 0)).n) {
        uint32_t channels = (uint32_t)number(b, 16, 2);
        t->caps = g_strdup_printf("audio/x-opus, rate=(int)48000, channels=(int)%u, channel-mapping-family=(int)0, stream-count=(int)1, "
            "coupled-count=(int)%u", channels, channels == 2 ? 1u : 0u);
    }
}

// Every sample of a track whose index is in one piece.
static void read_samples(Track *t, Bytes stbl, uint64_t file) {
    Bytes size = box(stbl, "stsz", 0), time = box(stbl, "stts", 0), late = box(stbl, "ctts", 0);
    Bytes chunk = box(stbl, "stsc", 0), at = box(stbl, "stco", 0), keys = box(stbl, "stss", 0);
    size_t wide = at.n ? 4 : 8;
    if (!at.n) at = box(stbl, "co64", 0);
    uint32_t one = u32(size, 4), count = u32(size, 8), chunks = u32(at, 4), run = 0, time_run = 0, late_run = 0, key_run = 0;
    uint32_t time_left = u32(time, 8), late_left = u32(late, 8), n = 0;
    if (!one) count = (uint32_t)MIN(count, size.n > 12 ? (size.n - 12) / 4 : 0);
    chunks = (uint32_t)MIN(chunks, at.n > 8 ? (at.n - 8) / wide : 0);
    int64_t now = 0;
    for (uint32_t c = 0; c < chunks && n < count; c++) {
        while (run + 1 < u32(chunk, 4) && u32(chunk, 8 + 12 * ((size_t)run + 1)) <= c + 1) run++;
        uint32_t per = u32(chunk, 12 + 12 * (size_t)run);
        uint64_t place = number(at, 8 + wide * c, wide);
        for (uint32_t k = 0; k < per && n < count; k++, n++) {
            while (time_left == 0 && time_run + 1 < u32(time, 4)) time_left = u32(time, 8 + 8 * (size_t)++time_run);
            while (late.n && late_left == 0 && late_run + 1 < u32(late, 4)) late_left = u32(late, 8 + 8 * (size_t)++late_run);
            while (key_run < u32(keys, 4) && u32(keys, 8 + 4 * (size_t)key_run) < n + 1) key_run++;
            Sample s = { .at = place, .pts = now, .size = one ? one : u32(size, 12 + 4 * (size_t)n) };
            s.key = !keys.n || (key_run < u32(keys, 4) && u32(keys, 8 + 4 * (size_t)key_run) == n + 1);
            if (late_left) { s.pts += (int32_t)u32(late, 12 + 8 * (size_t)late_run); late_left--; }
            if (time_left) { now += u32(time, 12 + 8 * (size_t)time_run); time_left--; }
            if (!add_sample(t, s, file)) return;
            t->until = now;
            place += s.size;
        }
    }
}

// The edit list moves a track against the film: it may start late, or leave out its beginning.
static void read_edits(Track *t, Bytes elst, uint32_t film_scale) {
    size_t wide = elst.n && elst.p[0] == 1 ? 8 : 4;
    int64_t before = 0;
    for (uint32_t i = 0; i < u32(elst, 4) && i < 16; i++) {
        size_t at = 8 + i * (wide * 2 + 4);
        int64_t lasts = scaled((int64_t)number(elst, at, wide), SECOND, film_scale), from = (int64_t)number(elst, at + wide, wide);
        if (wide == 4) from = (int32_t)from;
        if (from < 0) { before += lasts; continue; }
        t->shift = before - scaled(from, SECOND, t->scale);
        t->limit = lasts > 0 ? before + lasts : 0;
        return;
    }
}

static void read_moov(Movie *m, Bytes moov, uint64_t file) {
    Bytes trak, mvhd = box(moov, "mvhd", 0);
    uint32_t film_scale = u32(mvhd, mvhd.n && mvhd.p[0] == 1 ? 20 : 12);
    for (uint32_t i = 0; i < 16 && (trak = box(moov, "trak", i)).n; i++) {
        Bytes mdia = box(trak, "mdia", 0), mdhd = box(mdia, "mdhd", 0), hdlr = box(mdia, "hdlr", 0), tkhd = box(trak, "tkhd", 0);
        Bytes stbl = box(box(mdia, "minf", 0), "stbl", 0);
        bool video = hdlr.n > 12 && memcmp(hdlr.p + 8, "vide", 4) == 0, sound = hdlr.n > 12 && memcmp(hdlr.p + 8, "soun", 4) == 0;
        Track *t = video ? &m->video : &m->sound;
        if ((!video && !sound) || t->scale) continue;
        t->scale = u32(mdhd, mdhd.n && mdhd.p[0] == 1 ? 20 : 12);
        t->id = u32(tkhd, tkhd.n && tkhd.p[0] == 1 ? 20 : 12);
        if (!t->scale) continue;
        describe(t, box(stbl, "stsd", 0));
        read_samples(t, stbl, file);
        read_edits(t, box(box(trak, "edts", 0), "elst", 0), film_scale);
        Bytes trex, mvex = box(moov, "mvex", 0);
        for (uint32_t k = 0; k < 16 && (trex = box(mvex, "trex", k)).n; k++) {
            if (u32(trex, 4) != t->id) continue;
            t->each_time = u32(trex, 12);
            t->each_size = u32(trex, 16);
            t->each_flags = u32(trex, 20);
            t->limit = 0;  // it was written before anyone knew
        }
    }
}

// One piece of a recording that was never completed.
static void read_moof(Movie *m, Bytes moof, uint64_t moof_at, uint64_t file) {
    Bytes traf, trun;
    for (uint32_t i = 0; i < 16 && (traf = box(moof, "traf", i)).n; i++) {
        Bytes head = box(traf, "tfhd", 0), start = box(traf, "tfdt", 0);
        uint32_t id = u32(head, 4), flags = u32(head, 0) & 0xffffffu;
        Track *t = id == m->video.id ? &m->video : &m->sound;
        if (id != t->id || !t->scale) continue;
        size_t at = 8;
        uint64_t base = moof_at;
        uint32_t each_time = t->each_time, each_size = t->each_size, each_flags = t->each_flags;
        if (flags & 1u) { base = number(head, at, 8); at += 8; }
        if (flags & 2u) at += 4;
        if (flags & 8u) { each_time = u32(head, at); at += 4; }
        if (flags & 16u) { each_size = u32(head, at); at += 4; }
        if (flags & 32u) each_flags = u32(head, at);
        int64_t now = start.n ? (int64_t)number(start, 4, start.p[0] == 1 ? 8 : 4) : t->until;
        uint64_t place = base;
        for (uint32_t k = 0; (trun = box(traf, "trun", k)).n; k++) {
            uint32_t has = u32(trun, 0) & 0xffffffu, count = u32(trun, 4), first_flags = 0;
            at = 8;
            if (has & 1u) { place = base + (uint64_t)(int64_t)(int32_t)u32(trun, at); at += 4; }
            if (has & 4u) { first_flags = u32(trun, at); at += 4; }
            size_t row = 4 * ((has >> 8 & 1u) + (has >> 9 & 1u) + (has >> 10 & 1u) + (has >> 11 & 1u));
            for (uint32_t n = 0; n < count && (row ? at + row <= trun.n : each_size > 0); n++) {
                uint32_t lasts = each_time, f = n == 0 && has & 4u ? first_flags : each_flags;
                Sample s = { .at = place, .pts = now, .size = each_size };
                if (has & 0x100u) { lasts = u32(trun, at); at += 4; }
                if (has & 0x200u) { s.size = u32(trun, at); at += 4; }
                if (has & 0x400u) { f = u32(trun, at); at += 4; }
                if (has & 0x800u) { s.pts += (int32_t)u32(trun, at); at += 4; }
                s.key = !(f & 0x10000u);
                if (!add_sample(t, s, file)) return;
                place += s.size;
                now += lasts;
                t->until = now;
            }
        }
    }
}

static int by_pts(const void *a, const void *b, void *all) {
    const Sample *x = (const Sample *)all + *(const uint32_t *)a, *y = (const Sample *)all + *(const uint32_t *)b;
    return x->pts < y->pts ? -1 : x->pts > y->pts;
}

static bool read_all(int fd, void *to, size_t len, uint64_t at) {
    for (size_t done = 0; done < len;) {
        ssize_t n = pread(fd, (char *)to + done, len - done, (off_t)(at + done));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        done += (size_t)n;
    }
    return true;
}

static void free_movie(Movie *m) {
    for (Track *t = &m->video; t <= &m->sound; t++) {
        g_free(t->caps);
        g_free(t->all);
        g_free(t->order);
        g_free(t->rank);
    }
    *m = (Movie){ 0 };
}

static int64_t end_of(const Track *t) {
    int64_t end = scaled(t->until, SECOND, t->scale) + t->shift;
    return t->limit > 0 ? MIN(end, t->limit) : end;
}

// False when there is no picture in it that can be shown.
static bool read_movie(int fd, Movie *m) {
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) return false;
    uint64_t file = (uint64_t)st.st_size;
    bool found = false;
    for (uint64_t at = 0; at + 8 <= file;) {
        uint8_t raw[16] = { 0 };
        if (!read_all(fd, raw, MIN(sizeof raw, file - at), at)) break;
        Bytes b = { raw, sizeof raw };
        uint64_t size = u32(b, 0), head = 8;
        if (size == 1) { size = number(b, 8, 8); head = 16; }
        if (size == 0) size = file - at;
        if (size < head) break;
        bool moov = memcmp(raw + 4, "moov", 4) == 0, moof = memcmp(raw + 4, "moof", 4) == 0;
        if ((moov && !found) || (moof && found)) {
            if (size > file - at || size > 1u << 30) break;
            uint8_t *data = g_try_malloc(size);
            if (!data || !read_all(fd, data, size, at)) { g_free(data); break; }
            Bytes in = { data + head, (size_t)(size - head) };
            if (moov) read_moov(m, in, file); else read_moof(m, in, at, file);
            found = true;
            g_free(data);
        }
        if (size > file - at) break;
        at += size;
    }
    Track *v = &m->video;
    if (!v->caps || !v->count || !v->all[0].key) return false;
    bool mixed = false;
    for (uint32_t i = 1; i < v->count && !mixed; i++) mixed = v->all[i].pts < v->all[i - 1].pts;
    if (mixed) {
        v->order = g_new(uint32_t, v->count);
        v->rank = g_new(uint32_t, v->count);
        for (uint32_t i = 0; i < v->count; i++) v->order[i] = i;
        g_sort_array(v->order, v->count, sizeof(uint32_t), by_pts, v->all);
        for (uint32_t i = 0; i < v->count; i++) v->rank[v->order[i]] = i;
    }
    m->length = MAX(end_of(v), m->sound.count ? end_of(&m->sound) : 0);
    return m->length > 0;
}

// Pictures are counted in the order they show. The one shown at a time:
static uint32_t stored(const Track *v, uint32_t shown) { return v->order ? v->order[shown] : shown; }
static uint32_t shown(const Track *v, uint32_t stored) { return v->rank ? v->rank[stored] : stored; }
static int64_t begins(const Track *v, uint32_t n) { return n < v->count ? when(v, stored(v, n)) : INT64_MAX; }
static uint32_t picture_at(const Track *v, int64_t t) {
    uint32_t low = 0, high = v->count;
    while (high - low > 1) {
        uint32_t mid = low + (high - low) / 2;
        if (begins(v, mid) <= t) low = mid; else high = mid;
    }
    return low;
}
// The picture the decoder has to start with to get to stored picture `i`.
static uint32_t key_before(const Track *v, uint32_t i) {
    while (i > 0 && !v->all[i].key) i--;
    return i;
}

// State. Everything here is guarded by g_mu.

typedef struct Clip Clip;
typedef struct Want { uint64_t ms; uint32_t slot, max_w, max_h; } Want;
typedef struct Ready { KliqClipPicture is; uint8_t *rgba; bool played; } Ready;
// What a command runs for: to look, to save, or one time of playing, which are counted from there on.
enum { LOOKING, SAVING };
typedef struct Child { GSubprocess *p; Clip *clip; uint32_t job; } Child;

struct Clip {
    uint32_t refs;
    char *path;
    int fd;
    Movie movie;  // never changes once `open` is true
    bool open, saving, cancelled;
    GQueue wants[2], ready;  // the large picture and the film strip have a thread each
    bool looks[2];
    uint32_t playing;        // which time it is playing, or 0
    GCond asked;
    GPtrArray *children;
    _Atomic uint32_t progress, moves;
};
static GMutex g_mu;
static GCond g_settled;
static Clip *g_clip;            // the open one; only the UI thread changes it
static uint32_t g_unfinished;   // files being written

static void drop(Clip *c) {  // with g_mu
    if (--c->refs > 0) return;
    for (int i = 0; i < 2; i++) g_queue_clear_full(&c->wants[i], g_free);
    for (Ready *r; (r = g_queue_pop_head(&c->ready)); g_free(r)) g_free(r->rgba);
    free_movie(&c->movie);
    if (c->fd >= 0) close(c->fd);
    g_ptr_array_free(c->children, TRUE);
    g_cond_clear(&c->asked);
    free(c->path);
    g_free(c);
}

static void tell(const Clip *c, uint32_t what) {  // with g_mu
    if (c == g_clip) kliq_linux_push(KLIQ_EVENT_CLIP, what, kliq_now_ns());
}

static void kill_children(Clip *c, uint32_t job) {  // with g_mu
    for (guint i = 0; i < c->children->len; i++) {
        Child *k = c->children->pdata[i];
        if (k->job == job) g_subprocess_force_exit(k->p);
    }
}

// Talking to GStreamer

// Starts a pipeline. It finds `fds` from 3 on, which are closed here.
static bool start(Child *k, Clip *c, uint32_t job, const char *pipeline, const int *fds, int count) {
    GSubprocessLauncher *l = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE);
    for (int i = 0; i < count; i++) g_subprocess_launcher_take_fd(l, fds[i], 3 + i);
    char *line = g_strconcat("gst-launch-1.0 -q ", pipeline, NULL), **words = g_strsplit(line, " ", -1);
    *k = (Child){ .p = g_subprocess_launcher_spawnv(l, (const gchar *const *)words, NULL), .clip = c, .job = job };
    g_strfreev(words);
    g_free(line);
    g_object_unref(l);
    if (!k->p) return false;
    g_mutex_lock(&g_mu);
    g_ptr_array_add(c->children, k);
    if (c != g_clip || (job == SAVING && c->cancelled) || (job > SAVING && c->playing != job)) g_subprocess_force_exit(k->p);
    g_mutex_unlock(&g_mu);
    return true;
}

// Waits for its end, and returns whether all went well.
static bool finish(Child *k, bool now) {
    if (!k->p) return false;
    // It has nothing left to do but to close its file, so a minute means that it is stuck.
    for (int i = 0; !now && i < 6000 && g_subprocess_get_identifier(k->p); i++) g_usleep(10000);
    if (now || g_subprocess_get_identifier(k->p)) g_subprocess_force_exit(k->p);
    bool ok = g_subprocess_wait_check(k->p, NULL, NULL);
    g_mutex_lock(&g_mu);
    g_ptr_array_remove(k->clip->children, k);
    g_mutex_unlock(&g_mu);
    g_object_unref(k->p);
    k->p = NULL;
    return ok;
}

#define PACKET_HEAD 62u
#define BUFFER 1u
#define CAPS 2u
#define STREAM_START 10318u  // events count from 64
#define SEGMENT 17998u
#define DELTA_UNIT 0x2000u
static const char HELLO[] = "GstEventStreamStart, stream-id=(string)kliq, flags=(GstStreamFlags)GST_STREAM_FLAG_NONE, group-id=(uint)1;";

static void put(uint8_t *to, uint64_t v, size_t size) { while (size--) { to[size] = (uint8_t)v; v >>= 8; } }

static void packet_head(uint8_t out[PACKET_HEAD], uint32_t type, size_t len, uint64_t pts, uint64_t lasts, uint32_t flags) {
    memset(out, 0, PACKET_HEAD);
    out[0] = 1;
    put(out + 4, type, 2);
    put(out + 6, len, 4);
    if (type != BUFFER) return;
    put(out + 10, pts, 8);
    put(out + 18, lasts, 8);
    memset(out + 26, 0xff, 16);
    put(out + 42, flags, 2);
    memset(out + 44, 0xff, 8);
}

static void add_text(GByteArray *a, uint32_t type, const char *text) {
    uint8_t head[PACKET_HEAD];
    packet_head(head, type, strlen(text) + 1, 0, 0, 0);
    g_byte_array_append(a, head, sizeof head);
    g_byte_array_append(a, (const uint8_t *)text, (guint)strlen(text) + 1);
}

// Tells what comes next that nothing before `from` is wanted.
static void add_segment(GByteArray *a, uint64_t from) {
    char *s = g_strdup_printf("GstEventSegment, segment=(GstSegment)\"segment, flags=(GstSegmentFlags)GST_SEGMENT_FLAG_NONE, rate=(double)1, "
        "applied-rate=(double)1, format=(GstFormat)time, base=(guint64)0, offset=(guint64)0, start=(guint64)%" G_GUINT64_FORMAT ", "
        "stop=(guint64)18446744073709551615, time=(guint64)0, position=(guint64)0, duration=(guint64)18446744073709551615;\";", from);
    add_text(a, SEGMENT, s);
    g_free(s);
}

static bool add_piece(GByteArray *a, int fd, const Sample *s, uint64_t pts, uint32_t flags) {
    guint at = a->len;
    if (s->size > (1u << 30) || at > (1u << 30)) return false;
    g_byte_array_set_size(a, at + PACKET_HEAD + s->size);
    packet_head(a->data + at, BUFFER, s->size, pts, NEVER, flags);
    return read_all(fd, a->data + at + PACKET_HEAD, s->size, s->at);
}

// Waits until `fd` is ready. False when nothing at all has moved for a minute, or the other end is gone.
static short ready(Clip *c, int fd, short events) {
    uint32_t moves = atomic_load(&c->moves);
    for (int waited = 0; waited < 60; waited++) {
        struct pollfd p = { .fd = fd, .events = events };
        int n = poll(&p, 1, 1000);
        if (n > 0) return p.revents;
        if (n < 0 && errno != EINTR) return 0;
        if (moves != atomic_load(&c->moves)) { moves = atomic_load(&c->moves); waited = 0; }
    }
    return 0;
}

static bool send_all(Clip *c, int fd, const uint8_t *data, size_t len) {
    while (len > 0) {
        ssize_t n = send(fd, data, len, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n < 0 && errno == EAGAIN && ready(c, fd, POLLOUT) & POLLOUT) continue;
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        data += n;
        len -= (size_t)n;
        atomic_fetch_add(&c->moves, 1);
    }
    return true;
}

static bool send_buffer(Clip *c, int fd, const uint8_t *data, size_t len, uint64_t pts, uint64_t lasts) {
    uint8_t head[PACKET_HEAD];
    packet_head(head, BUFFER, len, pts, lasts, 0);
    return send_all(c, fd, head, sizeof head) && send_all(c, fd, data, len);
}

// A decoder, which gets its pieces while its results are being read.
typedef struct Decoder Decoder;
struct Decoder {
    Child child;
    Clip *clip;
    int fd;
    GByteArray *out;
    size_t sent;
    bool (*more)(Decoder *d);  // adds the next pieces to `out`; false after the last one
    uint32_t next, last;       // for `more`: the pieces still to go
    uint8_t *data;             // the last packet
    size_t len, room;
    uint64_t pts, clock;
    bool over;                 // it has closed its end
    uint32_t asked, answered;  // how often it was told to hand out everything, and did
};

static bool start_decoder(Decoder *d, Clip *c, uint32_t job, const char *caps, const char *steps) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0) return false;
    *d = (Decoder){ .clip = c, .fd = pair[0], .out = g_byte_array_new(), .asked = 1 };
    add_text(d->out, STREAM_START, HELLO);
    add_text(d->out, CAPS, caps);
    add_segment(d->out, 0);
    char *line = g_strdup_printf("fdsrc fd=3 blocksize=262144 ! gdpdepay ! %s ! gdppay ! fdsink fd=3", steps);
    bool ok = start(&d->child, c, job, line, &pair[1], 1);
    g_free(line);
    return ok;
}

static void stop_decoder(Decoder *d) {
    if (!d->out) return;
    close(d->fd);
    finish(&d->child, true);
    g_byte_array_free(d->out, TRUE);
    g_free(d->data);
    *d = (Decoder){ 0 };
}

static bool receive(Decoder *d, uint8_t *to, size_t len) {
    while (len > 0) {
        if (d->sent == d->out->len && d->more) {
            g_byte_array_set_size(d->out, 0);
            d->sent = 0;
            if (!d->more(d)) {
                shutdown(d->fd, SHUT_WR);
                d->more = NULL;
            }
        }
        bool sending = d->sent < d->out->len;
        short can = ready(d->clip, d->fd, sending ? POLLIN | POLLOUT : POLLIN);
        ssize_t n = -1;
        if (can & POLLIN) {
            n = recv(d->fd, to, len, MSG_DONTWAIT);
            if (n > 0) { to += n; len -= (size_t)n; }
        } else if (sending && can & POLLOUT) {
            n = send(d->fd, d->out->data + d->sent, d->out->len - d->sent, MSG_NOSIGNAL | MSG_DONTWAIT);
            if (n > 0) d->sent += (size_t)n;
        }
        d->over = n == 0;
        if (n == 0 || (n < 0 && !(can & (POLLIN | POLLOUT))) || (n < 0 && errno != EAGAIN && errno != EINTR)) return false;
        atomic_fetch_add(&d->clip->moves, 1);
    }
    return true;
}

// The next packet's type, with its content in `data`; 0 at the end.
static uint32_t next_packet(Decoder *d) {
    uint8_t raw[PACKET_HEAD];
    if (!receive(d, raw, sizeof raw)) return 0;
    Bytes b = { raw, sizeof raw };
    d->len = u32(b, 6);
    d->pts = number(b, 10, 8);
    if (d->len > 1u << 30) return 0;
    if (d->len > d->room) {
        g_free(d->data);
        d->data = g_try_malloc(d->room = d->len);
        if (!d->data) return d->room = 0;
    }
    if (!receive(d, d->data, d->len)) return 0;
    uint32_t type = (uint32_t)number(b, 4, 2);
    if (type == STREAM_START) d->answered++;
    return type;
}

// Pictures

// Shrinks w by h to fit, never enlarges.
static void fit(const Track *v, uint32_t max_w, uint32_t max_h, uint32_t *w, uint32_t *h) {
    double by = MIN(1.0, MIN((double)max_w / v->w, (double)max_h / v->h));
    *w = CLAMP((uint32_t)(v->w * by + 0.5), 1u, v->w);
    *h = CLAMP((uint32_t)(v->h * by + 0.5), 1u, v->h);
}

static char *picture_steps(uint32_t threads, const char *format, uint32_t w, uint32_t h) {
    return g_strdup_printf("avdec_h264 max-threads=%u ! videoscale add-borders=false ! videoconvert ! "
        "video/x-raw,format=%s,width=%u,height=%u,pixel-aspect-ratio=1/1", threads, format, w, h);
}

// A second between pictures keeps their times apart, whatever they really are. They always go up,
// also after a jump back.
static bool picture(Decoder *d, uint32_t stored_at) {
    const Track *v = &d->clip->movie.video;
    uint32_t key = key_before(v, stored_at), first = shown(v, key);
    uint64_t base = d->clock + SECOND, wanted = base + (uint64_t)(shown(v, stored_at) - first) * SECOND;
    if (d->sent == d->out->len) g_byte_array_set_size(d->out, d->sent = 0);
    add_segment(d->out, wanted);
    for (uint32_t i = key; i <= stored_at; i++) {
        if (shown(v, i) < first) continue;
        uint64_t pts = base + (uint64_t)(shown(v, i) - first) * SECOND;
        d->clock = MAX(d->clock, pts);
        if (!add_piece(d->out, d->clip->fd, &v->all[i], pts, i == key ? 0 : DELTA_UNIT)) return false;
    }
    // This makes the decoder hand out what it still holds, and comes back after that.
    add_text(d->out, STREAM_START, HELLO);
    d->asked++;
    while (d->answered < d->asked) {
        uint32_t type = next_packet(d);
        if (type == BUFFER && d->pts == wanted) return true;
        if (type == 0) return false;
    }
    return false;
}

typedef struct Look { Clip *clip; int which; } Look;

static gpointer look_thread(gpointer data) {
    Look *k = data;
    Clip *c = k->clip;
    int which = k->which;
    g_free(k);
    const Track *v = &c->movie.video;
    Decoder d = { 0 };
    uint32_t w = 0, h = 0;
    g_mutex_lock(&g_mu);
    while (c == g_clip) {
        Want *want = g_queue_pop_head(&c->wants[which]);
        if (!want) {
            // The strip is asked for all at once, so its decoder can go afterwards.
            if (which == 0 || !d.out) g_cond_wait(&c->asked, &g_mu);
            else if (!g_cond_wait_until(&c->asked, &g_mu, g_get_monotonic_time() + 2 * G_TIME_SPAN_SECOND)) {
                g_mutex_unlock(&g_mu);
                stop_decoder(&d);
                g_mutex_lock(&g_mu);
            }
            continue;
        }
        g_mutex_unlock(&g_mu);
        uint32_t new_w, new_h, n = stored(v, picture_at(v, (int64_t)MIN(want->ms, (uint64_t)(INT64_MAX / MS - 1)) * MS + MS - 1));
        fit(v, want->max_w, want->max_h, &new_w, &new_h);
        if (which == 1) {
            // Whole pictures are the quickest. One close by looks the same in a strip.
            uint32_t before = key_before(v, n), next = n;
            while (next < v->count && !v->all[next].key) next++;
            if (next < v->count && when(v, next) - when(v, n) < when(v, n) - when(v, before)) before = next;
            if (llabs(when(v, before) - when(v, n)) < c->movie.length / 64) n = before;
        }
        bool got = false;
        for (int tries = 0; !got && tries < 2; tries++) {
            if (d.out && (new_w != w || new_h != h || tries > 0)) stop_decoder(&d);
            if (!d.out) {
                char *steps = picture_steps(which == 0 ? 0 : 4, "RGBA", w = new_w, h = new_h);
                bool ok = start_decoder(&d, c, LOOKING, v->caps, steps);
                g_free(steps);
                if (!ok) break;
            }
            got = picture(&d, n) && d.len == (size_t)w * h * 4;
            g_mutex_lock(&g_mu);
            bool closed = c != g_clip;
            g_mutex_unlock(&g_mu);
            if (closed) break;
        }
        g_mutex_lock(&g_mu);
        // One that was wanted before playing began would show the wrong moment now.
        if (got && c == g_clip && !(want->slot == 0 && c->playing)) {
            Ready *r = g_new(Ready, 1);
            *r = (Ready){ .is = { .ms = want->ms, .slot = want->slot, .w = w, .h = h }, .rgba = d.data };
            d.data = NULL;
            d.room = 0;
            g_queue_push_tail(&c->ready, r);
            tell(c, KLIQ_CLIP_PICTURE);
        }
        g_free(want);
    }
    g_mutex_unlock(&g_mu);
    stop_decoder(&d);
    g_mutex_lock(&g_mu);
    drop(c);
    g_mutex_unlock(&g_mu);
    return NULL;
}

// Reading a part from its start to its end

#define WAIT "queue max-size-time=10000000000 max-size-bytes=0 max-size-buffers=0"
#define RATE 48000
#define FRAME 8u  // two channels of 32-bit floats

static const char *g_sound_decoder;  // found by kliq_clip_can

static bool more_video(Decoder *d) {
    const Track *v = &d->clip->movie.video;
    while (d->next <= d->last && d->out->len < 1u << 18) {
        uint32_t i = d->next++;
        if (!add_piece(d->out, d->clip->fd, &v->all[i], (uint64_t)(shown(v, i) + 1) * SECOND, v->all[i].key ? 0 : DELTA_UNIT)) return false;
    }
    return d->out->len > 0;
}

// Begins to decode pictures `first` to `last`.
static bool decode_part(Clip *c, uint32_t job, Decoder *d, const char *format, uint32_t w, uint32_t h, uint32_t first, uint32_t last) {
    const Track *v = &c->movie.video;
    char *steps = picture_steps(0, format, w, h);
    bool ok = start_decoder(d, c, job, v->caps, steps);
    g_free(steps);
    if (!ok) return false;
    d->next = d->last = stored(v, first);
    for (uint32_t n = first; n <= last; n++) {
        d->next = MIN(d->next, stored(v, n));
        d->last = MAX(d->last, stored(v, n));
    }
    d->next = key_before(v, d->next);
    d->more = more_video;
    return true;
}

// The next picture of the part, in the order they show.
static bool next_picture(Decoder *d, uint32_t first, uint32_t last, uint32_t *n) {
    for (uint32_t type; (type = next_packet(d)) != 0;) {
        if (type != BUFFER || d->pts < SECOND || d->pts > (uint64_t)d->clip->movie.video.count * SECOND) continue;
        *n = (uint32_t)(d->pts / SECOND) - 1;
        if (*n >= first && *n <= last) return true;
    }
    return false;
}

#define EARLIEST (100 * SECOND)  // keeps times above zero that lie before the film's start

static bool more_sound(Decoder *d) {
    const Track *t = &d->clip->movie.sound;
    while (d->next <= d->last && d->out->len < 1u << 16) {
        uint32_t i = d->next++;
        if (!add_piece(d->out, d->clip->fd, &t->all[i], (uint64_t)(when(t, i) + EARLIEST), 0)) return false;
    }
    return d->out->len > 0;
}

// Takes the next frames of a part, or silence when there is no data.
typedef bool (*TakeSound)(void *who, const uint8_t *data, int64_t frames);

// Decodes the sound of a part, exactly from its first frame to its last, less what is missing at its
// end. `late` is how many frames later to begin.
static bool read_sound(Clip *c, uint32_t job, int64_t start_at, int64_t end_at, int64_t late, TakeSound take, void *who) {
    const Track *t = &c->movie.sound;
    int64_t skip = scaled(start_at, RATE, SECOND) + late, total = scaled(end_at, RATE, SECOND) - skip, at = 0;
    Decoder d = { 0 };
    char *steps = g_strdup_printf("%s ! audioconvert ! audioresample ! audio/x-raw,format=F32LE,rate=%d,channels=2,layout=interleaved",
        strstr(t->caps, "x-opus") ? "opusdec" : g_sound_decoder, RATE);
    bool ok = start_decoder(&d, c, job, t->caps, steps), any = false;
    g_free(steps);
    // A few pieces from before the part, because each one overlaps the next.
    while (d.next + 1 < t->count && when(t, d.next + 1) < start_at) d.next++;
    d.next -= MIN(d.next, 4u);
    d.last = t->count - 1;
    while (d.last > d.next && when(t, d.last) >= end_at) d.last--;
    d.more = more_sound;
    for (uint32_t type; ok && at < total && (type = next_packet(&d)) != 0;) {
        if (type != BUFFER || d.pts == NEVER) continue;
        any = true;
        int64_t frames = (int64_t)(d.len / FRAME), begins_at = scaled((int64_t)d.pts - EARLIEST, RATE, SECOND) - skip;
        // Rounded times are off by a little. More than that is a hole, or sound that comes twice.
        if (at > 0 && llabs(begins_at - at) <= RATE / 200) begins_at = at;
        int64_t from = MAX(at - begins_at, 0), until = MIN(frames, total - begins_at);
        if (until <= from) continue;
        if (begins_at > at) { ok = take(who, NULL, begins_at - at); at = begins_at; }
        ok = ok && take(who, d.data + from * FRAME, until - from);
        at += until - from;
    }
    stop_decoder(&d);
    return ok && any;
}

// Playing

// PulseAudio's simple interface, which PipeWire has too. It says when a sound will be heard, which
// GStreamer's command can't. It is loaded when it's needed, and without it a part plays silently.
typedef struct PulseForm { int format; uint32_t rate; uint8_t channels; } PulseForm;
typedef struct PulseRoom { uint32_t most, keep, begin, ask, record; } PulseRoom;
static struct {
    void *(*open)(const char *server, const char *app, int direction, const char *device, const char *name, const PulseForm *form, const void *map, const PulseRoom *room, int *error);
    int (*write)(void *out, const void *data, size_t bytes, int *error);
    uint64_t (*latency)(void *out, int *error);  // in microseconds
    void (*close)(void *out);
} g_pulse;

static gpointer load_pulse(gpointer data) {
    (void)data;
    void *lib = dlopen("libpulse-simple.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!lib) return NULL;
    *(void **)&g_pulse.open = dlsym(lib, "pa_simple_new");
    *(void **)&g_pulse.write = dlsym(lib, "pa_simple_write");
    *(void **)&g_pulse.latency = dlsym(lib, "pa_simple_get_latency");
    *(void **)&g_pulse.close = dlsym(lib, "pa_simple_free");
    return g_pulse.open && g_pulse.write && g_pulse.latency && g_pulse.close ? &g_pulse : NULL;
}

static void *open_speakers(void) {
    static GOnce once = G_ONCE_INIT;
    if (!g_once(&once, load_pulse, NULL)) return NULL;
    PulseForm form = { .format = 5, .rate = RATE, .channels = 2 };  // 32-bit floats, little-endian
    PulseRoom room = { .most = UINT32_MAX, .keep = RATE / 10 * FRAME, .begin = UINT32_MAX, .ask = RATE / 50 * FRAME, .record = UINT32_MAX };
    return g_pulse.open(NULL, "Kliq", 1, NULL, "Recording", &form, NULL, &room, NULL);
}

typedef struct Play {
    Clip *clip;
    uint32_t turn;
    int64_t from, to;
    uint32_t max_w, max_h;
    _Atomic bool ready;    // the first picture is there, and the sound may begin
    _Atomic bool alone;    // the pictures don't wait for the sound any more, which ends then
    _Atomic bool silent;   // no sound is to come, so the time goes on by the computer's clock
    _Atomic int64_t zero;  // when the film's start was heard, or would have been
    _Atomic int64_t known; // when that was last found out; 0 before the first sound
} Play;

static int64_t now_ns(void) { return (int64_t)kliq_now_ns(); }

static bool play_over(const Play *p) {
    g_mutex_lock(&g_mu);
    bool over = p->clip != g_clip || p->clip->playing != p->turn;
    g_mutex_unlock(&g_mu);
    return over;
}

typedef struct Voice { Play *play; void *out; int64_t written; bool begun; } Voice;

static bool voice_over(const Voice *v) { return atomic_load(&v->play->alone) || play_over(v->play); }

// Finds out what is being heard now.
static bool hear(const Voice *v) {
    Play *p = v->play;
    int error = 0;
    int64_t late = (int64_t)g_pulse.latency(v->out, &error) * 1000, now = now_ns();
    if (error) return false;
    int64_t heard = scaled(v->written, SECOND, RATE) - late;
    if (heard < 2 * MS) return true;  // it hasn't begun
    int64_t zero = now - heard - p->from, before = atomic_load(&p->zero);
    // It is only roughly known at each moment, and evened out so that the pictures don't stutter.
    if (atomic_load(&p->known) && llabs(zero - before) < 40 * MS) zero = before + (zero - before) / 8;
    atomic_store(&p->zero, zero);
    atomic_store(&p->known, now);
    return true;
}

static bool speak(void *who, const uint8_t *data, int64_t frames) {
    static const uint8_t silence[RATE / 100 * FRAME];
    Voice *v = who;
    while (!v->begun && !atomic_load(&v->play->ready)) {
        if (voice_over(v)) return false;
        g_usleep(2000);
    }
    v->begun = true;
    while (frames > 0) {
        int64_t n = MIN(frames, RATE / 100);
        // This waits while enough is on its way.
        if (voice_over(v) || g_pulse.write(v->out, data ? data : silence, (size_t)n * FRAME, NULL) < 0) return false;
        v->written += n;
        frames -= n;
        if (data) data += n * FRAME;
        if (!hear(v)) return false;
    }
    return true;
}

static gpointer voice_thread(gpointer data) {
    Voice v = { .play = data };
    Play *p = v.play;
    if ((v.out = open_speakers())) {
        read_sound(p->clip, p->turn, p->from, p->to, 0, speak, &v);
        // Where the sound ends early or is damaged, it is silent. That keeps the time to the end.
        speak(&v, NULL, scaled(p->to - p->from, RATE, SECOND) - v.written);
    }
    // What was handed over is still being heard, but it can't be asked for the time any more:
    // PipeWire's stands still from here on, short of the end by what the sound device takes.
    atomic_store(&p->silent, true);
    while (v.out && !voice_over(&v)) g_usleep(10000);
    if (v.out) g_pulse.close(v.out);  // drops what hasn't been heard
    return NULL;
}

// Takes back a picture of playing that nobody has looked at.
static bool take_back(Clip *c) {  // with g_mu
    for (GList *l = c->ready.head; l; l = l->next) {
        Ready *r = l->data;
        if (!r->played) continue;
        g_queue_delete_link(&c->ready, l);
        g_free(r->rgba);
        g_free(r);
        return true;
    }
    return false;
}

// Puts a copy of the picture out, with the moment it shows.
static void hand(const Play *p, const uint8_t *rgba, uint32_t w, uint32_t h, uint64_t ms) {
    Clip *c = p->clip;
    Ready *r = g_new(Ready, 1);
    *r = (Ready){ .is = { .ms = ms, .w = w, .h = h }, .rgba = g_memdup2(rgba, (size_t)w * h * 4), .played = true };
    g_mutex_lock(&g_mu);
    if (c == g_clip && c->playing == p->turn) {
        // The event of the one it replaces is still waiting.
        bool told = take_back(c);
        g_queue_push_tail(&c->ready, r);
        if (!told) tell(c, KLIQ_CLIP_PICTURE);
        r = NULL;
    }
    g_mutex_unlock(&g_mu);
    if (r) g_free(r->rgba);
    g_free(r);
}

// The sound keeps the time, and the computer's clock does when there is none or it stops, as when
// the headphones are unplugged.
static void play_pictures(Play *p, Decoder *d) {
    const Track *v = &p->clip->movie.video;
    uint32_t w, h, n = 0, first = picture_at(v, p->from + MS - 1), last = picture_at(v, p->to - 1);
    fit(v, p->max_w, p->max_h, &w, &h);
    size_t size = (size_t)w * h * 4;
    if (!decode_part(p->clip, p->turn, d, "RGBA", w, h, first, last) || !next_picture(d, first, last, &n) || d->len != size) return;
    uint8_t *rgba = d->data;  // what shows; the decoder holds the one after it
    d->data = NULL;
    d->room = 0;
    bool more = next_picture(d, first, last, &n) && d->len == size, fresh = true, loud = !atomic_load(&p->silent);
    int64_t begun = now_ns(), handed = 0, at = p->from;
    atomic_store(&p->ready, true);
    if (!loud) atomic_store(&p->zero, begun - p->from);
    while (!play_over(p)) {
        int64_t now = now_ns(), known = atomic_load(&p->known);
        // Sleeping speakers, wireless ones above all, can take a second or two to wake up.
        bool stuck = now - (known ? known : begun) > (known ? SECOND / 2 : 3 * SECOND);
        if (loud && (atomic_load(&p->silent) || stuck)) {
            loud = false;
            if (stuck) atomic_store(&p->alone, true);
            if (!known) atomic_store(&p->zero, now - p->from);
        }
        if (!loud || known) at = MAX(at, now - atomic_load(&p->zero));
        // The last frames are a little less than the part, whose ends are whole milliseconds.
        if (at >= p->to - 2 * MS) break;
        // A computer that is too slow leaves pictures out, but not all of them.
        while (more && begins(v, n) <= at / MS * MS + MS - 1 && (!fresh || now_ns() - handed < SECOND / 10)) {
            uint8_t *old = rgba;
            rgba = d->data;
            d->data = old;
            d->room = size;
            fresh = true;
            more = next_picture(d, first, last, &n) && d->len == size;
        }
        // A still screen may be one picture a second. It goes out again to move the line.
        if (fresh || now - handed >= SECOND / 30) {
            hand(p, rgba, w, h, (uint64_t)(at / MS));
            handed = now;
            fresh = false;
        }
        g_usleep(4000);
    }
    g_free(rgba);
}

static gpointer play_thread(gpointer data) {
    Play *p = data;
    Clip *c = p->clip;
    bool sound = c->movie.sound.count > 0 && c->movie.sound.caps && g_sound_decoder;
    if (!sound) atomic_store(&p->silent, true);
    GThread *voice = sound ? g_thread_new("kliq-clip-voice", voice_thread, p) : NULL;
    Decoder d = { 0 };
    play_pictures(p, &d);
    g_mutex_lock(&g_mu);
    if (c->playing == p->turn) {
        c->playing = 0;
        tell(c, KLIQ_CLIP_PLAYED);
    }
    kill_children(c, p->turn);
    g_mutex_unlock(&g_mu);
    atomic_store(&p->alone, true);
    stop_decoder(&d);
    if (voice) g_thread_join(voice);
    g_mutex_lock(&g_mu);
    drop(c);
    g_mutex_unlock(&g_mu);
    g_free(p);
    return NULL;
}

// Takes waiting events about recordings away: those with this number, or all. Only the UI thread
// takes events, and only it calls this.
static void forget(uint32_t id) {
    KliqEvent kept[64];
    uint32_t n = 0;
    for (KliqEvent e; n < 64 && kliq_next_event(&e);) if (e.kind != KLIQ_EVENT_CLIP || (id && e.id != id)) kept[n++] = e;
    for (uint32_t i = 0; i < n; i++) kliq_linux_push(kept[i].kind, kept[i].id, kept[i].t_ns);
}

static void pause_playing(void) {  // with g_mu
    Clip *c = g_clip;
    if (c) {
        if (c->playing) kill_children(c, c->playing);
        c->playing = 0;
        take_back(c);
    }
    forget(KLIQ_CLIP_PLAYED);
}

uint32_t kliq_clip_play(uint64_t from_ms, uint64_t to_ms, uint32_t max_w, uint32_t max_h) {
    static uint32_t turns = SAVING;
    g_mutex_lock(&g_mu);
    pause_playing();
    Clip *c = g_clip;
    bool ok = c && c->open && max_w > 0 && max_h > 0 && from_ms < to_ms && from_ms < (uint64_t)(c->movie.length / MS);
    if (ok) {
        Play *p = g_new0(Play, 1);
        if (++turns <= SAVING) turns = SAVING + 1;
        *p = (Play){ .clip = c, .turn = turns, .from = (int64_t)from_ms * MS, .to = MIN((int64_t)MIN(to_ms, (uint64_t)(c->movie.length / MS + 1)) * MS, c->movie.length), .max_w = max_w, .max_h = max_h };
        c->playing = p->turn;
        c->refs++;
        g_thread_unref(g_thread_new("kliq-clip-play", play_thread, p));
    }
    g_mutex_unlock(&g_mu);
    return ok ? 1u : 0u;
}

// The threads see it within moments, and end by themselves.
void kliq_clip_pause(void) {
    g_mutex_lock(&g_mu);
    pause_playing();
    g_mutex_unlock(&g_mu);
}

// Saving

// What is installed; found once and kept.
static const char *g_video, *g_sound;
static bool g_reads;
static GMutex g_can;  // guards these while they are looked for

static bool has(const char *all, const char *name) {
    char *entry = g_strdup_printf(":  %s: ", name);
    bool here = strstr(all, entry) != NULL;
    g_free(entry);
    return here;
}

static const char *first_of(const char *all, const char *const *names) {
    for (; *names; names++) if (has(all, *names)) return *names;
    return NULL;
}

uint32_t kliq_clip_can(void) {
    // In the order of record_linux.c, so that a part is made like the recording was.
    static const char *const video[] = { "x264enc", "vah264enc", "openh264enc", NULL };
    static const char *const sound[] = { "avenc_aac", "fdkaacenc", "voaacenc", "opusenc", NULL };
    static const char *const needed[] = { "avdec_h264", "gdpdepay", "gdppay", "videoconvert", "videoscale", NULL };
    g_mutex_lock(&g_can);
    if (!g_reads || !g_video) {
        char *all = NULL, *argv[] = { "gst-inspect-1.0", NULL };
        // One list of everything is quicker than a question for each.
        if (g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, &all, NULL, NULL, NULL) && all) {
            g_reads = true;
            for (const char *const *n = needed; *n; n++) g_reads = g_reads && has(all, *n);
            if (has(all, "h264parse") && has(all, "mp4mux")) g_video = first_of(all, video);
            if (has(all, "avdec_aac")) g_sound_decoder = "avdec_aac";
            g_sound = first_of(all, sound);
        }
        g_free(all);
    }
    uint32_t can = g_reads ? KLIQ_CAN_GIF | KLIQ_CAN_PLAY | (g_video ? KLIQ_CAN_TRIM : 0u) : 0u;
    g_mutex_unlock(&g_can);
    return can;
}

typedef struct Save {
    Clip *clip;
    KliqClipSave what;
    char *path, *hidden;
    int64_t from, to;      // in the film's time
    uint32_t first, last;  // pictures, in the order they show
    int fd;                // the unfinished file
    int sound;             // where the encoder takes sound, or -1
    int64_t sent;          // frames of it so far
    bool sound_ok;
} Save;

// The start and the end go to the nearest picture when that is only a moment away. Otherwise one
// would flash up for less time than anyone can see. A picture that stands for long is cut in two.
static int64_t to_picture(const Track *v, int64_t t) {
    int64_t next = begins(v, picture_at(v, t) + 1);
    if (next == INT64_MAX || next - t > 20 * MS) return t;
    return next - t < t - begins(v, picture_at(v, t)) ? next : t;
}

static bool choose(Save *s) {
    const Movie *m = &s->clip->movie;
    const Track *v = &m->video;
    s->from = to_picture(v, (int64_t)MIN(s->what.from_ms, (uint64_t)(m->length / MS)) * MS);
    s->to = MIN((int64_t)MIN(s->what.to_ms, (uint64_t)(m->length / MS + 1)) * MS, m->length);
    s->first = picture_at(v, s->from);
    s->last = picture_at(v, s->to);
    int64_t begun = begins(v, s->last), over = begins(v, s->last + 1);
    // The picture that begins at the end, or just before it, is not part of it any more.
    if (s->last > s->first && over != INT64_MAX && s->to - begun < 20 * MS && s->to - begun <= over - s->to) {
        s->to = begun;
        s->last--;
    } else if (s->last > s->first && begun >= s->to) {
        s->last--;
    }
    return s->to > s->from;
}

static bool next_of(Save *s, Decoder *d, uint32_t *n) {
    if (!next_picture(d, s->first, s->last, n)) return false;
    int64_t done = begins(&s->clip->movie.video, *n) - s->from;
    atomic_store(&s->clip->progress, (uint32_t)CLAMP(scaled(done, 990, s->to - s->from), 0, 990));
    return true;
}

// AAC encoders put their sound this many samples late; what they get is taken from that much later on.
static int64_t encoder_delay(void) {
    if (strcmp(g_sound, "avenc_aac") == 0) return 1024;
    if (strcmp(g_sound, "voaacenc") == 0) return 1600;
    if (strcmp(g_sound, "fdkaacenc") == 0) return 2048;
    return 0;
}

static bool send_sound(void *who, const uint8_t *data, int64_t frames) {
    static const uint8_t silence[4096 * FRAME];
    Save *s = who;
    while (frames > 0) {
        int64_t n = data ? frames : MIN(frames, 4096), at = s->sent;
        uint64_t pts = (uint64_t)scaled(at, SECOND, RATE), end = (uint64_t)scaled(at + n, SECOND, RATE);
        if (!send_buffer(s->clip, s->sound, data ? data : silence, (size_t)n * FRAME, pts, end - pts)) return false;
        s->sent += n;
        frames -= n;
    }
    return true;
}

static bool cut_sound(Save *s) {
    GByteArray *head = g_byte_array_new();
    add_text(head, STREAM_START, HELLO);
    add_text(head, CAPS, "audio/x-raw, format=(string)F32LE, rate=(int)48000, channels=(int)2, layout=(string)interleaved, channel-mask=(bitmask)0x3");
    add_segment(head, 0);
    bool ok = send_all(s->clip, s->sound, head->data, head->len);
    g_byte_array_free(head, TRUE);
    ok = ok && read_sound(s->clip, SAVING, s->from, s->to, encoder_delay(), send_sound, s);
    // This one keeps the last of what it got, so it gets something it may keep.
    if (strcmp(g_sound, "voaacenc") == 0) ok = ok && send_sound(s, NULL, 1600);
    shutdown(s->sound, SHUT_WR);
    return ok;
}

static gpointer sound_thread(gpointer data) {
    Save *s = data;
    s->sound_ok = cut_sound(s);
    return NULL;
}

static char *encoder(const Track *v, bool sound) {
    char *video = kliq_linux_encoder(g_video, v->w, v->h, true);
    GString *a = g_string_new("mp4mux name=m ! fdsink fd=3 fdsrc fd=4 blocksize=262144 ! gdpdepay ! ");
    g_string_append(a, video);
    g_free(video);
    // Only needed by the others, and it forgets how long a picture shows.
    if (strcmp(g_video, "x264enc") != 0) g_string_append(a, " ! h264parse");
    g_string_append(a, " ! " WAIT " ! m.");
    if (sound) g_string_append_printf(a, " fdsrc fd=5 blocksize=262144 ! gdpdepay ! audioconvert ! audioresample ! audio/x-raw,rate=%d,channels=2 ! %s ! " WAIT " ! m.", RATE, g_sound);
    return g_string_free(a, FALSE);
}

// Reads the new file back: it must hold what was asked for, no more and no less.
static bool as_asked(const Save *s, uint32_t pictures, bool sound) {
    Movie m = { 0 };
    bool ok = read_movie(s->fd, &m) && m.video.count == pictures && m.video.w == s->clip->movie.video.w && m.video.h == s->clip->movie.video.h
        && (m.sound.count > 0) == sound && llabs(m.length - (s->to - s->from)) < 100 * MS;
    free_movie(&m);
    return ok;
}

static bool save_mp4(Save *s) {
    Clip *c = s->clip;
    const Movie *m = &c->movie;
    const Track *v = &m->video;
    bool sound = m->sound.count > 0 && begins(&m->sound, 0) < s->to && end_of(&m->sound) > s->from && s->to - s->from > 30 * MS;
    if (sound && (!m->sound.caps || !g_sound || !g_sound_decoder)) return false;  // never quietly without its sound
    int pictures[2], sounds[2] = { -1, -1 };
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pictures) != 0) return false;
    if (sound && socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sounds) != 0) { close(pictures[0]); close(pictures[1]); return false; }
    Child enc = { 0 };
    char *line = encoder(v, sound);
    bool ok = start(&enc, c, SAVING, line, (int[]){ fcntl(s->fd, F_DUPFD_CLOEXEC, 3), pictures[1], sounds[1] }, sound ? 3 : 2);
    g_free(line);
    s->sound = sounds[0];
    GThread *also = ok && sound ? g_thread_new("kliq-clip-sound", sound_thread, s) : NULL;

    Decoder d = { 0 };
    ok = ok && decode_part(c, SAVING, &d, strcmp(g_video, "vah264enc") == 0 ? "NV12" : "I420", v->w, v->h, s->first, s->last);
    // The decoder says how its pictures look, and the encoder has to know the same.
    GByteArray *head = g_byte_array_new();
    add_text(head, STREAM_START, HELLO);
    uint32_t type = 0, count = 0;
    while (ok && type != CAPS) ok = (type = next_packet(&d)) != 0;
    if (ok) {
        d.data[d.len - 1] = 0;
        add_text(head, CAPS, (const char *)d.data);
        add_segment(head, 0);
        ok = send_all(c, pictures[0], head->data, head->len);
    }
    g_byte_array_free(head, TRUE);
    // Each picture shows until the next one, also when the decoder left out a damaged one between.
    uint32_t n = 0;
    uint8_t *held = NULL;
    size_t held_len = 0, held_room = 0;
    int64_t held_at = 0;
    while (ok) {
        bool one = next_of(s, &d, &n);
        int64_t at = one ? MAX(begins(v, n) - s->from, 0) : s->to - s->from;
        // Not every encoder passes on how long the last one shows. If that is long, it comes again near its end.
        bool twice = held && !one && at - held_at > 100 * MS;
        int64_t until = twice ? at - 30 * MS : at;
        if (held) { ok = send_buffer(c, pictures[0], held, held_len, (uint64_t)held_at, (uint64_t)(until - held_at)); count++; }
        if (twice) { ok = ok && send_buffer(c, pictures[0], held, held_len, (uint64_t)until, (uint64_t)(at - until)); count++; }
        if (!one) break;
        uint8_t *old = held;
        size_t old_room = held_room;
        held = d.data; held_len = d.len; held_room = d.room; held_at = count == 0 ? 0 : at;
        d.data = old; d.room = old_room;
    }
    g_free(held);
    ok = ok && count > 0 && d.over && finish(&d.child, false);  // it may also have ended because it failed
    stop_decoder(&d);
    shutdown(pictures[0], SHUT_WR);
    if (!ok && enc.p) g_subprocess_force_exit(enc.p);
    if (also) g_thread_join(also);
    if (sound && !s->sound_ok) ok = false;
    ok = finish(&enc, !ok) && ok;
    close(pictures[0]);
    if (sound) close(sounds[0]);
    return ok && as_asked(s, count, sound);
}

static GMutex g_gif;  // the writer is for one thread at a time, and a cancelled save may still be ending

static bool save_gif(Save *s) {
    const Track *v = &s->clip->movie.video;
    uint32_t w, h, n = 0, side = CLAMP(s->what.max_side, 1u, 65535u), fps = CLAMP(s->what.fps, 1u, 100u);
    fit(v, side, side, &w, &h);
    FILE *file = fdopen(fcntl(s->fd, F_DUPFD_CLOEXEC, 3), "wb");
    g_mutex_lock(&g_gif);
    KliqGif *g = file ? kliq_gif_open(file, w, h) : NULL;
    Decoder d = { 0 };
    bool ok = g && decode_part(s->clip, SAVING, &d, "RGBA", w, h, s->first, s->last);
    uint64_t beat = 0;
    uint32_t count = 0;
    while (ok && next_of(s, &d, &n)) {
        // The pictures of a GIF come at even times; one that shows at none of them is left out.
        while (s->from + (int64_t)beat * SECOND / fps + MS <= begins(v, n)) beat++;
        int64_t at = (int64_t)beat * SECOND / fps;
        if (s->from + at >= s->to || (n < s->last && s->from + at + MS > begins(v, n + 1))) continue;
        ok = d.len == (size_t)w * h * 4 && kliq_gif_add(g, d.data, (uint64_t)(at / MS));
        beat++;
        count++;
    }
    ok = ok && count > 0 && d.over && finish(&d.child, false);  // it may also have ended because it failed
    stop_decoder(&d);
    if (g) ok = kliq_gif_close(g, (uint64_t)((s->to - s->from) / MS)) && ok;
    g_mutex_unlock(&g_gif);
    if (file) ok = fclose(file) == 0 && ok;
    return ok;
}

static gpointer save_thread(gpointer data) {
    Save *s = data;
    Clip *c = s->clip;
    unlink(s->hidden);
    s->fd = open(s->hidden, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    bool ok = s->fd >= 0 && choose(s) && (s->what.kind == KLIQ_CLIP_GIF ? save_gif(s) : save_mp4(s));
    ok = ok && fsync(s->fd) == 0;
    if (s->fd >= 0) close(s->fd);
    g_mutex_lock(&g_mu);
    bool cancelled = c->cancelled || c != g_clip;
    g_mutex_unlock(&g_mu);
    // Not while the UI thread could be waiting: removing a long film takes a moment.
    ok = ok && !cancelled && rename(s->hidden, s->path) == 0;
    if (!ok) unlink(s->hidden);
    g_mutex_lock(&g_mu);
    if (ok) atomic_store(&c->progress, 1000);
    c->saving = false;
    tell(c, ok ? KLIQ_CLIP_SAVED : cancelled ? KLIQ_CLIP_CANCELLED : KLIQ_CLIP_UNSAVED);
    g_unfinished--;
    g_cond_broadcast(&g_settled);
    drop(c);
    g_mutex_unlock(&g_mu);
    free(s->path);
    g_free(s->hidden);
    g_free(s);
    return NULL;
}

// The name of the unfinished file, next to the finished one. `clean_up` in app/recording.blood knows
// it by its beginning and its end, and removes what a crash left.
static char *hidden_name(const char *path) {
    char *dir = g_path_get_dirname(path), *name = g_path_get_basename(path);
    if (g_str_has_suffix(name, ".mp4")) name[strlen(name) - 4] = 0;
    char *hidden = g_strdup_printf("%s/.%s%s.mp4.part", dir, g_str_has_prefix(name, "Kliq ") ? "" : "Kliq ", name);
    g_free(dir);
    g_free(name);
    return hidden;
}

uint32_t kliq_clip_save(const KliqClipSave *what, const uint8_t *path, size_t len) {
    uint32_t can = kliq_clip_can();
    if (!what || !(can & (what->kind == KLIQ_CLIP_GIF ? KLIQ_CAN_GIF : KLIQ_CAN_TRIM))) return 0;
    char *to = kliq_linux_text(path, len);
    g_mutex_lock(&g_mu);
    Clip *c = g_clip;
    struct stat from, there;
    bool ok = to && c && c->open && !c->saving && what->to_ms > what->from_ms;
    ok = ok && !(stat(to, &there) == 0 && fstat(c->fd, &from) == 0 && there.st_ino == from.st_ino && there.st_dev == from.st_dev);
    if (ok) {
        Save *s = g_new0(Save, 1);
        *s = (Save){ .clip = c, .what = *what, .path = to, .hidden = hidden_name(to), .fd = -1, .sound = -1 };
        to = NULL;
        c->saving = true;
        c->cancelled = false;
        atomic_store(&c->progress, 0);
        c->refs++;
        g_unfinished++;
        g_thread_unref(g_thread_new("kliq-clip-save", save_thread, s));
    }
    g_mutex_unlock(&g_mu);
    free(to);
    return ok ? 1u : 0u;
}

uint32_t kliq_clip_progress(void) { return g_clip ? atomic_load(&g_clip->progress) : 0; }

void kliq_clip_cancel(void) {
    g_mutex_lock(&g_mu);
    if (g_clip && g_clip->saving) {
        g_clip->cancelled = true;
        kill_children(g_clip, SAVING);
    }
    g_mutex_unlock(&g_mu);
}

// Opening and closing

static gpointer open_thread(gpointer data) {
    Clip *c = data;
    int fd = open(c->path, O_RDONLY | O_CLOEXEC);
    Movie m = { 0 };
    bool ok = kliq_clip_can() && read_movie(fd, &m);
    if (!ok) free_movie(&m);
    g_mutex_lock(&g_mu);
    c->fd = fd;
    c->movie = m;
    c->open = ok;
    tell(c, ok ? KLIQ_CLIP_OPENED : KLIQ_CLIP_BROKEN);
    drop(c);
    g_mutex_unlock(&g_mu);
    return NULL;
}

// Ends all that goes on for the open recording, without waiting. Its threads see that it is no
// longer the open one.
static void leave(void) {  // with g_mu
    Clip *c = g_clip;
    if (!c) return;
    g_clip = NULL;
    for (guint i = 0; i < c->children->len; i++) g_subprocess_force_exit(((Child *)c->children->pdata[i])->p);
    g_cond_broadcast(&c->asked);
    drop(c);
    forget(0);
}

void kliq_clip_open(const uint8_t *path, size_t len) {
    Clip *c = g_new0(Clip, 1);
    c->path = kliq_linux_text(path, len);
    c->fd = -1;
    c->refs = 2;  // the open one, and its thread
    c->children = g_ptr_array_new();
    g_cond_init(&c->asked);
    for (int i = 0; i < 2; i++) g_queue_init(&c->wants[i]);
    g_queue_init(&c->ready);
    g_mutex_lock(&g_mu);
    leave();
    g_clip = c;
    g_mutex_unlock(&g_mu);
    g_thread_unref(g_thread_new("kliq-clip-open", open_thread, c));
}

void kliq_clip_close(void) {
    g_mutex_lock(&g_mu);
    leave();
    while (g_unfinished > 0) g_cond_wait(&g_settled, &g_mu);
    g_mutex_unlock(&g_mu);
}

uint32_t kliq_clip_info(KliqClip *out) {
    g_mutex_lock(&g_mu);
    bool open = out && g_clip && g_clip->open;
    if (open) {
        const Movie *m = &g_clip->movie;
        *out = (KliqClip){ .ms = (uint64_t)(m->length / MS), .w = m->video.w, .h = m->video.h, .sound = m->sound.count > 0 };
    }
    g_mutex_unlock(&g_mu);
    return open ? 1u : 0u;
}

void kliq_clip_want(uint32_t slot, uint64_t ms, uint32_t max_w, uint32_t max_h) {
    int which = slot == 0 ? 0 : 1;
    g_mutex_lock(&g_mu);
    Clip *c = g_clip;
    if (c && c->open && max_w > 0 && max_h > 0) {
        // What nobody has begun with is replaced by the newer wish for the same place.
        for (GList *l = c->wants[which].head, *next; l; l = next) {
            next = l->next;
            if (((Want *)l->data)->slot != slot) continue;
            g_free(l->data);
            g_queue_delete_link(&c->wants[which], l);
        }
        Want *w = g_new(Want, 1);
        *w = (Want){ .ms = ms, .slot = slot, .max_w = max_w, .max_h = max_h };
        g_queue_push_tail(&c->wants[which], w);
        if (!c->looks[which]) {
            Look *k = g_new(Look, 1);
            *k = (Look){ .clip = c, .which = which };
            c->looks[which] = true;
            c->refs++;
            g_thread_unref(g_thread_new("kliq-clip-look", look_thread, k));
        }
        g_cond_broadcast(&c->asked);
    }
    g_mutex_unlock(&g_mu);
}

uint32_t kliq_clip_picture_info(KliqClipPicture *out) {
    g_mutex_lock(&g_mu);
    const Ready *r = g_clip ? g_queue_peek_head(&g_clip->ready) : NULL;
    if (r && out) *out = r->is;
    g_mutex_unlock(&g_mu);
    return r && out ? 1u : 0u;
}

size_t kliq_clip_picture(uint8_t *out, size_t cap) {
    g_mutex_lock(&g_mu);
    Ready *r = g_clip ? g_queue_peek_head(&g_clip->ready) : NULL;
    size_t size = r ? (size_t)r->is.w * r->is.h * 4 : 0;
    if (r && out && cap >= size) g_queue_pop_head(&g_clip->ready); else r = NULL;
    g_mutex_unlock(&g_mu);
    if (r) {
        memcpy(out, r->rgba, size);
        g_free(r->rgba);
        g_free(r);
    }
    return size;
}
