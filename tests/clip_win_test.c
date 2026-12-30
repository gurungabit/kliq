// Playing in native/win/clip_win.c, on a recording this makes itself with the recorder's settings.
// Needs Windows and a sound device, on which it plays a tone that is almost too quiet to hear:
//   clang -std=c23 -O2 -DUNICODE -D_UNICODE -DWIN32_LEAN_AND_MEAN -DNOMINMAX -DCOBJMACROS -Inative -Inative\win tests\clip_win_test.c native\win\clip_win.c native\gif.c -o clip.exe
//     -lmfplat -lmfreadwrite -lmfuuid -lole32 -lshell32 -luser32
#include "kliq_win.h"
#include "encode_win.h"
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { W = 1280, H = 720, SECONDS = 10, BLOCKS = 16, RATE = 48000 };
#define SECOND 10000000ll
#define TONE 3137.0
static int g_failed;
#define CHECK(x) do { if (!(x)) { printf("FAIL %d: %s\n", __LINE__, #x); g_failed++; } } while (0)

// What the rest of Kliq does for the file under test.
static KliqEvent g_events[64];
static uint32_t g_head, g_count;
static SRWLOCK g_mu = SRWLOCK_INIT;
uint64_t kliq_now_ns(void) {
    LARGE_INTEGER f, t;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (uint64_t)(t.QuadPart / f.QuadPart * 1000000000 + t.QuadPart % f.QuadPart * 1000000000 / f.QuadPart);
}
void kliq_win_push(uint32_t kind, uint32_t id, uint64_t t_ns) {
    AcquireSRWLockExclusive(&g_mu);
    if (g_count < 64) g_events[(g_head + g_count++) % 64] = (KliqEvent){ .kind = kind, .id = id, .t_ns = t_ns };
    else { printf("FAIL: an event was lost\n"); g_failed++; }
    ReleaseSRWLockExclusive(&g_mu);
}
uint32_t kliq_next_event(KliqEvent *out) {
    AcquireSRWLockExclusive(&g_mu);
    bool got = g_count > 0;
    if (got) { *out = g_events[g_head]; g_head = (g_head + 1) % 64; g_count--; }
    ReleaseSRWLockExclusive(&g_mu);
    return got;
}
wchar_t *kliq_win_wide_path(const uint8_t *bytes, size_t len) {
    wchar_t *w = calloc(len + 1, sizeof *w);
    MultiByteToWideChar(CP_UTF8, 0, (const char *)bytes, (int)len, w, (int)len);
    return w;
}

static double now_ms(void) { return (double)kliq_now_ns() / 1e6; }
static uint32_t news(double ms) {
    KliqEvent e;
    for (double end = now_ms() + ms; now_ms() < end; Sleep(1))
        while (kliq_next_event(&e)) if (e.kind == KLIQ_EVENT_CLIP) return e.id;
    return 0;
}
static void open_clip(const char *path) { kliq_clip_open((const uint8_t *)path, strlen(path)); }

// The recording: uneven pictures with their number as blocks along the top, a still stretch from 5
// to 8 seconds, and a tone in the first tenth of every second.
static double g_times[1000];
static int g_pictures;

static IMFSample *sample_of(DWORD bytes, BYTE **to, IMFMediaBuffer **buf) {
    IMFSample *s = NULL;
    MFCreateMemoryBuffer(bytes, buf);
    IMFMediaBuffer_Lock(*buf, to, NULL, NULL);
    MFCreateSample(&s);
    IMFSample_AddBuffer(s, *buf);
    IMFMediaBuffer_SetCurrentLength(*buf, bytes);
    return s;
}
static void put(IMFSinkWriter *w, DWORD stream, IMFSample *s, IMFMediaBuffer *buf, double t, double length) {
    IMFMediaBuffer_Unlock(buf);
    IMFSample_SetSampleTime(s, (LONGLONG)(t * SECOND));
    IMFSample_SetSampleDuration(s, (LONGLONG)(length * SECOND));
    CHECK(SUCCEEDED(IMFSinkWriter_WriteSample(w, stream, s)));
    IMFSample_Release(s);
    IMFMediaBuffer_Release(buf);
}

