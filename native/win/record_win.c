// Screen recording on Windows: GDI copies the screen thirty times a second, Media Foundation makes
// the H.264 and AAC, and WASAPI delivers what the computer plays and what the microphone hears.
//
// The MP4 is written in fragments, each with its own index, so a recording survives when the
// program dies. One thread does everything from the first frame to the finished file.
#include "kliq_win.h"
#include "encode_win.h"
#include "mix.h"
#include <audioclient.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <mmsystem.h>
#include <shellapi.h>
#include <stdlib.h>
#include <string.h>

#define min(a, b) ((a) < (b) ? (a) : (b))
#define max(a, b) ((a) > (b) ? (a) : (b))
#define FPS 30
#define SECOND 10000000ll  // Media Foundation counts in 100 ns
#define MAX_W 4096.0
#define MAX_H 2304.0
#define MIN_SIDE 64  // the encoder refuses less

static const CLSID ENUMERATOR = { 0xBCDE0395, 0xE52F, 0x467C, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E } };
static const IID IID_ENUMERATOR = { 0xA95664D2, 0x9614, 0x4F35, { 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6 } };
static const IID IID_CLIENT = { 0x1CB9AD4C, 0xDBFA, 0x4C32, { 0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2 } };
static const IID IID_CAPTURE = { 0xC8ADBD64, 0xE71E, 0x48A0, { 0xA4, 0xDE, 0x18, 0x5C, 0x39, 0x5C, 0xD3, 0x17 } };

// A device that is listened to.
typedef struct Ear {
    EDataFlow flow;
    IAudioClient *client;
    IAudioCaptureClient *capture;
    wchar_t *device;  // its id
} Ear;

typedef struct Recorder {
    KliqRecord what;
    wchar_t *path;
    HANDLE thread, ready, stop;
    bool ok;  // set before `ready`
    volatile LONG pause;

    // The picture as it is encoded, and the part of the screen it shows.
    int w, h;
    HDC dc;
    HBITMAP bmp;
    HGDIOBJ old;
    uint8_t *bgra;

    IMFSinkWriter *writer;
    DWORD video, sound;
    KliqClock clock;  // begins with the first frame

    IMMDeviceEnumerator *devices;
    Ear ears[KLIQ_MIX_SOURCES];
    bool listens[KLIQ_MIX_SOURCES];
    int64_t checked;  // when the devices were looked at last
    KliqMix mix;
} Recorder;

static Recorder *g_recorder;  // only touched on the UI thread

static int64_t now(void) { return (int64_t)kliq_now_ns(); }

// Picture

// Where the recorded thing is on the desktop now. False when it's gone for good.
static bool source(const Recorder *r, RECT *at, bool *hidden) {
    *hidden = false;
    if (r->what.window) {
        HWND hwnd = (HWND)(uintptr_t)r->what.window;
        if (!IsWindow(hwnd)) return false;
        *hidden = !IsWindowVisible(hwnd) || IsIconic(hwnd) || !kliq_win_window_rect(hwnd, at);
        return true;
    }
    RECT px;
    if (!kliq_win_monitor(r->what.display, &px)) return false;
    *at = (RECT){ px.left + (LONG)r->what.x, px.top + (LONG)r->what.y, px.left + (LONG)(r->what.x + r->what.w), px.top + (LONG)(r->what.y + r->what.h) };
    return true;
}

