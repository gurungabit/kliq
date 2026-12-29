// Screen recording on Windows: GDI copies the screen thirty times a second, Media Foundation makes
// the H.264 and AAC, and WASAPI delivers what the computer plays.
//
// The MP4 is written in fragments, each with its own index, so a recording survives when the
// program dies. One thread does everything from the first frame to the finished file.
#include "kliq_win.h"
#include <audioclient.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mmdeviceapi.h>
#include <stdlib.h>
#include <string.h>

#define min(a, b) ((a) < (b) ? (a) : (b))
#define max(a, b) ((a) > (b) ? (a) : (b))
#define FPS 30
#define SECOND 10000000ll  // Media Foundation counts in 100 ns
#define RATE 48000
#define MAX_W 4096.0
#define MAX_H 2304.0
#define MIN_SIDE 64  // the encoder refuses less

static const CLSID ENUMERATOR = { 0xBCDE0395, 0xE52F, 0x467C, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E } };
static const IID IID_ENUMERATOR = { 0xA95664D2, 0x9614, 0x4F35, { 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6 } };
static const IID IID_CLIENT = { 0x1CB9AD4C, 0xDBFA, 0x4C32, { 0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2 } };
static const IID IID_CAPTURE = { 0xC8ADBD64, 0xE71E, 0x48A0, { 0xA4, 0xDE, 0x18, 0x5C, 0x39, 0x5C, 0xD3, 0x17 } };

typedef struct Recorder {
    KliqRecord what;
    wchar_t *path;
    HANDLE thread, ready, stop;
    bool ok;  // set before `ready`

    // The picture as it is encoded, and the part of the screen it shows.
    int w, h;
    HDC dc;
    HBITMAP bmp;
    HGDIOBJ old;
    uint8_t *bgra;

    IMFSinkWriter *writer;
    DWORD video, sound;
    int64_t begin;  // when the first frame was taken

    IMMDeviceEnumerator *devices;
    IAudioClient *client;
    IAudioCaptureClient *capture;
    wchar_t *device;         // the id of the device that is listened to
    int64_t device_checked;
    int64_t sound_frames;    // sound written so far
} Recorder;

static Recorder *g_recorder;  // only touched on the UI thread

static int64_t now(void) { return (int64_t)(kliq_now_ns() / 100); }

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

typedef struct Chunk { const BYTE *data; UINT32 frames; } Chunk;  // no data means silence

static void fill_sound(Recorder *r, BYTE *to, const void *from) {
    (void)r;
    const Chunk *c = from;
    if (c->data) memcpy(to, c->data, (size_t)c->frames * 4);
    else memset(to, 0, (size_t)c->frames * 4);
}

static HRESULT add_sound(Recorder *r, const BYTE *data, int64_t frames) {
    HRESULT hr = S_OK;
    while (frames > 0 && SUCCEEDED(hr)) {
        Chunk c = { data, (UINT32)min(frames, RATE / 10) };
        hr = write_sample(r, r->sound, c.frames * 4, r->sound_frames * SECOND / RATE, (int64_t)c.frames * SECOND / RATE, fill_sound, &c);
        r->sound_frames += c.frames;
        frames -= c.frames;
        if (data) data += (size_t)c.frames * 4;
    }
    return hr;
}

static void sound_close(Recorder *r) {
    if (r->capture) IAudioCaptureClient_Release(r->capture);
    if (r->client) { IAudioClient_Stop(r->client); IAudioClient_Release(r->client); }
    r->capture = NULL;
    r->client = NULL;
    CoTaskMemFree(r->device);
    r->device = NULL;
}

// Listens to the device that plays sound now. Without one the recording stays silent.
static void sound_open(Recorder *r) {
    sound_close(r);
    IMMDevice *dev = NULL;
    if (!r->devices || FAILED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(r->devices, eRender, eConsole, &dev))) return;
    WAVEFORMATEX f = { .wFormatTag = WAVE_FORMAT_PCM, .nChannels = 2, .nSamplesPerSec = RATE, .wBitsPerSample = 16, .nBlockAlign = 4, .nAvgBytesPerSec = RATE * 4 };
    DWORD flags = AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    HRESULT hr = IMMDevice_GetId(dev, &r->device);
    if (SUCCEEDED(hr)) hr = IMMDevice_Activate(dev, &IID_CLIENT, CLSCTX_ALL, NULL, (void **)&r->client);
    if (SUCCEEDED(hr)) hr = IAudioClient_Initialize(r->client, AUDCLNT_SHAREMODE_SHARED, flags, SECOND, 0, &f, NULL);
    if (SUCCEEDED(hr)) hr = IAudioClient_GetService(r->client, &IID_CAPTURE, (void **)&r->capture);
    if (SUCCEEDED(hr)) hr = IAudioClient_Start(r->client);
    IMMDevice_Release(dev);
    if (FAILED(hr)) sound_close(r);
}

