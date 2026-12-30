// Reads finished recordings, plays them and saves parts of them, with Media Foundation and WASAPI.
//
// Every open recording has one worker thread for pictures the window asks for, the MP4 and the GIF.
// While it saves it still answers questions for pictures, one between two frames. Playing has a
// thread of its own.
//
// The first half has no Windows in it and checks itself anywhere:
//   cc -std=c23 -Wall -Wextra -fsanitize=address,undefined -DKLIQ_CLIP_TEST native/win/clip_win.c -o /tmp/clip && /tmp/clip
#ifndef KLIQ_CLIP_TEST
#include "kliq_win.h"
#include "encode_win.h"
#include "gif.h"
#include <audioclient.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <wchar.h>
#endif
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SECOND 10000000ll  // Media Foundation counts in 100 ns
#define MS 10000ll

static int64_t least(int64_t a, int64_t b) { return a < b ? a : b; }
static int64_t most(int64_t a, int64_t b) { return a > b ? a : b; }

// Times

// The millisecond a picture begins at. The user picks whole milliseconds, so everything that asks
// which picture shows at one goes through this, and a saved part begins with what the window showed.
static uint64_t ms_of(int64_t t) { return t <= 0 ? 0 : (uint64_t)((t + MS / 2) / MS); }

// Where a picture goes in the new file. One that began before the part, or the first, is at 0.
static int64_t new_time(int64_t t, uint64_t from_ms, bool first, int64_t before) {
    if (first || ms_of(t) <= from_ms) return 0;
    return most(t - (int64_t)from_ms * MS, before + 1);
}

// Milliseconds between the pictures of a GIF. It counts in hundredths of a second, so only such
// steps are even, and browsers slow down anything faster than fifty a second.
static uint32_t gif_step(uint32_t fps) {
    if (fps == 0) fps = 10;
    uint32_t step = (100 + fps - 1) / fps * 10;
    return step < 20 ? 20 : step;
}

static uint32_t share(uint64_t done, uint64_t all) { return all == 0 || done >= all ? 1000 : (uint32_t)(done * 1000 / all); }

// Sound

static int64_t frame_at(int64_t t, int64_t rate) { return (t * rate + (t < 0 ? -SECOND / 2 : SECOND / 2)) / SECOND; }

typedef struct Part { int64_t first, end; } Part;  // frames of sound, without `end`

static Part sound_part(uint64_t from_ms, uint64_t to_ms, int64_t rate) {
    return (Part){ ((int64_t)from_ms * rate + 999) / 1000, (int64_t)to_ms * rate / 1000 };
}

typedef struct Cut { int64_t silence, skip, frames; } Cut;

// What to write of `frames` frames heard at `at`, when everything before `written` is in the file.
// Time stamps are rounded, so up to 2 ms of difference isn't a hole.
static Cut sound_cut(int64_t at, int64_t frames, Part part, int64_t written, int64_t rate) {
    int64_t lo = most(at, part.first), hi = least(at + frames, part.end);
    if (hi <= lo) return (Cut){ 0 };
    int64_t silence = 0, slack = rate / 500;
    if (lo > written + slack) silence = lo - written;
    else if (lo < written - slack) lo = written;
    int64_t n = least(hi - lo, part.end - written - silence);
    return n <= 0 ? (Cut){ 0 } : (Cut){ silence, lo - at, n };
}

// Pictures

typedef struct Area { int x, y, w, h; } Area;

// The part of a decoded picture that is meant to be seen. Coded sizes are multiples of 16; the rest
// is said by the aperture, or else only by the size in the file.
static Area visible(int w, int h, Area aperture, int file_w, int file_h) {
    Area a = aperture;
    if (a.x >= 0 && a.y >= 0 && a.w > 0 && a.h > 0 && a.w <= w - a.x && a.h <= h - a.y) return a;
    if (file_w > 0 && file_h > 0 && file_w <= w && file_h <= h && w - file_w < 32 && h - file_h < 32) return (Area){ 0, 0, file_w, file_h };
    return (Area){ 0, 0, w, h };
}

// As large as it fits, never larger than it is.
static void fit(int w, int h, uint32_t max_w, uint32_t max_h, int *to_w, int *to_h) {
    double k = 1.0;
    if ((double)max_w / w < k) k = (double)max_w / w;
    if ((double)max_h / h < k) k = (double)max_h / h;
    *to_w = (int)least(most((int64_t)(w * k + 0.5), 1), w);
    *to_h = (int)least(most((int64_t)(h * k + 0.5), 1), h);
}

// Video keeps black at 16 and white at 235; screens want 0 to 255.
static void full_range(uint8_t map[256]) {
    for (int i = 0; i < 256; i++) map[i] = (uint8_t)least(most(((i - 16) * 255 + 109) / 219, 0), 255);
}

// Adds up one row for `dw` columns. Each sum has the weight `sw`.
static void squeeze(const uint8_t *restrict p, int sw, uint32_t *restrict out, int dw) {
    uint32_t b = 0, g = 0, r = 0, room = (uint32_t)sw;
    for (int x = 0; x < sw; x++, p += 4) {
        for (uint32_t rest = (uint32_t)dw; rest > 0;) {
            uint32_t part = rest < room ? rest : room;
            b += part * p[0]; g += part * p[1]; r += part * p[2];
            rest -= part;
            room -= part;
            if (room > 0) continue;
            out[0] = r; out[1] = g; out[2] = b;
            out += 3;
            b = g = r = 0;
            room = (uint32_t)sw;
        }
    }
}

// BGRA to opaque RGBA of the same or a smaller size, where every pixel is the average of what it
// covers. `stride` is negative when the rows go up. False without memory.
static bool shrink(const uint8_t *bgra, ptrdiff_t stride, int sw, int sh, uint8_t *rgba, int dw, int dh, const uint8_t map[256]) {
    if (dw == sw && dh == sh) {
        for (int y = 0; y < sh; y++) {
            const uint8_t *p = bgra + stride * y;
            for (int x = 0; x < sw; x++, p += 4, rgba += 4) { rgba[0] = map[p[2]]; rgba[1] = map[p[1]]; rgba[2] = map[p[0]]; rgba[3] = 255; }
        }
        return true;
    }
    size_t n = (size_t)dw * 3;
    uint32_t *line = malloc(n * sizeof *line);
    uint64_t *sum = calloc(n, sizeof *sum);
    uint64_t all = (uint64_t)sw * (uint64_t)sh;
    int64_t edge = sh;  // where the row being filled ends, in units of 1/dh source rows
    for (int y = 0; line && sum && y < sh; y++) {
        squeeze(bgra + stride * y, sw, line, dw);
        for (int64_t at = (int64_t)y * dh, end = at + dh; at < end;) {
            int64_t part = least(end, edge) - at;
            for (size_t i = 0; i < n; i++) sum[i] += (uint64_t)part * line[i];
            at += part;
            if (at < edge) continue;
            for (int x = 0; x < dw; x++, rgba += 4) {
                for (int c = 0; c < 3; c++) rgba[c] = map[(sum[x * 3 + c] + all / 2) / all];
                rgba[3] = 255;
            }
            memset(sum, 0, n * sizeof *sum);
            edge += sh;
        }
    }
    bool ok = line && sum;
    free(line);
    free(sum);
    return ok;
}

// The visible part of an NV12 picture whose planes have `rows` rows, tightly packed. All of `a` is even.
static void pack_nv12(const uint8_t *top, ptrdiff_t stride, int rows, Area a, uint8_t *out) {
    for (int y = 0; y < a.h; y++, out += a.w) memcpy(out, top + stride * (a.y + y) + a.x, (size_t)a.w);
    const uint8_t *uv = top + stride * rows;
    for (int y = 0; y < a.h / 2; y++, out += a.w) memcpy(out, uv + stride * (a.y / 2 + y) + a.x, (size_t)a.w);
}

#ifndef KLIQ_CLIP_TEST

#define VIDEO ((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM)
#define AUDIO ((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM)
#define ASKS 256
#define MOST_READY 32       // pictures waiting to be taken; the event queue holds 64
#define NEAR_MS 1000        // decoding on is quicker than looking for a key frame
#define LEAD (SECOND / 10)  // the AAC decoder needs a moment to get going

static const GUID IN_100_NS = { 0 };

typedef struct Clip Clip;

typedef struct Shape {
    int w, h;  // as decoded
    Area seen;
    LONG stride;
    bool limited;
} Shape;

typedef struct Picture {
    IMFSample *sample;
    int64_t t;
    Shape shape;
} Picture;

typedef enum Form { AS_STORED, AS_RGB, AS_NV12 } Form;

// A recording being read from some place on.
typedef struct Film {
    Clip *clip;
    bool saving;  // a cancelled save stops it
    LONG turn;    // when it plays, which time that is; the end of that time stops it
    bool blind;   // only the sound is read
    Form form;
    bool sound;
    int64_t lead;  // how much earlier to begin
    IMFSourceReader *reader;
    Shape shape;  // of the next picture
    UINT32 rate, channels;
    bool ended;
    bool rigid;  // it can only be read from start to end
    Picture now, next;  // for film_at
} Film;

typedef struct Ask { uint32_t slot, max_w, max_h; uint64_t ms; } Ask;

typedef struct Ready {
    struct Ready *next;
    KliqClipPicture is;
    bool played;
    uint8_t rgba[];
} Ready;

struct Clip {
    wchar_t *path;
    volatile LONG gone, cancel, progress;
    volatile LONG playing;  // which time it is playing, counted over all recordings; 0 when it isn't
    Film view;  // only the worker uses it
    // The rest belongs to g_mu.
    CONDITION_VARIABLE work;
    bool open;
    KliqClip info;
    Ask asks[ASKS];
    int asked;
    Ready *first, *last;
    int ready;
    int players;  // threads, also those that are about to end
    bool saving, begun;
    KliqClipSave what;
    wchar_t *to;
};

static SRWLOCK g_mu = SRWLOCK_INIT;
static Clip *g_clip;  // only the UI thread changes it
static int g_workers;
static CONDITION_VARIABLE g_left = CONDITION_VARIABLE_INIT;
static SRWLOCK g_gif = SRWLOCK_INIT;  // a cancelled GIF may still be ending when the next begins

static bool is_set(volatile LONG *flag) { return InterlockedCompareExchange(flag, 0, 0) != 0; }

// Reading