// Draws the source into the canvas, as large as it fits. False keeps the last picture.
static bool take(Recorder *r, RECT at) {
    int w = at.right - at.left, h = at.bottom - at.top;
    if (w <= 0 || h <= 0) return false;
    double k = min(1.0, min((double)r->w / w, (double)r->h / h));
    int tw = (int)(w * k + 0.5), th = (int)(h * k + 0.5), tx = (r->w - tw) / 2, ty = (r->h - th) / 2;
    HDC screen = GetDC(NULL);
    if (!screen) return false;
    if (tw != r->w || th != r->h) PatBlt(r->dc, 0, 0, r->w, r->h, BLACKNESS);
    bool ok;
    if (tw == w && th == h) {
        ok = BitBlt(r->dc, tx, ty, w, h, screen, at.left, at.top, SRCCOPY | CAPTUREBLT);
    } else {
        SetStretchBltMode(r->dc, HALFTONE);
        SetBrushOrgEx(r->dc, 0, 0, NULL);
        ok = StretchBlt(r->dc, tx, ty, tw, th, screen, at.left, at.top, w, h, SRCCOPY | CAPTUREBLT);
    }
    ReleaseDC(NULL, screen);
    CURSORINFO ci = { .cbSize = sizeof ci };
    ICONINFO ii;
    if (ok && GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) && ci.hCursor && GetIconInfo(ci.hCursor, &ii)) {
        DrawIconEx(r->dc, tx + (int)((ci.ptScreenPos.x - at.left) * k) - (int)ii.xHotspot, ty + (int)((ci.ptScreenPos.y - at.top) * k) - (int)ii.yHotspot,
            ci.hCursor, 0, 0, 0, NULL, DI_NORMAL);
        if (ii.hbmMask) DeleteObject(ii.hbmMask);
        if (ii.hbmColor) DeleteObject(ii.hbmColor);
    }
    GdiFlush();
    return ok;
}

// BGRA to NV12 with the BT.709 numbers for video, in 16-bit fixed point.
static void to_nv12(const uint8_t *restrict bgra, int w, int h, uint8_t *restrict out) {
    uint8_t *restrict uv = out + (size_t)w * (size_t)h;
    for (int y = 0; y < h; y++) {
        const uint8_t *restrict p = bgra + (size_t)y * (size_t)w * 4;
        uint8_t *restrict o = out + (size_t)y * (size_t)w;
        for (int x = 0; x < w; x++) {
            int b = p[x * 4], g = p[x * 4 + 1], r = p[x * 4 + 2];
            o[x] = (uint8_t)((11966 * r + 40254 * g + 4064 * b + (16 << 16) + 32768) >> 16);
        }
    }
    for (int y = 0; y < h; y += 2) {
        const uint8_t *restrict p = bgra + (size_t)y * (size_t)w * 4;
        const uint8_t *restrict q = p + (size_t)w * 4;
        uint8_t *restrict o = uv + (size_t)(y / 2) * (size_t)w;
        for (int x = 0; x < w; x += 2) {
            int i = x * 4;
            int b = p[i] + p[i + 4] + q[i] + q[i + 4], g = p[i + 1] + p[i + 5] + q[i + 1] + q[i + 5], r = p[i + 2] + p[i + 6] + q[i + 2] + q[i + 6];
            o[x] = (uint8_t)((-6596 * r - 22189 * g + 28784 * b + (128 << 18) + 131072) >> 18);
            o[x + 1] = (uint8_t)((28784 * r - 26145 * g - 2639 * b + (128 << 18) + 131072) >> 18);
        }
    }
}

static HRESULT write_sample(Recorder *r, DWORD stream, DWORD bytes, int64_t t, int64_t length, void (*fill)(Recorder *, BYTE *, const void *), const void *from) {
    IMFMediaBuffer *buf = NULL;
    IMFSample *sample = NULL;
    BYTE *to = NULL;
    HRESULT hr = MFCreateMemoryBuffer(bytes, &buf);
    if (SUCCEEDED(hr)) hr = IMFMediaBuffer_Lock(buf, &to, NULL, NULL);
    if (SUCCEEDED(hr)) {
        fill(r, to, from);
        IMFMediaBuffer_Unlock(buf);
        hr = IMFMediaBuffer_SetCurrentLength(buf, bytes);
    }
    if (SUCCEEDED(hr)) hr = MFCreateSample(&sample);
    if (SUCCEEDED(hr)) hr = IMFSample_AddBuffer(sample, buf);
    if (SUCCEEDED(hr)) hr = IMFSample_SetSampleTime(sample, t);
    if (SUCCEEDED(hr)) hr = IMFSample_SetSampleDuration(sample, length);
    if (SUCCEEDED(hr)) hr = IMFSinkWriter_WriteSample(r->writer, stream, sample);
    if (sample) IMFSample_Release(sample);
    if (buf) IMFMediaBuffer_Release(buf);
    return hr;
}