// Someone plugged in headphones: Windows plays to another device from then on.
static bool device_changed(const Recorder *r) {
    IMMDevice *dev = NULL;
    LPWSTR id = NULL;
    if (!r->devices || FAILED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(r->devices, eRender, eConsole, &dev))) return r->device != NULL;
    bool changed = SUCCEEDED(IMMDevice_GetId(dev, &id)) && (!r->device || wcscmp(id, r->device) != 0);
    CoTaskMemFree(id);
    IMMDevice_Release(dev);
    return changed;
}

// Writes the sound up to about `t`. Every packet says when it was heard; nothing comes while
// nothing plays. Following those times instead of counting keeps sound and picture together for hours.
static HRESULT drain_sound(Recorder *r, int64_t t) {
    HRESULT hr = S_OK;
    if (t - r->device_checked > 2 * SECOND) {
        r->device_checked = t;
        if (!r->client || device_changed(r)) sound_open(r);
    }
    UINT32 frames = 0;
    while (r->capture && SUCCEEDED(hr)) {
        HRESULT got = IAudioCaptureClient_GetNextPacketSize(r->capture, &frames);
        BYTE *data = NULL;
        DWORD flags = 0;
        UINT64 heard = 0;
        if (got == S_OK && frames > 0) got = IAudioCaptureClient_GetBuffer(r->capture, &data, &frames, &flags, NULL, &heard);
        if (FAILED(got)) { sound_close(r); break; }  // the device went away
        if (got != S_OK || frames == 0) break;
        int64_t at = flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR ? r->sound_frames : ((int64_t)heard - r->begin) * RATE / SECOND;
        int64_t gap = at - r->sound_frames, skip = 0;
        if (gap > RATE / 20) hr = add_sound(r, NULL, gap);
        else if (gap < -RATE / 20) skip = min(-gap, (int64_t)frames);
        if (SUCCEEDED(hr)) hr = add_sound(r, flags & AUDCLNT_BUFFERFLAGS_SILENT ? NULL : data + skip * 4, (int64_t)frames - skip);
        IAudioCaptureClient_ReleaseBuffer(r->capture, frames);
    }
    int64_t late = (t - r->begin) * RATE / SECOND - r->sound_frames;
    if (SUCCEEDED(hr) && late > RATE / 2) hr = add_sound(r, NULL, late - RATE / 4);
    return hr;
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
    if (SUCCEEDED(hr)) hr = IMFSinkWriter_SetInputMediaType(r->writer, r->video, in, NULL);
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
        IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_SAMPLES_PER_SECOND, RATE);
        IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_NUM_CHANNELS, 2);
        hr = IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    }
    if (SUCCEEDED(hr)) {
        IMFMediaType_SetUINT32(in, &MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
        IMFMediaType_SetUINT32(in, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, RATE * 4);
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
    if (SUCCEEDED(hr) && r->what.sound) {
        hr = add_audio(r);
        if (SUCCEEDED(hr) && SUCCEEDED(CoCreateInstance(&ENUMERATOR, NULL, CLSCTX_ALL, &IID_ENUMERATOR, (void **)&r->devices))) sound_open(r);
    }
    if (SUCCEEDED(hr)) hr = IMFSinkWriter_BeginWriting(r->writer);
    return SUCCEEDED(hr);
}

static void close_all(Recorder *r) {
    sound_close(r);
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
    int64_t frame = 0;
    r->begin = now();
    for (;;) {
        RECT at;
        bool hidden;
        if (!source(r, &at, &hidden)) { how = KLIQ_RECORD_CUT; break; }
        // The lock screen can't be copied, so the last picture stays, as for a minimized window.
        if (!hidden) take(r, at);
        int64_t t = frame * SECOND / FPS;
        HRESULT hr = write_sample(r, r->video, (DWORD)(r->w * r->h * 3 / 2), t, SECOND / FPS, fill_picture, NULL);
        if (SUCCEEDED(hr) && r->what.sound) hr = drain_sound(r, now());
        if (FAILED(hr)) { how = frame == 0 ? KLIQ_RECORD_FAILED : KLIQ_RECORD_CUT; break; }
        if (frame == 0) kliq_win_push(KLIQ_EVENT_RECORD, KLIQ_RECORD_STARTED, kliq_now_ns());
        // Frames the computer had no time for are skipped, never delayed.
        frame = max(frame + 1, (now() - r->begin) * FPS / SECOND);
        LARGE_INTEGER due = { .QuadPart = -max(r->begin + frame * SECOND / FPS - now(), 1ll) };
        SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE);
        if (WaitForMultipleObjects(2, waits, FALSE, 1000) == WAIT_OBJECT_0) break;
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

uint32_t kliq_record_can(void) { return KLIQ_CAN_RECORD | KLIQ_CAN_RECORD_SOUND | KLIQ_CAN_HIDE_OWN; }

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