static bool film_stopped(const Film *f) {
    return is_set(&f->clip->gone) || (f->saving && is_set(&f->clip->cancel)) || (f->turn && InterlockedCompareExchange(&f->clip->playing, 0, 0) != f->turn);
}

static void picture_drop(Picture *p) {
    if (p->sample) IMFSample_Release(p->sample);
    *p = (Picture){ 0 };
}

static void film_close(Film *f) {
    picture_drop(&f->now);
    picture_drop(&f->next);
    if (f->reader) IMFSourceReader_Release(f->reader);
    f->reader = NULL;
    f->ended = false;
}

static bool get_size(IMFMediaType *t, REFGUID key, UINT32 *a, UINT32 *b) {
    UINT64 both = 0;
    if (FAILED(IMFMediaType_GetUINT64(t, key, &both))) return false;
    *a = (UINT32)(both >> 32);
    *b = (UINT32)both;
    return true;
}

static HRESULT set_size(IMFMediaType *t, REFGUID key, UINT32 a, UINT32 b) { return IMFMediaType_SetUINT64(t, key, (UINT64)a << 32 | b); }

// 0 means unknown for everything asked here, the same as nothing.
static UINT32 number(IMFMediaType *t, REFGUID key, UINT32 without) {
    UINT32 n = 0;
    return t && SUCCEEDED(IMFMediaType_GetUINT32(t, key, &n)) && n != 0 ? n : without;
}

static HRESULT read_shape(Film *f) {
    IMFMediaType *t = NULL, *stored = NULL;
    HRESULT hr = IMFSourceReader_GetCurrentMediaType(f->reader, VIDEO, &t);
    if (FAILED(hr)) return hr;
    UINT32 w = 0, h = 0, file_w = 0, file_h = 0;
    if (!get_size(t, &MF_MT_FRAME_SIZE, &w, &h) || w < 2 || h < 2 || w > 16384 || h > 16384) hr = MF_E_INVALIDMEDIATYPE;
    if (SUCCEEDED(hr)) {
        if (SUCCEEDED(IMFSourceReader_GetNativeMediaType(f->reader, VIDEO, 0, &stored))) get_size(stored, &MF_MT_FRAME_SIZE, &file_w, &file_h);
        MFVideoArea a = { 0 };
        Area aperture = { 0 };
        if (SUCCEEDED(IMFMediaType_GetBlob(t, &MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8 *)&a, sizeof a, NULL)))
            aperture = (Area){ a.OffsetX.value, a.OffsetY.value, (int)a.Area.cx, (int)a.Area.cy };
        // Without a stride RGB rows go up from the bottom, as in every Windows bitmap.
        LONG usual = f->form == AS_RGB ? -(LONG)w * 4 : (LONG)w;
        f->shape = (Shape){
            .w = (int)w, .h = (int)h,
            .seen = visible((int)w, (int)h, aperture, file_w <= w ? (int)file_w : 0, file_h <= h ? (int)file_h : 0),
            .stride = (LONG)number(t, &MF_MT_DEFAULT_STRIDE, (UINT32)usual),
            .limited = f->form == AS_RGB && number(t, &MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_0_255) == MFNominalRange_16_235,
        };
    }
    if (stored) IMFMediaType_Release(stored);
    IMFMediaType_Release(t);
    return hr;
}

// Fails for sound the AAC encoder doesn't take.
static HRESULT read_tone(Film *f) {
    IMFMediaType *t = NULL;
    HRESULT hr = IMFSourceReader_GetCurrentMediaType(f->reader, AUDIO, &t);
    if (FAILED(hr)) return hr;
    f->rate = number(t, &MF_MT_AUDIO_SAMPLES_PER_SECOND, 0);
    f->channels = number(t, &MF_MT_AUDIO_NUM_CHANNELS, 0);
    bool fits = (f->rate == 44100 || f->rate == 48000) && (f->channels == 1 || f->channels == 2) && number(t, &MF_MT_AUDIO_BITS_PER_SAMPLE, 0) == 16;
    IMFMediaType_Release(t);
    return fits ? S_OK : MF_E_INVALIDMEDIATYPE;
}

static HRESULT ask_pictures(Film *f, bool say_range) {
    IMFMediaType *t = NULL;
    HRESULT hr = MFCreateMediaType(&t);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetGUID(t, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    if (SUCCEEDED(hr)) hr = IMFMediaType_SetGUID(t, &MF_MT_SUBTYPE, f->form == AS_RGB ? &MFVideoFormat_RGB32 : &MFVideoFormat_NV12);
    if (SUCCEEDED(hr) && say_range) hr = IMFMediaType_SetUINT32(t, &MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_0_255);
    if (SUCCEEDED(hr)) hr = IMFSourceReader_SetCurrentMediaType(f->reader, VIDEO, NULL, t);
    if (t) IMFMediaType_Release(t);
    return hr;
}

// 16-bit sound as it was recorded, or else changed to what Kliq records.
static HRESULT ask_sound(Film *f) {
    HRESULT hr = E_FAIL;
    for (int way = 0; way < 2 && FAILED(hr); way++) {
        IMFMediaType *t = NULL;
        hr = MFCreateMediaType(&t);
        if (SUCCEEDED(hr)) hr = IMFMediaType_SetGUID(t, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
        if (SUCCEEDED(hr)) hr = IMFMediaType_SetGUID(t, &MF_MT_SUBTYPE, &MFAudioFormat_PCM);
        if (SUCCEEDED(hr)) hr = IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        if (SUCCEEDED(hr) && way == 1) {
            IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
            IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_NUM_CHANNELS, 2);
            IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
            hr = IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 48000 * 4);
        }
        if (SUCCEEDED(hr)) hr = IMFSourceReader_SetCurrentMediaType(f->reader, AUDIO, NULL, t);
        if (SUCCEEDED(hr)) hr = read_tone(f);
        if (t) IMFMediaType_Release(t);
    }
    return hr;
}