static void fill_picture(Recorder *r, BYTE *to, const void *from) { (void)from; to_nv12(r->bgra, r->w, r->h, to); }

// Sound

typedef struct Chunk { const float *data; int64_t frames; } Chunk;

static void fill_sound(Recorder *r, BYTE *to, const void *from) {
    (void)r;
    const Chunk *c = from;
    int16_t *out = (int16_t *)to;
    for (int64_t i = 0; i < c->frames * 2; i++) out[i] = (int16_t)(c->data[i] * 32767.0f);
}

// Hands the mix to the encoder up to a place in the recording.
static HRESULT write_sound(Recorder *r, int64_t until) {
    enum { MOST = KLIQ_MIX_RATE / 10 };
    float mixed[MOST * 2];
    HRESULT hr = S_OK;
    while (SUCCEEDED(hr)) {
        int64_t at = r->mix.done;
        Chunk c = { mixed, kliq_mix_take(&r->mix, until * KLIQ_MIX_RATE / 1000000000, mixed, MOST) };
        if (c.frames == 0) break;
        hr = write_sample(r, r->sound, (DWORD)c.frames * 4, at * SECOND / KLIQ_MIX_RATE, c.frames * SECOND / KLIQ_MIX_RATE, fill_sound, &c);
    }
    return hr;
}

static void ear_close(Ear *e) {
    if (e->capture) IAudioCaptureClient_Release(e->capture);
    if (e->client) { IAudioClient_Stop(e->client); IAudioClient_Release(e->client); }
    CoTaskMemFree(e->device);
    *e = (Ear){ .flow = e->flow };
}

// Listens to the device that is in use now. Without one that part of the sound stays silent.
static void ear_open(Recorder *r, Ear *e) {
    ear_close(e);
    IMMDevice *dev = NULL;
    if (!r->devices || FAILED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(r->devices, e->flow, eConsole, &dev))) return;
    WAVEFORMATEX f = { .wFormatTag = WAVE_FORMAT_IEEE_FLOAT, .nChannels = 2, .nSamplesPerSec = KLIQ_MIX_RATE, .wBitsPerSample = 32, .nBlockAlign = 8, .nAvgBytesPerSec = KLIQ_MIX_RATE * 8 };
    DWORD flags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    if (e->flow == eRender) flags |= AUDCLNT_STREAMFLAGS_LOOPBACK;
    HRESULT hr = IMMDevice_GetId(dev, &e->device);
    if (SUCCEEDED(hr)) hr = IMMDevice_Activate(dev, &IID_CLIENT, CLSCTX_ALL, NULL, (void **)&e->client);
    if (SUCCEEDED(hr)) hr = IAudioClient_Initialize(e->client, AUDCLNT_SHAREMODE_SHARED, flags, SECOND, 0, &f, NULL);
    if (SUCCEEDED(hr)) hr = IAudioClient_GetService(e->client, &IID_CAPTURE, (void **)&e->capture);
    if (SUCCEEDED(hr)) hr = IAudioClient_Start(e->client);
    IMMDevice_Release(dev);
    if (FAILED(hr)) ear_close(e);
}

// Someone plugged in headphones: Windows uses another device from then on.
static bool device_changed(const Recorder *r, const Ear *e) {
    IMMDevice *dev = NULL;
    LPWSTR id = NULL;
    if (!r->devices || FAILED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(r->devices, e->flow, eConsole, &dev))) return e->device != NULL;
    bool changed = SUCCEEDED(IMMDevice_GetId(dev, &id)) && (!e->device || wcscmp(id, e->device) != 0);
    CoTaskMemFree(id);
    IMMDevice_Release(dev);
    return changed;
}