static bool record(const wchar_t *path, bool sound) {
    IMFAttributes *a = NULL;
    IMFSinkWriter *w = NULL;
    MFCreateAttributes(&a, 3);
    IMFAttributes_SetGUID(a, &MF_TRANSCODE_CONTAINERTYPE, &MFTranscodeContainerType_FMPEG4);
    IMFAttributes_SetUINT32(a, &MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    IMFAttributes_SetUINT32(a, &MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
    if (FAILED(MFCreateSinkWriterFromURL(path, NULL, a, &w))) return false;
    DWORD video = 0, tone = 0;
    IMFMediaType *t[4];
    for (int i = 0; i < 4; i++) MFCreateMediaType(&t[i]);
    for (int i = 0; i < 2; i++) {
        IMFMediaType_SetGUID(t[i], &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
        IMFMediaType_SetGUID(t[i], &MF_MT_SUBTYPE, i ? &MFVideoFormat_NV12 : &MFVideoFormat_H264);
        IMFMediaType_SetUINT32(t[i], &MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        IMFMediaType_SetUINT32(t[i], &MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
        IMFMediaType_SetUINT64(t[i], &MF_MT_FRAME_RATE, 30ull << 32 | 1);
        IMFMediaType_SetUINT64(t[i], &MF_MT_FRAME_SIZE, (UINT64)W << 32 | H);
        IMFMediaType_SetUINT64(t[i], &MF_MT_PIXEL_ASPECT_RATIO, 1ull << 32 | 1);
        IMFMediaType_SetGUID(t[i + 2], &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
        IMFMediaType_SetGUID(t[i + 2], &MF_MT_SUBTYPE, i ? &MFAudioFormat_PCM : &MFAudioFormat_AAC);
        IMFMediaType_SetUINT32(t[i + 2], &MF_MT_AUDIO_SAMPLES_PER_SECOND, RATE);
        IMFMediaType_SetUINT32(t[i + 2], &MF_MT_AUDIO_NUM_CHANNELS, 2);
        IMFMediaType_SetUINT32(t[i + 2], &MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        IMFMediaType_SetUINT32(t[i + 2], &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, i ? RATE * 4 : 20000);
    }
    IMFMediaType_SetUINT32(t[0], &MF_MT_AVG_BITRATE, 4000000);
    IMFMediaType_SetUINT32(t[0], &MF_MT_MPEG2_PROFILE, 100);
    IMFMediaType_SetUINT32(t[1], &MF_MT_DEFAULT_STRIDE, W);
    IMFMediaType_SetUINT32(t[3], &MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
    HRESULT hr = IMFSinkWriter_AddStream(w, t[0], &video);
    if (SUCCEEDED(hr)) hr = kliq_win_video_input(w, video, t[1]);
    if (SUCCEEDED(hr) && sound) hr = IMFSinkWriter_AddStream(w, t[2], &tone);
    if (SUCCEEDED(hr) && sound) hr = IMFSinkWriter_SetInputMediaType(w, tone, t[3], NULL);
    if (SUCCEEDED(hr)) hr = IMFSinkWriter_BeginWriting(w);
    if (FAILED(hr)) { printf("no writer: %lx\n", hr); return false; }
    g_pictures = 0;
    int64_t heard = 0;
    for (double at = 0, next; at < SECONDS; at = next) {
        next = at + (at >= 5 && at < 8 ? 1.0 : 0.028 + (g_pictures * 7 % 11) * 0.001);
        IMFMediaBuffer *buf;
        BYTE *p;
        IMFSample *s = sample_of(W * H * 3 / 2, &p, &buf);
        for (int y = 0; y < H; y++) for (int x = 0; x < W; x++)
            p[y * W + x] = y < H / 16 ? ((g_pictures >> (x * BLOCKS / W)) & 1 ? 235 : 16) : (BYTE)(60 + (x + g_pictures * 5) / 8 % 100);
        memset(p + W * H, 128, W * H / 2);
        put(w, video, s, buf, at, next - at);
        g_times[g_pictures++] = at;
        while (sound && heard < (int64_t)(next * RATE) && heard < SECONDS * RATE) {
            enum { N = 1200 };
            int16_t *q;
            s = sample_of(N * 4, (BYTE **)&q, &buf);
            for (int i = 0; i < N; i++) {
                int64_t k = heard + i;
                q[2 * i] = q[2 * i + 1] = k % RATE < RATE / 10 ? (int16_t)(130 * sin(2 * 3.14159265358979 * TONE * k / RATE)) : 0;
            }
            put(w, tone, s, buf, (double)heard / RATE, (double)N / RATE);
            heard += N;
        }
    }
    hr = IMFSinkWriter_Finalize(w);
    IMFSinkWriter_Release(w);
    return SUCCEEDED(hr);
}

static int picture_at(double t) {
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
            gap = max(gap, is.ms - last);
            last = is.ms;
            wrong += abs(take(is) - picture_at(((double)is.ms + 0.6) / 1000)) > 1;
            if (pictures++ == 0) printf("    first picture after %.0f ms\n", now_ms() - began);
        }
    }
    double sum = 0;
    int from_i = min(10, pictures / 2);  // the speakers need a moment to start
    for (int i = from_i; i < pictures; i++) { low = min(low, off[i]); high = max(high, off[i]); sum += off[i]; }
    double middle = sum / max(1, pictures - from_i);
    printf("    %d pictures in %.0f ms for %llu, %.0f ms early to %.0f late, at most %llu apart, %d wrong\n", pictures, now_ms() - began, to - from, middle - low, high - middle, gap, wrong);
    CHECK(what == KLIQ_CLIP_PLAYED && wrong == 0 && last + 100 > to && gap < 130 && high - middle < most_off && middle - low < most_off);
    kliq_clip_pause();
    return middle;
}

// Listens to what goes to the speakers.
static volatile LONG g_listen;
static double g_loud[64];  // when the tone began
static int g_tones;
static bool g_ears;
static DWORD WINAPI listen_thread(LPVOID ctx) {
    static const CLSID ENUMERATOR = { 0xBCDE0395, 0xE52F, 0x467C, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E } };
    static const IID IID_ENUMERATOR = { 0xA95664D2, 0x9614, 0x4F35, { 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6 } };
    static const IID IID_CLIENT = { 0x1CB9AD4C, 0xDBFA, 0x4C32, { 0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2 } };
    static const IID IID_CAPTURE = { 0xC8ADBD64, 0xE71E, 0x48A0, { 0xA4, 0xDE, 0x18, 0x5C, 0x39, 0x5C, 0xD3, 0x17 } };
    IMMDeviceEnumerator *all = NULL;
    IMMDevice *device = NULL;
    IAudioClient *client = NULL;
    IAudioCaptureClient *in = NULL;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    HRESULT hr = CoCreateInstance(&ENUMERATOR, NULL, CLSCTX_ALL, &IID_ENUMERATOR, (void **)&all);
    if (SUCCEEDED(hr)) hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(all, eRender, eMultimedia, &device);
    if (SUCCEEDED(hr)) hr = IMMDevice_Activate(device, &IID_CLIENT, CLSCTX_ALL, NULL, (void **)&client);
    WAVEFORMATEX f = { .wFormatTag = WAVE_FORMAT_PCM, .nChannels = 1, .nSamplesPerSec = RATE, .nAvgBytesPerSec = RATE * 2, .nBlockAlign = 2, .wBitsPerSample = 16 };
    if (SUCCEEDED(hr)) hr = IAudioClient_Initialize(client, AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY, SECOND, 0, &f, NULL);
    if (SUCCEEDED(hr)) hr = IAudioClient_GetService(client, &IID_CAPTURE, (void **)&in);
    if (SUCCEEDED(hr)) hr = IAudioClient_Start(client);
    if (FAILED(hr)) printf("    can't listen: %lx\n", hr);
    g_ears = SUCCEEDED(hr);
    enum { N = 240 };  // 5 ms
    double re = 0, im = 0, quiet_since = 0;
    int n = 0;
    while (g_ears && InterlockedCompareExchange(&g_listen, 0, 0)) {
        BYTE *data;
        UINT32 frames;
        DWORD flags;
        UINT64 at;
        while (IAudioCaptureClient_GetBuffer(in, &data, &frames, &flags, NULL, &at) == S_OK) {
            for (UINT32 i = 0; i < frames; i++) {
                double x = flags & AUDCLNT_BUFFERFLAGS_SILENT ? 0 : ((int16_t *)data)[i], a = 2 * 3.14159265358979 * TONE * n / RATE;
                re += x * cos(a);
                im += x * sin(a);
                if (++n < N) continue;
                double level = 2 * sqrt(re * re + im * im) / N, t = (double)at / 1e4 + (double)i * 1000 / RATE - 5;
                if (level > 20) {
                    if (t - quiet_since > 300 && g_tones < 64) g_loud[g_tones++] = t;
                    quiet_since = t;
                }
                re = im = n = 0;
            }
            IAudioCaptureClient_ReleaseBuffer(in, frames);
        }
        Sleep(3);
    }
    if (client) IAudioClient_Stop(client);
    return 0;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_LITE);
    CHECK(record(L"loud.mp4", true) && record(L"silent.mp4", false));
    KliqClipPicture is;

    printf("without sound\n");
    open_clip("silent.mp4");
    CHECK(news(20000) == KLIQ_CLIP_OPENED);
    CHECK(!kliq_clip_play(2000, 2000, 640, 640) && !kliq_clip_play(99000, 100000, 640, 640) && !kliq_clip_play(0, 10, 0, 640));
    watch(1500, 3500, 60);
    printf("a still stretch\n");
    watch(5200, 7800, 60);

    printf("with sound\n");
    open_clip("loud.mp4");
    CHECK(news(20000) == KLIQ_CLIP_OPENED);
    InterlockedExchange(&g_listen, 1);
    HANDLE ears = CreateThread(NULL, 0, listen_thread, NULL, 0, NULL);
    Sleep(300);
    double zero = watch(1500, 4700, 60);
    Sleep(300);
    InterlockedExchange(&g_listen, 0);
    WaitForSingleObject(ears, 3000);
    if (g_ears) {
        printf("    heard %d tones:", g_tones);
        for (int i = 0; i < g_tones; i++) printf(" %.0f", g_loud[i] - zero);
        printf(" ms, made at 2000 3000 4000\n");
        CHECK(g_tones == 3);
        for (int i = 0; i < 3 && i < g_tones; i++) CHECK(fabs(g_loud[i] - zero - 2000 - 1000 * i) < 80);
    }

    printf("stopping\n");
    CHECK(kliq_clip_play(1000, 9000, 640, 640) && news(5000) == KLIQ_CLIP_PICTURE);
    kliq_clip_pause();
    CHECK(!kliq_clip_picture_info(&is));
    while (kliq_next_event(&(KliqEvent){ 0 })) {}
    kliq_clip_want(0, 3000, 640, 640);
    CHECK(news(5000) == KLIQ_CLIP_PICTURE && kliq_clip_picture_info(&is) && take(is) == picture_at(3.0005));
    CHECK(news(300) == 0);
    for (int i = 0; i < 12; i++) { CHECK(kliq_clip_play((uint64_t)i * 500, 9000, 640, 640)); Sleep((DWORD)(40 * (i % 4))); }
    double before = now_ms();
    kliq_clip_close();
    printf("    closed in %.0f ms\n", now_ms() - before);
    CHECK(news(300) == 0 && !kliq_clip_play(0, 1000, 640, 640));
    CHECK(DeleteFileW(L"loud.mp4") && DeleteFileW(L"silent.mp4"));
    printf(g_failed ? "%d failed\n" : "all good\n", g_failed);
    return g_failed != 0;
}