static HRESULT film_try(Film *f, const GUID *processing) {
    IMFAttributes *a = NULL;
    HRESULT hr = MFCreateAttributes(&a, 1);
    if (SUCCEEDED(hr) && processing) hr = IMFAttributes_SetUINT32(a, processing, TRUE);
    if (SUCCEEDED(hr)) hr = MFCreateSourceReaderFromURL(f->clip->path, a, &f->reader);
    if (a) IMFAttributes_Release(a);
    if (SUCCEEDED(hr)) hr = IMFSourceReader_SetStreamSelection(f->reader, (DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    if (SUCCEEDED(hr) && !f->blind) hr = IMFSourceReader_SetStreamSelection(f->reader, VIDEO, TRUE);
    if (SUCCEEDED(hr) && f->sound) hr = IMFSourceReader_SetStreamSelection(f->reader, AUDIO, TRUE);
    if (SUCCEEDED(hr) && f->form != AS_STORED) {
        HRESULT asked = f->form == AS_RGB ? ask_pictures(f, true) : E_FAIL;
        hr = SUCCEEDED(asked) ? asked : ask_pictures(f, false);
    }
    if (SUCCEEDED(hr) && f->sound) hr = ask_sound(f);
    if (SUCCEEDED(hr) && !f->blind) hr = read_shape(f);
    if (FAILED(hr)) film_close(f);
    return hr;
}

// Begins at the start of the recording.
static HRESULT film_open(Film *f) {
    film_close(f);
    if (!f->clip->path) return E_INVALIDARG;
    if (f->form != AS_RGB) return film_try(f, NULL);
    HRESULT hr = film_try(f, &MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING);
    return SUCCEEDED(hr) ? hr : film_try(f, &MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING);
}

// The next piece of a stream; S_FALSE and none at its end.
static HRESULT read_next(Film *f, DWORD stream, int64_t *t, IMFSample **out) {
    *out = NULL;
    for (;;) {
        if (film_stopped(f)) return E_ABORT;
        DWORD which = 0, flags = 0;
        LONGLONG at = 0;
        IMFSample *sample = NULL;
        HRESULT hr = IMFSourceReader_ReadSample(f->reader, stream, 0, &which, &flags, &at, &sample);
        if (SUCCEEDED(hr) && (flags & MF_SOURCE_READERF_ERROR)) hr = E_FAIL;
        // The first picture often brings the real coded size, and it is the one the new type is for.
        if (SUCCEEDED(hr) && (flags & (MF_SOURCE_READERF_NATIVEMEDIATYPECHANGED | MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED)))
            hr = stream == VIDEO ? read_shape(f) : read_tone(f);
        if (FAILED(hr)) {
            if (sample) IMFSample_Release(sample);
            return hr;
        }
        if (sample) {
            *t = at;
            *out = sample;
            return S_OK;
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) return S_FALSE;
        // Otherwise it was only a message, such as a gap in the stream.
    }
}

static HRESULT read_picture(Film *f, Picture *p) {
    *p = (Picture){ 0 };
    HRESULT hr = read_next(f, VIDEO, &p->t, &p->sample);
    p->shape = f->shape;
    if (hr == S_FALSE) f->ended = true;
    return hr;
}

// Goes to the key frame before a moment and reads it. Media Foundation doesn't promise where it
// lands, so when that is too late this goes further back, in the end to the start.
static HRESULT film_seek(Film *f, uint64_t ms, Picture *p) {
    for (int64_t back = 0;; back = back ? back * 4 : 2 * SECOND) {
        int64_t from = most((int64_t)ms * MS - f->lead - back, 0);
        PROPVARIANT place;
        memset(&place, 0, sizeof place);
        place.vt = VT_I8;
        place.hVal.QuadPart = from;
        f->ended = false;
        *p = (Picture){ 0 };
        HRESULT hr = IMFSourceReader_SetCurrentPosition(f->reader, &IN_100_NS, &place);
        if (FAILED(hr)) {
            if (from > 0) continue;
            hr = film_open(f);
            if (FAILED(hr)) return hr;
            f->rigid = true;
        }
        hr = read_picture(f, p);
        if (hr == E_ABORT || from == 0 || (hr == S_OK && ms_of(p->t) <= ms)) return hr;
        picture_drop(p);
        // It is damaged there. A reader that failed once may never work again.
        if (FAILED(hr) && FAILED(hr = film_open(f))) return hr;
    }
}

static bool film_is_near(const Film *f, uint64_t ms) {
    if (!f->reader || !f->now.sample || ms_of(f->now.t) > ms) return false;
    return f->next.sample ? f->rigid || ms < ms_of(f->next.t) + NEAR_MS : f->ended;
}

// Makes `now` the picture that shows at a moment: the last one that began by then.
static HRESULT film_at(Film *f, uint64_t ms) {
    HRESULT hr = S_OK;
    if (!film_is_near(f, ms)) {
        picture_drop(&f->now);
        picture_drop(&f->next);
        hr = film_seek(f, ms, &f->now);
        if (hr != S_OK) return FAILED(hr) ? hr : MF_E_END_OF_STREAM;
        hr = read_picture(f, &f->next);
    }
    while (hr == S_OK && f->next.sample && ms_of(f->next.t) <= ms) {
        picture_drop(&f->now);
        f->now = f->next;
        hr = read_picture(f, &f->next);
    }
    // In a file with a damaged end the window goes on showing the last good picture. Saving doesn't.
    if (FAILED(hr) && hr != E_ABORT && !f->saving) hr = S_OK;
    return FAILED(hr) ? hr : S_OK;
}

// The nearest key frame, for the film strip.
static HRESULT film_near(Film *f, uint64_t ms) {
    if (f->rigid || film_is_near(f, ms)) return film_at(f, ms);
    picture_drop(&f->now);
    picture_drop(&f->next);
    HRESULT hr = film_seek(f, ms, &f->now);
    return hr == S_FALSE ? MF_E_END_OF_STREAM : hr;
}

typedef struct Locked {
    IMFMediaBuffer *buf;
    IMF2DBuffer *flat;
    const uint8_t *top;  // the first row
    ptrdiff_t stride;
} Locked;

static void picture_unlock(Locked *l) {
    if (l->flat) {
        if (l->top) IMF2DBuffer_Unlock2D(l->flat);
        IMF2DBuffer_Release(l->flat);
    } else if (l->top) {
        IMFMediaBuffer_Unlock(l->buf);
    }
    if (l->buf) IMFMediaBuffer_Release(l->buf);
    *l = (Locked){ 0 };
}

static HRESULT picture_lock(const Picture *p, Form form, Locked *l) {
    *l = (Locked){ 0 };
    int64_t row = form == AS_RGB ? (int64_t)p->shape.w * 4 : p->shape.w;
    int64_t rows = form == AS_RGB ? p->shape.h : (int64_t)p->shape.h + (p->shape.h + 1) / 2;
    BYTE *data = NULL;
    HRESULT hr = IMFSample_ConvertToContiguousBuffer(p->sample, &l->buf);
    if (FAILED(hr)) return hr;
    if (SUCCEEDED(IMFMediaBuffer_QueryInterface(l->buf, &IID_IMF2DBuffer, (void **)&l->flat))) {
        DWORD bytes = 0;
        LONG pitch = 0;
        hr = IMF2DBuffer_GetContiguousLength(l->flat, &bytes);
        if (SUCCEEDED(hr) && bytes < row * rows) hr = MF_E_BUFFERTOOSMALL;
        if (SUCCEEDED(hr)) hr = IMF2DBuffer_Lock2D(l->flat, &data, &pitch);
        if (SUCCEEDED(hr)) { l->top = data; l->stride = pitch; }
    } else {
        l->flat = NULL;
        DWORD bytes = 0;
        hr = IMFMediaBuffer_Lock(l->buf, &data, NULL, &bytes);
        if (SUCCEEDED(hr)) {
            int64_t step = llabs((long long)p->shape.stride);
            l->top = data;
            l->stride = p->shape.stride;
            if (bytes < step * rows) hr = MF_E_BUFFERTOOSMALL;
            else if (l->stride < 0) l->top = data + step * (rows - 1);
        }
    }
    if (SUCCEEDED(hr) && (llabs((long long)l->stride) < row || (form == AS_NV12 && l->stride < 0))) hr = MF_E_INVALIDMEDIATYPE;
    if (FAILED(hr)) picture_unlock(l);
    return hr;
}

static HRESULT picture_rgba(const Picture *p, int w, int h, uint8_t *out) {
    Locked l;
    HRESULT hr = picture_lock(p, AS_RGB, &l);
    if (FAILED(hr)) return hr;
    uint8_t map[256];
    if (p->shape.limited) full_range(map);
    else for (int i = 0; i < 256; i++) map[i] = (uint8_t)i;
    Area a = p->shape.seen;
    if (!shrink(l.top + l.stride * a.y + (ptrdiff_t)a.x * 4, l.stride, a.w, a.h, out, w, h, map)) hr = E_OUTOFMEMORY;
    picture_unlock(&l);
    return hr;
}

// Pictures for the window

// The caller holds the lock.
static bool has_ask(const Clip *c) { return c->open && c->asked > 0 && c->ready < MOST_READY; }

static Ready *draw(Clip *c, const Ask *a) {
    Film *f = &c->view;
    uint64_t ms = (uint64_t)least((int64_t)a->ms, (int64_t)c->info.ms);
    HRESULT hr = f->reader ? S_OK : film_open(f);
    if (SUCCEEDED(hr)) hr = a->slot == 0 ? film_at(f, ms) : film_near(f, ms);
    Ready *r = NULL;
    if (SUCCEEDED(hr)) {
        int w, h;
        fit(f->now.shape.seen.w, f->now.shape.seen.h, a->max_w, a->max_h, &w, &h);
        r = malloc(sizeof *r + (size_t)w * (size_t)h * 4);
        if (r) {
            r->next = NULL;
            r->played = false;
            r->is = (KliqClipPicture){ .ms = a->ms, .slot = a->slot, .w = (uint32_t)w, .h = (uint32_t)h };
            hr = picture_rgba(&f->now, w, h, r->rgba);
        }
    }
    if (FAILED(hr)) {
        film_close(f);  // a reader that failed once may never work again
        free(r);
        r = NULL;
    }
    return r;
}

// The caller holds the lock.
static void append(Clip *c, Ready *r) {
    if (c->last) c->last->next = r;
    else c->first = r;
    c->last = r;
    c->ready++;
}

// Answers one question, the one for the large picture first. False when there is none.
static bool serve(Clip *c) {
    Ask a = { 0 };
    AcquireSRWLockExclusive(&g_mu);
    bool any = has_ask(c);
    if (any) {
        int at = 0;
        for (int i = 0; i < c->asked; i++) if (c->asks[i].slot == 0) { at = i; break; }
        a = c->asks[at];
        c->asked--;
        memmove(c->asks + at, c->asks + at + 1, (size_t)(c->asked - at) * sizeof a);
    }
    ReleaseSRWLockExclusive(&g_mu);
    if (!any) return false;
    Ready *r = draw(c, &a);
    if (!r) return true;
    AcquireSRWLockExclusive(&g_mu);
    // One that was wanted before playing began would show the wrong moment now.
    if (c == g_clip && !(a.slot == 0 && c->playing)) {
        append(c, r);
        kliq_win_push(KLIQ_EVENT_CLIP, KLIQ_CLIP_PICTURE, kliq_now_ns());
        r = NULL;
    }
    ReleaseSRWLockExclusive(&g_mu);
    free(r);
    return true;
}

// Saving

typedef struct Save {
    Clip *clip;
    KliqClipSave what;
    Film film;
    IMFByteStream *file;
    IMFSinkWriter *writer;
    DWORD video, sound;
    int w, h;
    IMFSample *held;  // written once it's known how long it shows
    int64_t held_t;
    Part part;  // of the sound
    int64_t written;
    UINT32 rate, channels;
    uint64_t behind;  // pictures the encoder may be behind
} Save;

static void show_progress(Save *s, uint64_t ms) {
    uint64_t from = s->what.from_ms;
    InterlockedExchange(&s->clip->progress, (LONG)share(ms > from ? ms - from : 0, s->what.to_ms - from));
}

static HRESULT add_video(Save *s) {
    IMFMediaType *out = NULL, *in = NULL, *now = NULL, *stored = NULL;
    IMFSourceReader_GetCurrentMediaType(s->film.reader, VIDEO, &now);
    IMFSourceReader_GetNativeMediaType(s->film.reader, VIDEO, 0, &stored);
    UINT32 fps = 0, per = 0;
    if (!stored || !get_size(stored, &MF_MT_FRAME_RATE, &fps, &per) || per == 0 || fps / per < 30 || fps / per > 120) { fps = 30; per = 1; }
    double usual = (double)s->w * s->h * 1.6;  // as the recorder does
    UINT32 bits = (UINT32)(usual < 1500000 ? 1500000 : usual);
    bits = (UINT32)most(bits, least(number(stored, &MF_MT_AVG_BITRATE, 0), 80000000));
    HRESULT hr = MFCreateMediaType(&out);
    if (SUCCEEDED(hr)) hr = MFCreateMediaType(&in);
    IMFMediaType *both[2] = { out, in };
    for (int i = 0; i < 2 && SUCCEEDED(hr); i++) {
        IMFMediaType *t = both[i];
        IMFMediaType_SetGUID(t, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
        IMFMediaType_SetGUID(t, &MF_MT_SUBTYPE, i == 0 ? &MFVideoFormat_H264 : &MFVideoFormat_NV12);
        IMFMediaType_SetUINT32(t, &MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        IMFMediaType_SetUINT32(t, &MF_MT_YUV_MATRIX, number(now, &MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709));
        IMFMediaType_SetUINT32(t, &MF_MT_VIDEO_PRIMARIES, number(now, &MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709));
        IMFMediaType_SetUINT32(t, &MF_MT_TRANSFER_FUNCTION, number(now, &MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_sRGB));
        IMFMediaType_SetUINT32(t, &MF_MT_VIDEO_NOMINAL_RANGE, number(now, &MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235));
        set_size(t, &MF_MT_FRAME_RATE, fps, per);
        set_size(t, &MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        hr = set_size(t, &MF_MT_FRAME_SIZE, (UINT32)s->w, (UINT32)s->h);
    }
    if (SUCCEEDED(hr)) {
        IMFMediaType_SetUINT32(in, &MF_MT_DEFAULT_STRIDE, (UINT32)s->w);
        IMFMediaType_SetUINT32(out, &MF_MT_MPEG2_PROFILE, 100);  // High
        hr = IMFMediaType_SetUINT32(out, &MF_MT_AVG_BITRATE, bits);
    }
    if (SUCCEEDED(hr)) hr = IMFSinkWriter_AddStream(s->writer, out, &s->video);
    if (SUCCEEDED(hr)) hr = kliq_win_video_input(s->writer, s->video, in);
    if (out) IMFMediaType_Release(out);
    if (in) IMFMediaType_Release(in);
    if (now) IMFMediaType_Release(now);
    if (stored) IMFMediaType_Release(stored);
    return hr;
}

static HRESULT add_audio(Save *s) {
    IMFMediaType *out = NULL, *in = NULL;
    HRESULT hr = MFCreateMediaType(&out);
    if (SUCCEEDED(hr)) hr = MFCreateMediaType(&in);
    IMFMediaType *both[2] = { out, in };
    for (int i = 0; i < 2 && SUCCEEDED(hr); i++) {
        IMFMediaType *t = both[i];
        IMFMediaType_SetGUID(t, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
        IMFMediaType_SetGUID(t, &MF_MT_SUBTYPE, i == 0 ? &MFAudioFormat_AAC : &MFAudioFormat_PCM);
        IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_SAMPLES_PER_SECOND, s->rate);
        IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_NUM_CHANNELS, s->channels);
        hr = IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    }
    if (SUCCEEDED(hr)) {
        IMFMediaType_SetUINT32(in, &MF_MT_AUDIO_BLOCK_ALIGNMENT, s->channels * 2);
        IMFMediaType_SetUINT32(in, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, s->rate * s->channels * 2);
        hr = IMFMediaType_SetUINT32(out, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 20000);  // 160 kbit/s, like the recorder
    }
    if (SUCCEEDED(hr)) hr = IMFSinkWriter_AddStream(s->writer, out, &s->sound);
    if (SUCCEEDED(hr)) hr = IMFSinkWriter_SetInputMediaType(s->writer, s->sound, in, NULL);
    if (out) IMFMediaType_Release(out);
    if (in) IMFMediaType_Release(in);
    return hr;
}

static void writer_close(Save *s) {
    if (s->writer) IMFSinkWriter_Release(s->writer);
    if (s->file) {
        IMFByteStream_Close(s->file);  // whoever still holds it, the file is free now
        IMFByteStream_Release(s->file);
    }
    s->writer = NULL;
    s->file = NULL;
}

static HRESULT writer_try(Save *s, const wchar_t *path, bool hardware) {
    IMFAttributes *a = NULL;
    HRESULT hr = MFCreateFile(MF_ACCESSMODE_READWRITE, MF_OPENMODE_DELETE_IF_EXIST, MF_FILEFLAGS_NONE, path, &s->file);
    if (SUCCEEDED(hr)) hr = MFCreateAttributes(&a, 3);
    // An ordinary MP4, which more programs take than the recorder's pieces.
    if (SUCCEEDED(hr)) hr = IMFAttributes_SetGUID(a, &MF_TRANSCODE_CONTAINERTYPE, &MFTranscodeContainerType_MPEG4);
    if (SUCCEEDED(hr)) hr = IMFAttributes_SetUINT32(a, &MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, hardware);
    // The writer would hold up sound that is ahead of a picture that shows for long; see `pace`.
    if (SUCCEEDED(hr)) hr = IMFAttributes_SetUINT32(a, &MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
    if (SUCCEEDED(hr)) hr = MFCreateSinkWriterFromURL(NULL, s->file, a, &s->writer);
    if (a) IMFAttributes_Release(a);
    if (SUCCEEDED(hr)) hr = add_video(s);
    if (SUCCEEDED(hr) && s->film.sound) hr = add_audio(s);
    if (SUCCEEDED(hr)) hr = IMFSinkWriter_BeginWriting(s->writer);
    if (FAILED(hr)) writer_close(s);
    return hr;
}

// Waits while the encoder is too far behind, so that a long recording doesn't pile up in memory.
// When it doesn't move at all, it wants to see more pictures before it begins.
static void pace(Save *s) {
    uint64_t before = 0;
    for (int still = 0; !film_stopped(&s->film);) {
        MF_SINK_WRITER_STATISTICS is = { .cb = sizeof is };
        if (FAILED(IMFSinkWriter_GetStatistics(s->writer, s->video, &is)) || is.qwNumSamplesReceived <= is.qwNumSamplesEncoded + s->behind) return;
        still = is.qwNumSamplesEncoded == before ? still + 1 : 0;
        before = is.qwNumSamplesEncoded;
        if (still > 100) { s->behind *= 2; return; }
        Sleep(5);
    }
}

// A sample with room for `bytes`. The caller fills `to` and then calls sample_end.
static HRESULT sample_begin(DWORD bytes, IMFMediaBuffer **buf, BYTE **to) {
    *buf = NULL;
    HRESULT hr = MFCreateMemoryBuffer(bytes, buf);
    if (SUCCEEDED(hr)) hr = IMFMediaBuffer_Lock(*buf, to, NULL, NULL);
    if (FAILED(hr) && *buf) { IMFMediaBuffer_Release(*buf); *buf = NULL; }
    return hr;
}

static HRESULT sample_end(IMFMediaBuffer *buf, DWORD bytes, IMFSample **out) {
    *out = NULL;
    IMFMediaBuffer_Unlock(buf);
    HRESULT hr = IMFMediaBuffer_SetCurrentLength(buf, bytes);
    if (SUCCEEDED(hr)) hr = MFCreateSample(out);
    if (SUCCEEDED(hr)) hr = IMFSample_AddBuffer(*out, buf);
    if (FAILED(hr) && *out) { IMFSample_Release(*out); *out = NULL; }
    IMFMediaBuffer_Release(buf);
    return hr;
}

static HRESULT write_at(Save *s, DWORD stream, IMFSample *sample, int64_t t, int64_t length) {
    HRESULT hr = IMFSample_SetSampleTime(sample, t);
    if (SUCCEEDED(hr)) hr = IMFSample_SetSampleDuration(sample, length);
    if (SUCCEEDED(hr)) hr = IMFSinkWriter_WriteSample(s->writer, stream, sample);
    return hr;
}

// Writes the picture that waits, which shows until `end`.
static HRESULT write_held(Save *s, int64_t end) {
    if (!s->held) return S_OK;
    pace(s);
    HRESULT hr = write_at(s, s->video, s->held, s->held_t, most(end - s->held_t, 1));
    IMFSample_Release(s->held);
    s->held = NULL;
    return hr;
}

static HRESULT copy_picture(Save *s, const Picture *p, IMFSample **out) {
    Area a = p->shape.seen;
    a = (Area){ a.x / 2 * 2, a.y / 2 * 2, a.w / 2 * 2, a.h / 2 * 2 };
    if (a.w != s->w || a.h != s->h) return MF_E_INVALIDMEDIATYPE;  // one track has one size
    DWORD bytes = (DWORD)(a.w * a.h * 3 / 2);
    IMFMediaBuffer *buf = NULL;
    BYTE *to = NULL;
    Locked l;
    HRESULT hr = picture_lock(p, AS_NV12, &l);
    if (FAILED(hr)) return hr;
    hr = sample_begin(bytes, &buf, &to);
    if (SUCCEEDED(hr)) {
        pack_nv12(l.top, l.stride, p->shape.h, a, to);
        hr = sample_end(buf, bytes, out);
    }
    picture_unlock(&l);
    return hr;
}

static HRESULT keep_picture(Save *s, const Picture *p) {
    int64_t t = new_time(p->t, s->what.from_ms, !s->held, s->held_t);
    // On the way from the key frame to the part only the last picture counts.
    if (t == 0 && s->held) { IMFSample_Release(s->held); s->held = NULL; }
    HRESULT hr = write_held(s, t);
    if (SUCCEEDED(hr)) hr = copy_picture(s, p, &s->held);
    s->held_t = t;
    return hr;
}

// Goes on with the sound; without `pcm` it is silence.
static HRESULT write_sound(Save *s, const BYTE *pcm, int64_t frames) {
    HRESULT hr = S_OK;
    int64_t frame = s->channels * 2;
    while (SUCCEEDED(hr) && frames > 0) {
        if (film_stopped(&s->film)) return E_ABORT;
        int64_t n = least(frames, s->rate / 10), at = s->written - s->part.first;
        IMFMediaBuffer *buf = NULL;
        IMFSample *sample = NULL;
        BYTE *to = NULL;
        hr = sample_begin((DWORD)(n * frame), &buf, &to);
        if (FAILED(hr)) break;
        if (pcm) memcpy(to, pcm, (size_t)(n * frame));
        else memset(to, 0, (size_t)(n * frame));
        hr = sample_end(buf, (DWORD)(n * frame), &sample);
        int64_t t = at * SECOND / s->rate;
        if (SUCCEEDED(hr)) hr = write_at(s, s->sound, sample, t, (at + n) * SECOND / s->rate - t);
        if (sample) IMFSample_Release(sample);
        if (pcm) pcm += n * frame;
        frames -= n;
        s->written += n;
    }
    return hr;
}

// Writes what of this sound lies in the part, down to the sample.
static HRESULT keep_sound(Save *s, IMFSample *sample, int64_t t) {
    if (s->film.rate != s->rate || s->film.channels != s->channels) return MF_E_INVALIDMEDIATYPE;
    IMFMediaBuffer *buf = NULL;
    BYTE *data = NULL;
    DWORD bytes = 0;
    int64_t frame = s->channels * 2;
    HRESULT hr = IMFSample_ConvertToContiguousBuffer(sample, &buf);
    if (FAILED(hr)) return hr;
    hr = IMFMediaBuffer_Lock(buf, &data, NULL, &bytes);
    if (SUCCEEDED(hr)) {
        Cut cut = sound_cut(frame_at(t, s->rate), bytes / frame, s->part, s->written, s->rate);
        hr = write_sound(s, NULL, cut.silence);
        if (SUCCEEDED(hr)) hr = write_sound(s, data + cut.skip * frame, cut.frames);
        IMFMediaBuffer_Unlock(buf);
    }
    IMFMediaBuffer_Release(buf);
    return hr;
}

// Reads both streams side by side, whichever is behind, and writes what lies in the part.
static HRESULT save_mp4(Save *s, const wchar_t *path) {
    Film *f = &s->film;
    f->form = AS_NV12;
    f->sound = s->clip->info.sound != 0;
    f->lead = f->sound ? LEAD : 0;
    Picture p = { 0 };
    IMFSample *heard = NULL;
    int64_t heard_t = 0;
    uint64_t to = s->what.to_ms;
    // The first pieces are read before the writer opens, because only they settle the types.
    HRESULT hr = film_open(f);
    if (SUCCEEDED(hr)) hr = film_seek(f, s->what.from_ms, &p);
    if (hr == S_FALSE || (hr == S_OK && ms_of(p.t) >= to)) hr = MF_E_END_OF_STREAM;
    if (SUCCEEDED(hr) && f->sound) hr = read_next(f, AUDIO, &heard_t, &heard);
    if (SUCCEEDED(hr)) {
        s->w = p.shape.seen.w / 2 * 2;
        s->h = p.shape.seen.h / 2 * 2;
        s->rate = f->rate;
        s->channels = f->channels;
        s->part = sound_part(s->what.from_ms, to, s->rate);
        s->written = s->part.first;
        s->behind = (uint64_t)most(8, 128000000 / ((int64_t)s->w * s->h * 3 / 2 + 1));
        hr = writer_try(s, path, true);
        if (FAILED(hr)) hr = writer_try(s, path, false);
    }
    while (SUCCEEDED(hr) && (p.sample || heard)) {
        if (film_stopped(f)) { hr = E_ABORT; break; }
        serve(s->clip);
        if (heard && (!p.sample || heard_t <= p.t)) {
            hr = keep_sound(s, heard, heard_t);
            IMFSample_Release(heard);
            heard = NULL;
            if (SUCCEEDED(hr) && frame_at(heard_t, s->rate) < s->part.end) hr = read_next(f, AUDIO, &heard_t, &heard);
        } else {
            hr = keep_picture(s, &p);
            show_progress(s, ms_of(p.t));
            picture_drop(&p);
            if (SUCCEEDED(hr)) hr = read_picture(f, &p);
            if (hr == S_OK && ms_of(p.t) >= to) picture_drop(&p);
        }
    }
    if (SUCCEEDED(hr)) hr = write_held(s, (int64_t)(to - s->what.from_ms) * MS);
    if (SUCCEEDED(hr) && f->sound) hr = write_sound(s, NULL, s->part.end - s->written);
    if (SUCCEEDED(hr) && film_stopped(f)) hr = E_ABORT;
    if (SUCCEEDED(hr)) hr = IMFSinkWriter_Finalize(s->writer);
    else if (s->writer) IMFSinkWriter_Flush(s->writer, (DWORD)MF_SINK_WRITER_ALL_STREAMS);
    if (s->held) IMFSample_Release(s->held);
    s->held = NULL;
    if (heard) IMFSample_Release(heard);
    picture_drop(&p);
    writer_close(s);
    return hr;
}

static HRESULT fill_gif(Save *s, KliqGif *gif, uint8_t *rgba, int w, int h) {
    Film *f = &s->film;
    HRESULT hr = S_OK;
    int64_t last = -1;
    uint32_t step = gif_step(s->what.fps);
    for (uint64_t at = 0; SUCCEEDED(hr) && s->what.from_ms + at < s->what.to_ms; at += step) {
        serve(s->clip);
        hr = film_at(f, s->what.from_ms + at);
        if (FAILED(hr)) break;
        if (at == 0 || f->now.t != last) {
            last = f->now.t;
            hr = picture_rgba(&f->now, w, h, rgba);
            if (SUCCEEDED(hr) && !kliq_gif_add(gif, rgba, at)) hr = E_FAIL;
        }
        show_progress(s, s->what.from_ms + at);
    }
    return hr;
}

static HRESULT save_gif(Save *s, const wchar_t *path) {
    Film *f = &s->film;
    f->form = AS_RGB;
    HRESULT hr = film_open(f);
    if (SUCCEEDED(hr)) hr = film_at(f, s->what.from_ms);
    if (FAILED(hr)) return hr;
    if (ms_of(f->now.t) >= s->what.to_ms) return MF_E_END_OF_STREAM;
    int w, h;
    uint32_t side = s->what.max_side > 0 && s->what.max_side < 65535 ? s->what.max_side : 65535;
    fit(f->now.shape.seen.w, f->now.shape.seen.h, side, side, &w, &h);
    uint8_t *rgba = malloc((size_t)w * (size_t)h * 4);
    FILE *file = rgba ? _wfopen(path, L"wb") : NULL;
    if (!file) { free(rgba); return E_FAIL; }
    AcquireSRWLockExclusive(&g_gif);
    KliqGif *gif = kliq_gif_open(file, (uint32_t)w, (uint32_t)h);
    hr = gif ? fill_gif(s, gif, rgba, w, h) : E_FAIL;
    if (gif && !kliq_gif_close(gif, s->what.to_ms - s->what.from_ms) && SUCCEEDED(hr)) hr = E_FAIL;
    ReleaseSRWLockExclusive(&g_gif);
    if (fclose(file) != 0 && SUCCEEDED(hr)) hr = E_FAIL;
    free(rgba);
    return hr;
}

// A name next to the target. The app deletes such files when a crash left one; it knows them by
// this form, so a GIF has it too.
static wchar_t *part_path(const wchar_t *to) {
    static volatile LONG count;
    const wchar_t *cut = wcsrchr(to, L'\\');
    size_t folder = cut ? (size_t)(cut - to) + 1 : 0;
    enum { NAME = 64 };
    wchar_t *out = malloc((folder + NAME) * sizeof *out);
    if (!out) return NULL;
    memcpy(out, to, folder * sizeof *out);
    swprintf(out + folder, NAME, L".Kliq %lx-%lx-%lx.mp4.part", GetCurrentProcessId(), GetTickCount(), InterlockedIncrement(&count));
    return out;
}

static bool file_id(const wchar_t *path, BY_HANDLE_FILE_INFORMATION *id) {
    HANDLE f = CreateFileW(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (f == INVALID_HANDLE_VALUE) return false;
    bool ok = GetFileInformationByHandle(f, id);
    CloseHandle(f);
    return ok;
}

static bool same_file(const wchar_t *a, const wchar_t *b) {
    BY_HANDLE_FILE_INFORMATION x, y;
    return file_id(a, &x) && file_id(b, &y) && x.dwVolumeSerialNumber == y.dwVolumeSerialNumber && x.nFileIndexHigh == y.nFileIndexHigh && x.nFileIndexLow == y.nFileIndexLow;
}

// Virus scanners open new files for a moment, so both of these try for a while.
static bool put_in_place(const wchar_t *part, const wchar_t *to) {
    for (int i = 0; i < 50; i++) {
        if (MoveFileExW(part, to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
        DWORD why = GetLastError();
        if (why != ERROR_SHARING_VIOLATION && why != ERROR_ACCESS_DENIED) return false;
        Sleep(20);
    }
    return false;
}

static void remove_file(const wchar_t *path) {
    for (int i = 0; i < 100 && !DeleteFileW(path); i++) {
        DWORD why = GetLastError();
        if (why == ERROR_FILE_NOT_FOUND || why == ERROR_PATH_NOT_FOUND) return;
        Sleep(20);
    }
}

static void save(Clip *c, const KliqClipSave *what, const wchar_t *to) {
    Save s = { .clip = c, .what = *what, .film = { .clip = c, .saving = true } };
    wchar_t *part = same_file(c->path, to) ? NULL : part_path(to);  // the original never changes
    HRESULT hr = E_FAIL;
    SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED);
    if (part) hr = what->kind == KLIQ_CLIP_GIF ? save_gif(&s, part) : save_mp4(&s, part);
    film_close(&s.film);
    bool ok = SUCCEEDED(hr) && !film_stopped(&s.film) && put_in_place(part, to);
    if (part && !ok) remove_file(part);
    SetThreadExecutionState(ES_CONTINUOUS);
    free(part);
    uint32_t how = ok ? KLIQ_CLIP_SAVED : film_stopped(&s.film) ? KLIQ_CLIP_CANCELLED : KLIQ_CLIP_UNSAVED;
    if (ok) InterlockedExchange(&c->progress, 1000);
    AcquireSRWLockExclusive(&g_mu);
    c->saving = c->begun = false;
    if (c == g_clip) kliq_win_push(KLIQ_EVENT_CLIP, how, kliq_now_ns());
    ReleaseSRWLockExclusive(&g_mu);
}

// Playing

static const CLSID ENUMERATOR = { 0xBCDE0395, 0xE52F, 0x467C, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E } };
static const IID IID_ENUMERATOR = { 0xA95664D2, 0x9614, 0x4F35, { 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6 } };
static const IID IID_CLIENT = { 0x1CB9AD4C, 0xDBFA, 0x4C32, { 0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2 } };
static const IID IID_RENDER = { 0xF294ACFC, 0x3146, 0x4483, { 0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2 } };
static const IID IID_CLOCK = { 0xCD63314F, 0x3FBA, 0x4A1B, { 0x81, 0x2C, 0xEF, 0x96, 0x35, 0x87, 0x28, 0xE7 } };

typedef struct Play {
    Clip *clip;
    LONG turn;
    uint64_t from, to;
    uint32_t max_w, max_h;
} Play;

// The sound of the part on its way to the speakers.
typedef struct Voice {
    Film film;
    IAudioClient *client;
    IAudioRenderClient *out;
    IAudioClock *clock;
    UINT64 pace;  // what the clock counts in a second
    UINT32 room;
    Part part;
    int64_t written;
    UINT32 rate, channels;
    IMFMediaBuffer *buf;  // locked while it is there
    const BYTE *pcm;      // the next of `left` frames in it, which come after `silence`
    int64_t silence, left;
    bool ended;
} Voice;

static int64_t host_time(void) { return (int64_t)(kliq_now_ns() / 100); }

static void voice_drop(Voice *v) {
    if (!v->buf) return;
    IMFMediaBuffer_Unlock(v->buf);
    IMFMediaBuffer_Release(v->buf);
    v->buf = NULL;
}

static void voice_close(Voice *v) {
    if (v->client) IAudioClient_Stop(v->client);
    voice_drop(v);
    if (v->clock) IAudioClock_Release(v->clock);
    if (v->out) IAudioRenderClient_Release(v->out);
    if (v->client) IAudioClient_Release(v->client);
    film_close(&v->film);
    *v = (Voice){ 0 };
}

static HRESULT voice_device(Voice *v) {
    IMMDeviceEnumerator *all = NULL;
    IMMDevice *device = NULL;
    HRESULT hr = CoCreateInstance(&ENUMERATOR, NULL, CLSCTX_ALL, &IID_ENUMERATOR, (void **)&all);
    if (SUCCEEDED(hr)) hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(all, eRender, eMultimedia, &device);
    if (SUCCEEDED(hr)) hr = IMMDevice_Activate(device, &IID_CLIENT, CLSCTX_ALL, NULL, (void **)&v->client);
    WORD frame = (WORD)(v->channels * 2);
    WAVEFORMATEX f = { .wFormatTag = WAVE_FORMAT_PCM, .nChannels = (WORD)v->channels, .nSamplesPerSec = v->rate, .nAvgBytesPerSec = v->rate * frame, .nBlockAlign = frame, .wBitsPerSample = 16 };
    // Windows changes the sound to what the speakers take.
    if (SUCCEEDED(hr)) hr = IAudioClient_Initialize(v->client, AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY, SECOND / 4, 0, &f, NULL);
    if (SUCCEEDED(hr)) hr = IAudioClient_GetBufferSize(v->client, &v->room);
    if (SUCCEEDED(hr)) hr = IAudioClient_GetService(v->client, &IID_RENDER, (void **)&v->out);
    if (SUCCEEDED(hr)) hr = IAudioClient_GetService(v->client, &IID_CLOCK, (void **)&v->clock);
    if (SUCCEEDED(hr)) hr = IAudioClock_GetFrequency(v->clock, &v->pace);
    if (SUCCEEDED(hr) && v->pace == 0) hr = E_FAIL;
    if (device) IMMDevice_Release(device);
    if (all) IMMDeviceEnumerator_Release(all);
    return hr;
}

static HRESULT voice_next(Voice *v) {
    voice_drop(v);
    IMFSample *sample = NULL;
    int64_t t = 0;
    HRESULT hr = read_next(&v->film, AUDIO, &t, &sample);
    if (hr == E_ABORT) return hr;
    // Where the sound ends or is damaged, it is silent.
    v->ended = hr != S_OK || v->film.rate != v->rate || v->film.channels != v->channels || frame_at(t, v->rate) >= v->part.end;
    if (hr == S_OK && !v->ended) hr = IMFSample_ConvertToContiguousBuffer(sample, &v->buf);
    if (sample) IMFSample_Release(sample);
    if (v->ended) return S_OK;
    BYTE *data = NULL;
    DWORD bytes = 0;
    if (SUCCEEDED(hr) && FAILED(hr = IMFMediaBuffer_Lock(v->buf, &data, NULL, &bytes))) { IMFMediaBuffer_Release(v->buf); v->buf = NULL; }
    if (FAILED(hr)) return hr;
    int64_t frame = v->channels * 2;
    Cut cut = sound_cut(frame_at(t, v->rate), bytes / frame, v->part, v->written, v->rate);
    v->silence = cut.silence;
    v->left = cut.frames;
    v->pcm = data + cut.skip * frame;
    return S_OK;
}

// Keeps the speakers' buffer full, up to the end of the part.
static HRESULT voice_fill(Voice *v) {
    UINT32 waiting = 0;
    HRESULT hr = IAudioClient_GetCurrentPadding(v->client, &waiting);
    int64_t room = (int64_t)v->room - waiting, frame = v->channels * 2;
    while (SUCCEEDED(hr) && room > 0 && v->written < v->part.end) {
        if (v->silence == 0 && v->left == 0) {
            if (v->ended) v->silence = v->part.end - v->written;
            else { hr = voice_next(v); continue; }
        }
        bool quiet = v->silence > 0;
        int64_t n = least(room, quiet ? v->silence : v->left);
        BYTE *to = NULL;
        hr = IAudioRenderClient_GetBuffer(v->out, (UINT32)n, &to);
        if (FAILED(hr)) break;
        if (!quiet) memcpy(to, v->pcm, (size_t)(n * frame));
        hr = IAudioRenderClient_ReleaseBuffer(v->out, (UINT32)n, quiet ? AUDCLNT_BUFFERFLAGS_SILENT : 0);
        if (quiet) v->silence -= n;
        else { v->left -= n; v->pcm += n * frame; }
        v->written += n;
        room -= n;
    }
    return hr;
}

static HRESULT voice_open(Voice *v, const Play *p) {
    v->film = (Film){ .clip = p->clip, .turn = p->turn, .form = AS_STORED, .sound = true, .blind = true };
    HRESULT hr = film_open(&v->film);
    PROPVARIANT place;
    memset(&place, 0, sizeof place);
    place.vt = VT_I8;
    place.hVal.QuadPart = most((int64_t)p->from * MS - LEAD, 0);
    if (SUCCEEDED(hr) && place.hVal.QuadPart > 0) hr = IMFSourceReader_SetCurrentPosition(v->film.reader, &IN_100_NS, &place);
    v->rate = v->film.rate;
    v->channels = v->film.channels;
    if (SUCCEEDED(hr)) hr = voice_device(v);
    if (SUCCEEDED(hr)) {
        v->part = sound_part(p->from, p->to, v->rate);
        v->written = v->part.first;
        hr = voice_fill(v);
    }
    if (SUCCEEDED(hr)) hr = IAudioClient_Start(v->client);
    return hr;
}

// How much of the part has been heard.
static HRESULT voice_heard(const Voice *v, int64_t *t) {
    UINT64 at = 0;
    HRESULT hr = IAudioClock_GetPosition(v->clock, &at, NULL);
    *t = (int64_t)(at / v->pace * SECOND + at % v->pace * SECOND / v->pace);
    return hr;
}

// Takes back a picture of playing that nobody has looked at. The caller holds the lock.
static bool take_back(Clip *c) {
    Ready *before = NULL;
    for (Ready *r = c->first; r; before = r, r = r->next) {
        if (!r->played) continue;
        if (before) before->next = r->next;
        else c->first = r->next;
        if (c->last == r) c->last = before;
        c->ready--;
        free(r);
        return true;
    }
    return false;
}

// Puts a copy of the picture out, with the moment it shows.
static void hand(const Play *p, const uint8_t *rgba, int w, int h, uint64_t ms) {
    size_t bytes = (size_t)w * (size_t)h * 4;
    Ready *r = malloc(sizeof *r + bytes);
    if (!r) return;
    r->next = NULL;
    r->played = true;
    r->is = (KliqClipPicture){ .ms = ms, .w = (uint32_t)w, .h = (uint32_t)h };
    memcpy(r->rgba, rgba, bytes);
    Clip *c = p->clip;
    AcquireSRWLockExclusive(&g_mu);
    if (c == g_clip && c->playing == p->turn) {
        // The event of the one it replaces is still waiting.
        bool told = take_back(c);
        append(c, r);
        if (!told) kliq_win_push(KLIQ_EVENT_CLIP, KLIQ_CLIP_PICTURE, kliq_now_ns());
        r = NULL;
    }
    ReleaseSRWLockExclusive(&g_mu);
    free(r);
}

// The sound keeps the time, and the computer's clock does when there is none or it stops, as when
// the headphones are unplugged.
static void play(const Play *p, Film *f, Voice *v, HANDLE timer) {
    int64_t length = (int64_t)(p->to - p->from) * MS;
    HRESULT hr = film_open(f);
    if (SUCCEEDED(hr)) hr = film_at(f, p->from);
    if (FAILED(hr)) return;
    int w, h;
    fit(f->now.shape.seen.w, f->now.shape.seen.h, p->max_w, p->max_h, &w, &h);
    uint8_t *rgba = malloc((size_t)w * (size_t)h * 4);
    if (!rgba) return;
    bool loud = p->clip->info.sound != 0 && SUCCEEDED(voice_open(v, p));
    int64_t begun = host_time(), base = 0, heard = 0, moved = begun, handed = 0, shown = -1;
    while (!film_stopped(f)) {
        int64_t host = host_time(), at = base + host - begun;
        if (loud) {
            hr = voice_heard(v, &at);
            if (at != heard) { heard = at; moved = host; }
            if (SUCCEEDED(hr)) hr = voice_fill(v);
            if (FAILED(hr) || host - moved > SECOND / 2) {
                loud = false;
                at = base = heard;
                begun = host;
            }
        }
        // The last frames are a little less than the part, whose ends are whole milliseconds.
        if (at >= length - 2 * MS) break;
        uint64_t ms = p->from + (uint64_t)(at / MS);
        if (FAILED(film_at(f, ms))) break;
        bool fresh = f->now.t != shown;
        // A still screen may be one picture a second. It goes out again to move the line.
        if (fresh || host - handed >= SECOND / 30) {
            if (fresh && FAILED(picture_rgba(&f->now, w, h, rgba))) break;
            shown = f->now.t;
            handed = host;
            hand(p, rgba, w, h, ms);
        }
        LARGE_INTEGER due = { .QuadPart = -4 * MS };
        SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE);
        WaitForSingleObject(timer, 20);
    }
    free(rgba);
}

static DWORD WINAPI play_thread(LPVOID ctx) {
    Play p = *(Play *)ctx;
    free(ctx);
    Clip *c = p.clip;
    bool com = SUCCEEDED(CoInitializeEx(NULL, COINIT_MULTITHREADED));
    bool mf = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
    Film f = { .clip = c, .turn = p.turn, .form = AS_RGB };
    Voice v = { 0 };
    HANDLE timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerExW(NULL, NULL, 0, TIMER_ALL_ACCESS);
    if (mf && timer) play(&p, &f, &v, timer);
    voice_close(&v);
    film_close(&f);
    if (timer) CloseHandle(timer);
    if (mf) MFShutdown();
    if (com) CoUninitialize();
    AcquireSRWLockExclusive(&g_mu);
    if (c == g_clip && c->playing == p.turn) kliq_win_push(KLIQ_EVENT_CLIP, KLIQ_CLIP_PLAYED, kliq_now_ns());
    c->players--;
    WakeAllConditionVariable(&g_left);
    ReleaseSRWLockExclusive(&g_mu);
    return 0;
}

// The worker

// Recordings that ended with a crash may not say how long they are; then every picture is counted.
static int64_t measure(Clip *c) {
    Film f = { .clip = c, .form = AS_STORED };
    int64_t end = 0;
    HRESULT hr = film_open(&f);
    while (hr == S_OK) {
        IMFSample *sample = NULL;
        int64_t t = 0;
        LONGLONG length = 0;
        hr = read_next(&f, VIDEO, &t, &sample);
        if (hr != S_OK) break;
        if (FAILED(IMFSample_GetSampleDuration(sample, &length)) || length <= 0) length = SECOND / 30;
        end = most(end, t + length);
        IMFSample_Release(sample);
    }
    film_close(&f);
    return end;
}

// Finds out what the window needs to know, and that the first picture can really be shown.
static bool look(Clip *c) {
    Film *f = &c->view;
    HRESULT hr = film_open(f);
    if (SUCCEEDED(hr)) hr = film_at(f, 0);
    if (FAILED(hr)) return false;
    PROPVARIANT v;
    memset(&v, 0, sizeof v);
    int64_t length = 0;
    if (SUCCEEDED(IMFSourceReader_GetPresentationAttribute(f->reader, (DWORD)MF_SOURCE_READER_MEDIASOURCE, &MF_PD_DURATION, &v)) && v.vt == VT_UI8) length = (int64_t)v.uhVal.QuadPart;
    PropVariantClear(&v);
    if (length <= 0) length = measure(c);
    if (length <= 0) return false;
    IMFMediaType *sound = NULL;
    bool has_sound = SUCCEEDED(IMFSourceReader_GetNativeMediaType(f->reader, AUDIO, 0, &sound));
    if (sound) IMFMediaType_Release(sound);
    Area a = f->now.shape.seen;
    AcquireSRWLockExclusive(&g_mu);
    c->info = (KliqClip){ .ms = (uint64_t)most((int64_t)ms_of(length), 1), .w = (uint32_t)a.w, .h = (uint32_t)a.h, .sound = has_sound };
    c->open = true;
    ReleaseSRWLockExclusive(&g_mu);
    return true;
}

static void work(Clip *c) {
    while (!is_set(&c->gone)) {
        AcquireSRWLockExclusive(&g_mu);
        while (!is_set(&c->gone) && !has_ask(c) && !(c->saving && !c->begun)) SleepConditionVariableSRW(&c->work, &g_mu, INFINITE, 0);
        bool begin = c->saving && !c->begun;
        if (begin) c->begun = true;
        ReleaseSRWLockExclusive(&g_mu);
        if (is_set(&c->gone)) return;
        // Nobody writes these two before the save has ended.
        if (begin) save(c, &c->what, c->to);
        else serve(c);
    }
}

static DWORD WINAPI clip_thread(LPVOID ctx) {
    Clip *c = ctx;
    bool com = SUCCEEDED(CoInitializeEx(NULL, COINIT_MULTITHREADED));
    bool mf = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
    c->view = (Film){ .clip = c, .form = AS_RGB };
    bool ok = mf && look(c);
    AcquireSRWLockExclusive(&g_mu);
    if (c == g_clip) kliq_win_push(KLIQ_EVENT_CLIP, ok ? KLIQ_CLIP_OPENED : KLIQ_CLIP_BROKEN, kliq_now_ns());
    ReleaseSRWLockExclusive(&g_mu);
    if (!ok) film_close(&c->view);  // the user may want to delete the file
    work(c);
    film_close(&c->view);
    if (mf) MFShutdown();
    if (com) CoUninitialize();
    // With the lock the UI thread is certainly done with it.
    AcquireSRWLockExclusive(&g_mu);
    while (c->players > 0) SleepConditionVariableSRW(&g_left, &g_mu, INFINITE, 0);
    for (Ready *r = c->first, *next; r; r = next) { next = r->next; free(r); }
    free(c->path);
    free(c->to);
    free(c);
    g_workers--;
    WakeAllConditionVariable(&g_left);
    ReleaseSRWLockExclusive(&g_mu);
    return 0;
}

// Calls from the UI thread

uint32_t kliq_clip_can(void) { return KLIQ_CAN_TRIM | KLIQ_CAN_GIF | KLIQ_CAN_PLAY; }

// Takes waiting events about recordings away: those with this number, or all.
static void forget(uint32_t id) {
    KliqEvent others[64];
    int n = 0;
    while (n < 64 && kliq_next_event(&others[n])) if (others[n].kind != KLIQ_EVENT_CLIP || (id && others[n].id != id)) n++;
    for (int i = 0; i < n; i++) kliq_win_push(others[i].kind, others[i].id, others[i].t_ns);
}

// Lets go of the open recording. Its worker ends by itself, and none of its events is left waiting.
static void leave(void) {
    AcquireSRWLockExclusive(&g_mu);
    Clip *c = g_clip;
    g_clip = NULL;
    if (c) {
        InterlockedExchange(&c->gone, 1);
        WakeAllConditionVariable(&c->work);
    }
    ReleaseSRWLockExclusive(&g_mu);
    if (c) forget(0);
}

void kliq_clip_open(const uint8_t *path, size_t len) {
    leave();
    Clip *c = calloc(1, sizeof *c);
    HANDLE thread = NULL;
    if (c) {
        c->path = kliq_win_wide_path(path, len);
        InitializeConditionVariable(&c->work);
        AcquireSRWLockExclusive(&g_mu);
        g_clip = c;
        g_workers++;
        ReleaseSRWLockExclusive(&g_mu);
        thread = CreateThread(NULL, 0, clip_thread, c, 0, NULL);
    }
    if (thread) { CloseHandle(thread); return; }
    if (c) {
        AcquireSRWLockExclusive(&g_mu);
        g_clip = NULL;
        g_workers--;
        ReleaseSRWLockExclusive(&g_mu);
        free(c->path);
        free(c);
    }
    kliq_win_push(KLIQ_EVENT_CLIP, KLIQ_CLIP_BROKEN, kliq_now_ns());
}

uint32_t kliq_clip_info(KliqClip *out) {
    AcquireSRWLockShared(&g_mu);
    bool open = g_clip && g_clip->open && out;
    if (open) *out = g_clip->info;
    ReleaseSRWLockShared(&g_mu);
    return open;
}

void kliq_clip_want(uint32_t slot, uint64_t ms, uint32_t max_w, uint32_t max_h) {
    if (max_w == 0 || max_h == 0) return;
    AcquireSRWLockExclusive(&g_mu);
    Clip *c = g_clip;
    if (c) {
        int at = 0;
        while (at < c->asked && c->asks[at].slot != slot) at++;
        // The large picture always finds room.
        if (at == ASKS && slot == 0) at = ASKS - 1;
        if (at < ASKS) {
            c->asks[at] = (Ask){ .slot = slot, .max_w = max_w, .max_h = max_h, .ms = ms };
            if (at == c->asked) c->asked++;
            WakeAllConditionVariable(&c->work);
        }
    }
    ReleaseSRWLockExclusive(&g_mu);
}

uint32_t kliq_clip_picture_info(KliqClipPicture *out) {
    AcquireSRWLockShared(&g_mu);
    bool any = g_clip && g_clip->first && out;
    if (any) *out = g_clip->first->is;
    ReleaseSRWLockShared(&g_mu);
    return any;
}

size_t kliq_clip_picture(uint8_t *out, size_t cap) {
    AcquireSRWLockExclusive(&g_mu);
    Clip *c = g_clip;
    Ready *r = c ? c->first : NULL;
    size_t bytes = r ? (size_t)r->is.w * r->is.h * 4 : 0;
    if (r && out && cap >= bytes) {
        c->first = r->next;
        if (!c->first) c->last = NULL;
        c->ready--;
        WakeAllConditionVariable(&c->work);
    } else {
        r = NULL;
    }
    ReleaseSRWLockExclusive(&g_mu);
    if (r) memcpy(out, r->rgba, bytes);
    free(r);
    return bytes;
}

uint32_t kliq_clip_play(uint64_t from_ms, uint64_t to_ms, uint32_t max_w, uint32_t max_h) {
    static LONG turns;
    kliq_clip_pause();
    Play *p = max_w > 0 && max_h > 0 ? calloc(1, sizeof *p) : NULL;
    if (!p) return 0;
    AcquireSRWLockExclusive(&g_mu);
    Clip *c = g_clip;
    bool ok = c && c->open && from_ms < to_ms && from_ms < c->info.ms;
    if (ok) {
        *p = (Play){ .clip = c, .turn = ++turns, .from = from_ms, .to = (uint64_t)least((int64_t)to_ms, (int64_t)c->info.ms), .max_w = max_w, .max_h = max_h };
        HANDLE thread = CreateThread(NULL, 0, play_thread, p, CREATE_SUSPENDED, NULL);
        ok = thread != NULL;
        if (ok) {
            c->players++;
            InterlockedExchange(&c->playing, p->turn);
            ResumeThread(thread);
            CloseHandle(thread);
        }
    }
    ReleaseSRWLockExclusive(&g_mu);
    if (!ok) free(p);
    return ok;
}

// The thread stops the sound as soon as it sees this, and ends.
void kliq_clip_pause(void) {
    AcquireSRWLockExclusive(&g_mu);
    if (g_clip) {
        InterlockedExchange(&g_clip->playing, 0);
        take_back(g_clip);
    }
    ReleaseSRWLockExclusive(&g_mu);
    forget(KLIQ_CLIP_PLAYED);
}

uint32_t kliq_clip_save(const KliqClipSave *what, const uint8_t *path, size_t len) {
    wchar_t *to = what && what->kind <= KLIQ_CLIP_GIF && len > 0 ? kliq_win_wide_path(path, len) : NULL;
    if (!to) return 0;
    AcquireSRWLockExclusive(&g_mu);
    Clip *c = g_clip;
    bool ok = c && c->open && !c->saving;
    if (ok) {
        c->what = *what;
        if (c->what.to_ms > c->info.ms) c->what.to_ms = c->info.ms;
        ok = c->what.from_ms < c->what.to_ms;
    }
    if (ok) {
        free(c->to);
        c->to = to;
        c->saving = true;
        InterlockedExchange(&c->cancel, 0);
        InterlockedExchange(&c->progress, 0);
        WakeAllConditionVariable(&c->work);
    }
    ReleaseSRWLockExclusive(&g_mu);
    if (!ok) free(to);
    return ok;
}

uint32_t kliq_clip_progress(void) {
    AcquireSRWLockShared(&g_mu);
    uint32_t p = g_clip ? (uint32_t)InterlockedCompareExchange(&g_clip->progress, 0, 0) : 0;
    ReleaseSRWLockShared(&g_mu);
    return p;
}

void kliq_clip_cancel(void) {
    AcquireSRWLockShared(&g_mu);
    if (g_clip && g_clip->saving) InterlockedExchange(&g_clip->cancel, 1);
    ReleaseSRWLockShared(&g_mu);
}

// Also waits for recordings that were open before. The workers never need the UI thread, and the
// limit is only there for a decoder that hangs.
void kliq_clip_close(void) {
    leave();
    ULONGLONG end = GetTickCount64() + 15000;
    AcquireSRWLockExclusive(&g_mu);
    for (ULONGLONG t = GetTickCount64(); g_workers > 0 && t < end; t = GetTickCount64()) SleepConditionVariableSRW(&g_left, &g_mu, (DWORD)(end - t), 0);
    ReleaseSRWLockExclusive(&g_mu);
}

#else

static int g_failed;
#define CHECK(x) do { if (!(x)) { printf("FAIL %d: %s\n", __LINE__, #x); g_failed++; } } while (0)

static void a_part_begins_with_the_picture_the_window_showed(void) {
    enum { N = 300 };
    // Recordings of 30 pictures a second, whose times are not whole milliseconds.
    for (uint64_t from = 0; from < 200; from++) {
        for (uint64_t to = from + 1; to < from + 150; to++) {
            int64_t shown = -1, first = -1, before = 0;
            for (int i = 0; i < N; i++) if (ms_of(i * SECOND / 30) <= from) shown = i;
            bool held = false;
            for (int i = 0; i < N && ms_of(i * SECOND / 30) < to; i++) {
                int64_t t = new_time(i * SECOND / 30, from, !held, before);
                if (t == 0) first = i;
                else if (t <= before || t >= (int64_t)(to - from) * MS) { CHECK(!"times go up and end inside the part"); return; }
                before = t;
                held = true;
            }
            if (first != shown) { CHECK(!"the part begins with what was shown"); return; }
        }
    }
    CHECK(ms_of(-5) == 0 && ms_of(333333) == 33 && ms_of(666667) == 67);
    // Without a picture at the start, the first one moves there.
    CHECK(new_time(9 * SECOND, 1000, true, 0) == 0);
    CHECK(new_time(2 * SECOND, 1000, false, 2 * SECOND) == 2 * SECOND + 1);
}

static void gif_steps_are_even_and_never_too_quick(void) {
    CHECK(gif_step(10) == 100 && gif_step(15) == 70 && gif_step(20) == 50 && gif_step(25) == 40 && gif_step(30) == 40);
    CHECK(gif_step(50) == 20 && gif_step(60) == 20 && gif_step(1) == 1000 && gif_step(0) == 100);
    for (uint32_t f = 1; f < 500; f++) CHECK(gif_step(f) % 10 == 0 && gif_step(f) * f >= 1000);
    CHECK(share(0, 100) == 0 && share(50, 100) == 500 && share(200, 100) == 1000 && share(0, 0) == 1000);
}

// Sends made-up packets through the cut and looks at every single frame that comes out.
static void sound_is_cut_to_the_sample(int64_t rate, uint64_t from, uint64_t to, int64_t begin, int packet, int64_t jitter, int hole) {
    Part part = sound_part(from, to, rate);
    int64_t written = part.first, wrong = 0, outside = 0;
    for (int i = 0; i < 400; i++) {
        if (hole > 0 && i % hole == hole - 1) continue;
        int64_t real = begin + (int64_t)i * packet;
        int64_t t = real * SECOND / rate + (i % 2 ? jitter : -jitter);
        Cut c = sound_cut(frame_at(t, rate), packet, part, written, rate);
        if (c.silence < 0 || c.frames < 0 || c.skip < 0 || c.skip + c.frames > packet) wrong++;
        written += c.silence;
        for (int64_t k = 0; k < c.frames; k++, written++) {
            int64_t source = real + c.skip + k;
            int64_t off = llabs(source - written);
            if (off > rate / 500 + jitter * rate / SECOND + 1 || (jitter == 0 && off != 0)) wrong++;
            if (jitter == 0 && (source * 1000 < (int64_t)from * rate || source * 1000 >= (int64_t)to * rate)) outside++;
        }
    }
    CHECK(wrong == 0 && outside == 0 && written <= part.end);
}

static void sound(void) {
    for (int64_t rate = 44100; rate <= 48000; rate += 3900) {
        for (int packet = 480; packet <= 2048; packet += 392) {
            sound_is_cut_to_the_sample(rate, 1000, 3000, 0, packet, 0, 0);
            sound_is_cut_to_the_sample(rate, 1001, 1002, 0, packet, 0, 0);
            sound_is_cut_to_the_sample(rate, 0, 100000, 0, packet, 0, 7);
            sound_is_cut_to_the_sample(rate, 777, 2345, 30000, packet, 0, 5);
            sound_is_cut_to_the_sample(rate, 777, 2345, 0, packet, 300, 0);
        }
    }
    CHECK(frame_at(10 * 3600 * SECOND, 48000) == 10ll * 3600 * 48000 && frame_at(-SECOND, 48000) == -48000);
    Part part = { 1000, 2000 };
    Cut c = sound_cut(0, 1000, part, 1000, 48000);
    CHECK(c.frames == 0);  // ends where the part begins
    c = sound_cut(2000, 1000, part, 1500, 48000);
    CHECK(c.frames == 0 && c.silence == 0);
    c = sound_cut(500, 5000, part, 1000, 48000);
    CHECK(c.skip == 500 && c.frames == 1000);
    c = sound_cut(1200, 1000, part, 1500, 48000);
    CHECK(c.silence == 0 && c.skip == 300 && c.frames == 500);  // heard twice
    c = sound_cut(1500, 100, part, 1000, 48000);
    CHECK(c.silence == 500 && c.skip == 0 && c.frames == 100);
}

static void the_visible_area(void) {
    Area none = { 0 }, a = visible(1920, 1088, (Area){ 0, 0, 1920, 1080 }, 0, 0);
    CHECK(a.w == 1920 && a.h == 1080);
    a = visible(1920, 1088, none, 1920, 1080);
    CHECK(a.h == 1080);
    a = visible(1920, 1088, (Area){ 10, 0, 1920, 1080 }, 0, 0);  // sticks out
    CHECK(a.x == 0 && a.w == 1920 && a.h == 1088);
    a = visible(640, 480, none, 320, 240);  // another picture altogether
    CHECK(a.w == 640 && a.h == 480);
    int w, h;
    fit(1920, 1080, 480, 480, &w, &h);
    CHECK(w == 480 && h == 270);
    fit(1920, 1080, 4000, 4000, &w, &h);
    CHECK(w == 1920 && h == 1080);
    fit(4000, 2, 100, 100, &w, &h);
    CHECK(w == 100 && h == 1);
    fit(1, 1, 1, 1, &w, &h);
    CHECK(w == 1 && h == 1);
}

// Compares with the plain definition of an average over an area. The buffer is exactly as large as
// the picture needs, so that a step outside is caught.
static void pictures_shrink_by_averaging(int sw, int sh, int dw, int dh, bool up, int pad) {
    ptrdiff_t row = sw * 4 + pad;
    uint8_t *bgra = malloc((size_t)row * (size_t)sh - (size_t)pad), *out = malloc((size_t)dw * (size_t)dh * 4), map[256];
    for (int i = 0; i < 256; i++) map[i] = (uint8_t)i;
    for (int y = 0; y < sh; y++) for (int i = 0; i < sw * 4; i++) bgra[y * row + i] = (uint8_t)(rand() >> 7);
    const uint8_t *top = up ? bgra + row * (sh - 1) : bgra;
    ptrdiff_t stride = up ? -row : row;
    CHECK(shrink(top, stride, sw, sh, out, dw, dh, map));
    int worst = 0;
    for (int y = 0; y < dh; y++) for (int x = 0; x < dw; x++) for (int c = 0; c < 4; c++) {
        double x0 = (double)x * sw / dw, x1 = (double)(x + 1) * sw / dw, y0 = (double)y * sh / dh, y1 = (double)(y + 1) * sh / dh, sum = 0;
        for (int v = (int)y0; v < sh && v < y1; v++) for (int u = (int)x0; u < sw && u < x1; u++) {
            double wx = (u + 1 < x1 ? u + 1 : x1) - (u > x0 ? u : x0), wy = (v + 1 < y1 ? v + 1 : y1) - (v > y0 ? v : y0);
            sum += wx * wy * (c == 3 ? 255 : top[stride * v + u * 4 + 2 - c]);
        }
        int off = abs(out[(y * dw + x) * 4 + c] - (int)(sum / ((x1 - x0) * (y1 - y0)) + 0.5));
        if (off > worst) worst = off;
    }
    CHECK(worst <= (dw == sw && dh == sh ? 0 : 1));
    free(bgra);
    free(out);
}

static void pictures(void) {
    int sizes[][4] = { { 64, 48, 64, 48 }, { 64, 48, 32, 24 }, { 101, 67, 40, 27 }, { 50, 50, 49, 50 }, { 50, 50, 50, 1 }, { 7, 90, 1, 13 }, { 1, 1, 1, 1 } };
    for (size_t i = 0; i < sizeof sizes / sizeof *sizes; i++)
        for (int k = 0; k < 4; k++) pictures_shrink_by_averaging(sizes[i][0], sizes[i][1], sizes[i][2], sizes[i][3], k & 1, k & 2 ? 28 : 0);
    // A white picture of the largest size stays white: the sums don't run over.
    enum { W = 16384, H = 64 };
    uint8_t *white = malloc(W * 4), map[256], out[16];
    memset(white, 255, W * 4);
    full_range(map);
    CHECK(map[0] == 0 && map[16] == 0 && map[126] == 128 && map[235] == 255 && map[255] == 255);
    CHECK(shrink(white, 0, W, H, out, 2, 1, map) && out[0] == 255 && out[5] == 255 && out[7] == 255);
    free(white);
}

static void video_pictures_are_packed(void) {
    enum { STRIDE = 40, ROWS = 24 };
    uint8_t *in = malloc(STRIDE * ROWS * 3 / 2), out[32 * 18 * 3 / 2];
    for (int y = 0; y < ROWS * 3 / 2; y++) for (int x = 0; x < STRIDE; x++) in[y * STRIDE + x] = (uint8_t)(y * 7 + x * 3);
    Area a = { 2, 4, 32, 18 };
    pack_nv12(in, STRIDE, ROWS, a, out);
    int wrong = 0;
    for (int y = 0; y < 18; y++) for (int x = 0; x < 32; x++) wrong += out[y * 32 + x] != in[(y + 4) * STRIDE + x + 2];
    for (int y = 0; y < 9; y++) for (int x = 0; x < 32; x++) wrong += out[(18 + y) * 32 + x] != in[(ROWS + 2 + y) * STRIDE + x + 2];
    CHECK(wrong == 0);
    free(in);
}

int main(void) {
    a_part_begins_with_the_picture_the_window_showed();
    gif_steps_are_even_and_never_too_quick();
    sound();
    the_visible_area();
    pictures();
    video_pictures_are_packed();
    printf(g_failed ? "%d failed\n" : "all passed\n", g_failed);
    return g_failed != 0;
}
#endif