// Puts what was heard so far into the mix. Every packet says when it was heard; nothing comes while
// nothing plays. Following those times instead of counting keeps sound and picture together for hours.
static void listen_to(Recorder *r, int source) {
    Ear *e = &r->ears[source];
    while (e->capture) {
        UINT32 frames = 0;
        BYTE *data = NULL;
        DWORD flags = 0;
        UINT64 heard = 0;
        HRESULT got = IAudioCaptureClient_GetNextPacketSize(e->capture, &frames);
        if (got == S_OK && frames > 0) got = IAudioCaptureClient_GetBuffer(e->capture, &data, &frames, &flags, NULL, &heard);
        if (FAILED(got)) { ear_close(e); return; }  // the device went away
        if (got != S_OK || frames == 0) return;
        bool timed = !(flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR);
        KliqCut cut = kliq_clock_cut(&r->clock, timed ? (int64_t)heard * 100 : now(), frames);
        const float *f = flags & AUDCLNT_BUFFERFLAGS_SILENT ? NULL : (const float *)data + cut.skip * 2;
        kliq_mix_add(&r->mix, source, timed ? cut.at : -1, f, f ? f + 1 : NULL, 2, cut.frames);
        IAudioCaptureClient_ReleaseBuffer(e->capture, frames);
    }
}

static void listen_all(Recorder *r, int64_t t) {
    bool check = t - r->checked > 2000000000;
    if (check) r->checked = t;
    for (int i = 0; i < KLIQ_MIX_SOURCES; i++) {
        if (!r->listens[i]) continue;
        if (check && (!r->ears[i].client || device_changed(r, &r->ears[i]))) ear_open(r, &r->ears[i]);
        listen_to(r, i);
    }
}

// File

static HRESULT set_size(IMFMediaType *t, REFGUID key, UINT32 a, UINT32 b) { return IMFMediaType_SetUINT64(t, key, (UINT64)a << 32 | b); }

static HRESULT add_video(Recorder *r) {
    IMFMediaType *out = NULL, *in = NULL;
    HRESULT hr = MFCreateMediaType(&out);
    if (SUCCEEDED(hr)) hr = MFCreateMediaType(&in);
    IMFMediaType *both[2] = { out, in };
    for (int i = 0; i < 2 && SUCCEEDED(hr); i++) {
        IMFMediaType *t = both[i];
        IMFMediaType_SetGUID(t, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
        IMFMediaType_SetGUID(t, &MF_MT_SUBTYPE, i == 0 ? &MFVideoFormat_H264 : &MFVideoFormat_NV12);
        IMFMediaType_SetUINT32(t, &MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        IMFMediaType_SetUINT32(t, &MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
        IMFMediaType_SetUINT32(t, &MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
        IMFMediaType_SetUINT32(t, &MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_sRGB);
        IMFMediaType_SetUINT32(t, &MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
        set_size(t, &MF_MT_FRAME_RATE, FPS, 1);
        set_size(t, &MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        hr = set_size(t, &MF_MT_FRAME_SIZE, (UINT32)r->w, (UINT32)r->h);
    }
    if (SUCCEEDED(hr)) {
        IMFMediaType_SetUINT32(in, &MF_MT_DEFAULT_STRIDE, (UINT32)r->w);
        IMFMediaType_SetUINT32(out, &MF_MT_MPEG2_PROFILE, 100);  // High
        hr = IMFMediaType_SetUINT32(out, &MF_MT_AVG_BITRATE, (UINT32)max(1500000.0, (double)r->w * r->h * 1.6));
    }
    if (SUCCEEDED(hr)) hr = IMFSinkWriter_AddStream(r->writer, out, &r->video);
    if (SUCCEEDED(hr)) hr = kliq_win_video_input(r->writer, r->video, in);
    if (out) IMFMediaType_Release(out);
    if (in) IMFMediaType_Release(in);
    return hr;
}

static HRESULT add_audio(Recorder *r) {
    IMFMediaType *out = NULL, *in = NULL;
    HRESULT hr = MFCreateMediaType(&out);
    if (SUCCEEDED(hr)) hr = MFCreateMediaType(&in);
    IMFMediaType *both[2] = { out, in };
    for (int i = 0; i < 2 && SUCCEEDED(hr); i++) {
        IMFMediaType *t = both[i];
        IMFMediaType_SetGUID(t, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
        IMFMediaType_SetGUID(t, &MF_MT_SUBTYPE, i == 0 ? &MFAudioFormat_AAC : &MFAudioFormat_PCM);
        IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_SAMPLES_PER_SECOND, KLIQ_MIX_RATE);
        IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_NUM_CHANNELS, 2);
        hr = IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    }
    if (SUCCEEDED(hr)) {
        IMFMediaType_SetUINT32(in, &MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
        IMFMediaType_SetUINT32(in, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, KLIQ_MIX_RATE * 4);
        hr = IMFMediaType_SetUINT32(out, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 20000);  // 160 kbit/s
    }
    if (SUCCEEDED(hr)) hr = IMFSinkWriter_AddStream(r->writer, out, &r->sound);
    if (SUCCEEDED(hr)) hr = IMFSinkWriter_SetInputMediaType(r->writer, r->sound, in, NULL);
    if (out) IMFMediaType_Release(out);
    if (in) IMFMediaType_Release(in);
    return hr;
}

static bool open_all(Recorder *r) {
    RECT at;
    bool hidden;
    if (!source(r, &at, &hidden) || hidden) return false;
    double w = at.right - at.left, h = at.bottom - at.top;
    if (w < 2 || h < 2) return false;
    double k = min(1.0, min(MAX_W / max(w, h), MAX_H / min(w, h)));
    r->w = max((int)(w * k) / 2 * 2, MIN_SIDE);
    r->h = max((int)(h * k) / 2 * 2, MIN_SIDE);

    BITMAPINFO bi = { .bmiHeader = { .biSize = sizeof(BITMAPINFOHEADER), .biWidth = r->w, .biHeight = -r->h, .biPlanes = 1, .biBitCount = 32, .biCompression = BI_RGB } };
    r->dc = CreateCompatibleDC(NULL);
    r->bmp = r->dc ? CreateDIBSection(r->dc, &bi, DIB_RGB_COLORS, (void **)&r->bgra, NULL, 0) : NULL;
    if (!r->bmp) return false;
    r->old = SelectObject(r->dc, r->bmp);

    IMFAttributes *a = NULL;
    HRESULT hr = MFCreateAttributes(&a, 2);
    if (SUCCEEDED(hr)) hr = IMFAttributes_SetGUID(a, &MF_TRANSCODE_CONTAINERTYPE, &MFTranscodeContainerType_FMPEG4);
    if (SUCCEEDED(hr)) hr = IMFAttributes_SetUINT32(a, &MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    if (SUCCEEDED(hr)) hr = MFCreateSinkWriterFromURL(r->path, NULL, a, &r->writer);
    if (a) IMFAttributes_Release(a);
    if (SUCCEEDED(hr)) hr = add_video(r);
    r->listens[KLIQ_MIX_COMPUTER] = r->what.sound != 0;
    r->listens[KLIQ_MIX_MICROPHONE] = r->what.microphone != 0;
    r->ears[KLIQ_MIX_COMPUTER].flow = eRender;
    r->ears[KLIQ_MIX_MICROPHONE].flow = eCapture;
    if (SUCCEEDED(hr) && (r->what.sound || r->what.microphone)) {
        hr = kliq_mix_open(&r->mix) ? add_audio(r) : E_OUTOFMEMORY;
        if (SUCCEEDED(hr) && SUCCEEDED(CoCreateInstance(&ENUMERATOR, NULL, CLSCTX_ALL, &IID_ENUMERATOR, (void **)&r->devices)))
            for (int i = 0; i < KLIQ_MIX_SOURCES; i++) if (r->listens[i]) ear_open(r, &r->ears[i]);
    }
    if (SUCCEEDED(hr)) hr = IMFSinkWriter_BeginWriting(r->writer);
    return SUCCEEDED(hr);
}

static void close_all(Recorder *r) {
    for (int i = 0; i < KLIQ_MIX_SOURCES; i++) ear_close(&r->ears[i]);
    kliq_mix_close(&r->mix);
    if (r->devices) IMMDeviceEnumerator_Release(r->devices);
    if (r->writer) IMFSinkWriter_Release(r->writer);
    if (r->dc) {
        if (r->old) SelectObject(r->dc, r->old);
        if (r->bmp) DeleteObject(r->bmp);
        DeleteDC(r->dc);
    }
    r->devices = NULL;
    r->writer = NULL;
    r->dc = NULL;
}

// Returns how it ended.
static uint32_t record(Recorder *r) {
    HANDLE timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerExW(NULL, NULL, 0, TIMER_ALL_ACCESS);
    if (!timer) return KLIQ_RECORD_FAILED;
    HANDLE waits[2] = { r->stop, timer };
    uint32_t how = KLIQ_RECORD_DONE;
    bool sound = r->mix.ring != NULL;
    int64_t frame = -1;  // written last
    r->clock = kliq_clock(now());
    for (;;) {
        RECT at;
        bool hidden;
        if (!source(r, &at, &hidden)) { how = KLIQ_RECORD_CUT; break; }
        int64_t t = now();
        bool pause = InterlockedCompareExchange(&r->pause, 0, 0) != 0;
        if (frame >= 0 && pause != r->clock.paused) {
            if (pause) {
                kliq_clock_pause(&r->clock, t);
            } else {
                kliq_clock_resume(&r->clock, t);
                kliq_mix_rejoin(&r->mix);
            }
            kliq_win_push(KLIQ_EVENT_RECORD, pause ? KLIQ_RECORD_PAUSED : KLIQ_RECORD_RESUMED, (uint64_t)t);
        }
        HRESULT hr = S_OK;
        if (!r->clock.paused) {
            // The lock screen can't be copied, so the last picture stays, as for a minimized window.
            if (!hidden) take(r, at);
            // Frames the computer had no time for are skipped, never delayed.
            int64_t next = max(frame + 1, kliq_clock_place(&r->clock, t) * FPS / 1000000000);
            hr = write_sample(r, r->video, (DWORD)(r->w * r->h * 3 / 2), next * SECOND / FPS, SECOND / FPS, fill_picture, NULL);
            if (SUCCEEDED(hr) && frame < 0) kliq_win_push(KLIQ_EVENT_RECORD, KLIQ_RECORD_STARTED, kliq_now_ns());
            if (SUCCEEDED(hr)) frame = next;
        }
        if (sound) listen_all(r, t);
        if (sound && SUCCEEDED(hr)) hr = write_sound(r, kliq_clock_place(&r->clock, t - KLIQ_MIX_LATE));
        if (FAILED(hr)) { how = frame < 0 ? KLIQ_RECORD_FAILED : KLIQ_RECORD_CUT; break; }
        t = now();
        int64_t wait = r->clock.paused ? 1000000000 / FPS : (frame + 1) * 1000000000 / FPS - kliq_clock_place(&r->clock, t);
        LARGE_INTEGER due = { .QuadPart = -max(wait / 100, 1ll) };
        SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE);
        if (WaitForMultipleObjects(2, waits, FALSE, 1000) == WAIT_OBJECT_0) break;
    }
    if (sound && how != KLIQ_RECORD_FAILED) {
        int64_t t = now();
        listen_all(r, t);
        write_sound(r, kliq_clock_place(&r->clock, t));
    }
    CloseHandle(timer);
    if (how == KLIQ_RECORD_FAILED) return how;
    // Without this end the fragments written so far still play.
    return SUCCEEDED(IMFSinkWriter_Finalize(r->writer)) ? how : KLIQ_RECORD_CUT;
}

static DWORD WINAPI record_thread(LPVOID ctx) {
    Recorder *r = ctx;
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    bool com = SUCCEEDED(CoInitializeEx(NULL, COINIT_MULTITHREADED));
    bool mf = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
    bool ok = r->ok = mf && open_all(r);
    SetEvent(r->ready);
    uint32_t how = KLIQ_RECORD_FAILED;
    if (ok) {
        // Neither the computer nor its display may fall asleep in the middle.
        SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED);
        how = record(r);
        SetThreadExecutionState(ES_CONTINUOUS);
    }
    close_all(r);
    if (mf) MFShutdown();
    if (com) CoUninitialize();
    if (how == KLIQ_RECORD_FAILED) DeleteFileW(r->path);
    if (ok) kliq_win_push(KLIQ_EVENT_RECORD, how, kliq_now_ns());
    return 0;
}

uint32_t kliq_record_can(void) { return KLIQ_CAN_RECORD | KLIQ_CAN_RECORD_SOUND | KLIQ_CAN_HIDE_OWN | KLIQ_CAN_RECORD_MIC; }

// Windows has one switch for the microphone as a whole and one for all ordinary programs.
static bool mic_denied(const wchar_t *key) {
    wchar_t say[16] = L"";
    DWORD bytes = sizeof say;
    return RegGetValueW(HKEY_CURRENT_USER, key, L"Value", RRF_RT_REG_SZ, NULL, say, &bytes) == ERROR_SUCCESS && wcscmp(say, L"Deny") == 0;
}

uint32_t kliq_mic_access(void) {
    if (waveInGetNumDevs() == 0) return KLIQ_MIC_NONE;
#define CONSENT L"Software\\Microsoft\\Windows\\CurrentVersion\\CapabilityAccessManager\\ConsentStore\\microphone"
    return mic_denied(CONSENT) || mic_denied(CONSENT L"\\NonPackaged") ? KLIQ_MIC_ASK : KLIQ_MIC_READY;
}

void kliq_mic_ask(void) { ShellExecuteW(NULL, L"open", L"ms-settings:privacy-microphone", NULL, NULL, SW_SHOWNORMAL); }

static void forget(void) {
    Recorder *r = g_recorder;
    if (!r) return;
    if (r->thread) { WaitForSingleObject(r->thread, INFINITE); CloseHandle(r->thread); }
    if (r->ready) CloseHandle(r->ready);
    if (r->stop) CloseHandle(r->stop);
    free(r->path);
    free(r);
    g_recorder = NULL;
}

int32_t kliq_record_start(const KliqRecord *what, const uint8_t *path, size_t len) {
    if (g_recorder && WaitForSingleObject(g_recorder->thread, 0) != WAIT_OBJECT_0) return KLIQ_ERR_FAILED;
    forget();
    Recorder *r = calloc(1, sizeof *r);
    if (!r || !what) { free(r); return KLIQ_ERR_FAILED; }
    g_recorder = r;
    r->what = *what;
    r->path = kliq_win_wide_path(path, len);
    r->ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    r->stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    kliq_win_leave_out_own(true);
    if (r->path && r->ready && r->stop) r->thread = CreateThread(NULL, 0, record_thread, r, 0, NULL);
    if (r->thread) WaitForSingleObject(r->ready, INFINITE);
    if (r->thread && r->ok) return KLIQ_OK;
    kliq_win_leave_out_own(false);
    forget();
    return KLIQ_ERR_FAILED;
}

void kliq_record_pause(uint32_t on) { if (g_recorder) InterlockedExchange(&g_recorder->pause, on != 0); }

void kliq_record_stop(void) { if (g_recorder) SetEvent(g_recorder->stop); }

void kliq_record_wait(void) { if (g_recorder && g_recorder->thread) WaitForSingleObject(g_recorder->thread, 15000); }

uint64_t kliq_free_space(const uint8_t *path, size_t len) {
    wchar_t *p = kliq_win_wide_path(path, len);
    ULARGE_INTEGER room = { 0 };
    if (p && !GetDiskFreeSpaceExW(p, &room, NULL, NULL)) {
        wchar_t *cut = wcsrchr(p, L'\\');  // only folders have an answer
        if (cut) { cut[1] = 0; GetDiskFreeSpaceExW(p, &room, NULL, NULL); }
    }
    free(p);
    return room.QuadPart;
}
