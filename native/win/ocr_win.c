// Text recognition with the engine built into Windows (Windows.Media.Ocr), through its raw WinRT
// interface, since there is no C projection. Runs on a thread of its own.
//
// The WinRT parts are adapted from Switchblade, libs/switchblade_host/win/ocr_win.c at commit
// eb0dbc139ea8078896e4154e3a2c0eee7c6b66f1. MIT License, Copyright (c) 2026 Anomaly; the full
// notice is in THIRD-PARTY.md.
#include "kliq_win.h"
#include <objbase.h>
#include <roapi.h>
#include <winstring.h>
#include <asyncinfo.h>
#include <windows.foundation.h>
#include <windows.globalization.h>
#include <windows.graphics.imaging.h>
#include <windows.media.ocr.h>
#include <windows.storage.streams.h>
#include <stdlib.h>
#include <string.h>

#define OCR_DEFAULT_MAX_DIM 2600u  // used only when the engine doesn't say
#define OCR_MAX_SOURCE_DIM 16384u
#define OCR_WAIT_MS 30000u

// WinRT C headers only declare parameterized IIDs; define the ones this file activates or queries.
// (The literal GUIDs are the MIDL_INTERFACE values in windows.media.ocr.h and friends.)
static const GUID k_iid_ocr_engine_statics = {
    0x5bffa85a, 0x3384, 0x3540, { 0x99, 0x40, 0x69, 0x91, 0x20, 0xd4, 0x28, 0xa8 }
};
static const GUID k_iid_software_bitmap_statics = {
    0xdf0385db, 0x672f, 0x4a9d, { 0x80, 0x6e, 0xc2, 0x44, 0x2f, 0x34, 0x3e, 0x86 }
};
static const GUID k_iid_buffer_factory = {
    0x71af914d, 0xc10f, 0x484b, { 0xbc, 0x50, 0x14, 0xbc, 0x62, 0x3b, 0x3a, 0x27 }
};
static const GUID k_iid_buffer_byte_access = {
    0x905a0fef, 0xbc53, 0x11df, { 0x8c, 0x49, 0x00, 0x1e, 0x4f, 0xc6, 0x86, 0xda }
};
static const GUID k_iid_async_info = {
    0x00000036, 0x0000, 0x0000, { 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46 }
};


// IBufferByteAccess is C++-only in robuffer.h; its ABI is one IUnknown slot plus Buffer().
typedef struct OcrBufferByteAccess OcrBufferByteAccess;
typedef struct OcrBufferByteAccessVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(OcrBufferByteAccess *This, REFIID riid, void **ppvObject);
    ULONG (STDMETHODCALLTYPE *AddRef)(OcrBufferByteAccess *This);
    ULONG (STDMETHODCALLTYPE *Release)(OcrBufferByteAccess *This);
    HRESULT (STDMETHODCALLTYPE *Buffer)(OcrBufferByteAccess *This, BYTE **value);
} OcrBufferByteAccessVtbl;
struct OcrBufferByteAccess {
    const OcrBufferByteAccessVtbl *lpVtbl;
};

static void *ocr_activate(const wchar_t *runtime_class, const GUID *iid) {
    if (!runtime_class || !iid) return NULL;
    HSTRING cls = NULL;
    if (FAILED(WindowsCreateString(runtime_class, (UINT32)wcslen(runtime_class), &cls))) return NULL;
    void *factory = NULL;
    HRESULT hr = RoGetActivationFactory(cls, iid, &factory);
    WindowsDeleteString(cls);
    return SUCCEEDED(hr) ? factory : NULL;
}

static __x_ABI_CWindows_CMedia_COcr_CIOcrEngine *ocr_engine_open(uint32_t *max_dim) {
    if (max_dim) *max_dim = OCR_DEFAULT_MAX_DIM;
    __x_ABI_CWindows_CMedia_COcr_CIOcrEngineStatics *statics =
        (__x_ABI_CWindows_CMedia_COcr_CIOcrEngineStatics *)ocr_activate(
            RuntimeClass_Windows_Media_Ocr_OcrEngine, &k_iid_ocr_engine_statics);
    if (!statics) return NULL;
    if (max_dim) {
        UINT32 dim = 0u;
        if (SUCCEEDED(statics->lpVtbl->get_MaxImageDimension(statics, &dim)) &&
            dim > 0u && dim <= OCR_MAX_SOURCE_DIM) {
            *max_dim = (uint32_t)dim;
        }
    }
    __x_ABI_CWindows_CMedia_COcr_CIOcrEngine *engine = NULL;
    (void)statics->lpVtbl->TryCreateFromUserProfileLanguages(statics, &engine);
    if (!engine) {
        // Fall back to the first installed OCR language when the user profile has none.
        __FIVectorView_1_Windows__CGlobalization__CLanguage *langs = NULL;
        if (SUCCEEDED(statics->lpVtbl->get_AvailableRecognizerLanguages(statics, &langs)) && langs) {
            UINT32 count = 0u;
            if (SUCCEEDED(langs->lpVtbl->get_Size(langs, &count))) {
                for (UINT32 i = 0u; i < count && !engine; i++) {
                    __x_ABI_CWindows_CGlobalization_CILanguage *lang = NULL;
                    if (SUCCEEDED(langs->lpVtbl->GetAt(langs, i, &lang)) && lang) {
                        __x_ABI_CWindows_CMedia_COcr_CIOcrEngine *fallback = NULL;
                        (void)statics->lpVtbl->TryCreateFromLanguage(statics, lang, &fallback);
                        engine = fallback;
                        lang->lpVtbl->Release(lang);
                    }
                }
            }
            langs->lpVtbl->Release(langs);
        }
    }
    statics->lpVtbl->Release(statics);
    return engine;
}


static __x_ABI_CWindows_CGraphics_CImaging_CISoftwareBitmap *ocr_software_bitmap(
    const uint8_t *pixels, uint32_t w, uint32_t h) {
    if (!pixels || w == 0u || h == 0u) return NULL;
    uint64_t n64 = (uint64_t)w * (uint64_t)h * 4u;
    if (n64 == 0u || n64 > UINT32_MAX) return NULL;
    __x_ABI_CWindows_CGraphics_CImaging_CISoftwareBitmapStatics *statics =
        (__x_ABI_CWindows_CGraphics_CImaging_CISoftwareBitmapStatics *)ocr_activate(
            RuntimeClass_Windows_Graphics_Imaging_SoftwareBitmap, &k_iid_software_bitmap_statics);
    if (!statics) return NULL;
    __x_ABI_CWindows_CStorage_CStreams_CIBufferFactory *factory =
        (__x_ABI_CWindows_CStorage_CStreams_CIBufferFactory *)ocr_activate(
            RuntimeClass_Windows_Storage_Streams_Buffer, &k_iid_buffer_factory);
    if (!factory) {
        statics->lpVtbl->Release(statics);
        return NULL;
    }
    __x_ABI_CWindows_CStorage_CStreams_CIBuffer *buffer = NULL;
    __x_ABI_CWindows_CGraphics_CImaging_CISoftwareBitmap *bitmap = NULL;
    OcrBufferByteAccess *access = NULL;
    if (SUCCEEDED(factory->lpVtbl->Create(factory, (UINT32)n64, &buffer)) && buffer) {
        BYTE *dst = NULL;
        if (SUCCEEDED(buffer->lpVtbl->put_Length(buffer, (UINT32)n64)) &&
            SUCCEEDED(buffer->lpVtbl->QueryInterface(buffer, &k_iid_buffer_byte_access, (void **)&access)) &&
            access) {
            if (SUCCEEDED(access->lpVtbl->Buffer(access, &dst)) && dst) {
                memcpy(dst, pixels, (size_t)n64);
                (void)statics->lpVtbl->CreateCopyFromBuffer(
                    statics, buffer, BitmapPixelFormat_Bgra8, (INT32)w, (INT32)h, &bitmap);
            }
        }
    }
    if (access) access->lpVtbl->Release(access);
    if (buffer) buffer->lpVtbl->Release(buffer);
    factory->lpVtbl->Release(factory);
    statics->lpVtbl->Release(statics);
    return bitmap;
}

// Waits on IAsyncInfo without a completion delegate; the worker thread is dedicated to OCR.
static HRESULT ocr_wait_operation(__FIAsyncOperation_1_Windows__CMedia__COcr__COcrResult *op,
                                  __x_ABI_CWindows_CMedia_COcr_CIOcrResult **out) {
    if (!op || !out) return E_POINTER;
    *out = NULL;
    IAsyncInfo *info = NULL;
    HRESULT hr = op->lpVtbl->QueryInterface(op, &k_iid_async_info, (void **)&info);
    if (FAILED(hr) || !info) return FAILED(hr) ? hr : E_NOINTERFACE;
    ULONGLONG deadline = GetTickCount64() + (ULONGLONG)OCR_WAIT_MS;
    for (;;) {
        AsyncStatus status = Started;
        hr = info->lpVtbl->get_Status(info, &status);
        if (FAILED(hr) || status != Started) break;
        if (GetTickCount64() >= deadline) {
            (void)info->lpVtbl->Cancel(info);
            hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
            break;
        }
        Sleep(5u);
    }
    info->lpVtbl->Release(info);
    if (FAILED(hr)) return hr;
    return op->lpVtbl->GetResults(op, out);
}

// Text gathered line by line; the caller frees it.
typedef struct OcrText { wchar_t *s; size_t len, cap; } OcrText;

static bool ocr_append(OcrText *t, const wchar_t *s, size_t n) {
    if (t->len + n + 1 > t->cap) {
        size_t cap = (t->len + n + 1) * 2;
        wchar_t *grown = realloc(t->s, cap * sizeof(wchar_t));
        if (!grown) return false;
        t->s = grown;
        t->cap = cap;
    }
    memcpy(t->s + t->len, s, n * sizeof(wchar_t));
    t->len += n;
    t->s[t->len] = 0;
    return true;
}

static void ocr_lines(__x_ABI_CWindows_CMedia_COcr_CIOcrResult *result, OcrText *text) {
    __FIVectorView_1_Windows__CMedia__COcr__COcrLine *lines = NULL;
    if (FAILED(result->lpVtbl->get_Lines(result, &lines)) || !lines) return;
    UINT32 count = 0;
    lines->lpVtbl->get_Size(lines, &count);
    for (UINT32 i = 0; i < count; i++) {
        __x_ABI_CWindows_CMedia_COcr_CIOcrLine *line = NULL;
        HSTRING raw = NULL;
        if (FAILED(lines->lpVtbl->GetAt(lines, i, &line)) || !line) continue;
        if (SUCCEEDED(line->lpVtbl->get_Text(line, &raw)) && raw) {
            UINT32 n = 0;
            const wchar_t *s = WindowsGetStringRawBuffer(raw, &n);
            if (text->len > 0) ocr_append(text, L"\n", 1);
            ocr_append(text, s, n);
            WindowsDeleteString(raw);
        }
        line->lpVtbl->Release(line);
    }
    lines->lpVtbl->Release(lines);
}

typedef struct OcrJob { uint32_t ticket, w, h; uint8_t *rgba; } OcrJob;
static SRWLOCK g_ocr_mu = SRWLOCK_INIT;
static wchar_t *g_ocr_text;
static uint32_t g_ocr_ticket;

// The picture as opaque BGRA, averaged down by a whole factor when the engine can't take its size.
static uint8_t *ocr_bgra(const OcrJob *job, uint32_t max_dim, uint32_t *w, uint32_t *h) {
    uint32_t longest = job->w > job->h ? job->w : job->h;
    uint32_t k = (longest + max_dim - 1) / max_dim;
    *w = job->w / k;
    *h = job->h / k;
    if (*w == 0 || *h == 0) return NULL;
    uint8_t *out = malloc((size_t)*w * *h * 4);
    for (uint32_t y = 0; out && y < *h; y++) {
        for (uint32_t x = 0; x < *w; x++) {
            uint32_t sum[3] = { 0, 0, 0 };
            for (uint32_t j = 0; j < k; j++) {
                const uint8_t *p = job->rgba + ((size_t)(y * k + j) * job->w + (size_t)x * k) * 4;
                for (uint32_t i = 0; i < k; i++, p += 4) for (int c = 0; c < 3; c++) sum[c] += p[c];
            }
            uint8_t *q = out + ((size_t)y * *w + x) * 4;
            for (int c = 0; c < 3; c++) q[2 - c] = (uint8_t)(sum[c] / (k * k));
            q[3] = 255;
        }
    }
    return out;
}

static void ocr_read(const OcrJob *job, OcrText *text) {
    uint32_t max_dim = OCR_DEFAULT_MAX_DIM, w = 0, h = 0;
    __x_ABI_CWindows_CMedia_COcr_CIOcrEngine *engine = ocr_engine_open(&max_dim);
    if (!engine) return;
    uint8_t *pixels = ocr_bgra(job, max_dim, &w, &h);
    __x_ABI_CWindows_CGraphics_CImaging_CISoftwareBitmap *bitmap = ocr_software_bitmap(pixels, w, h);
    free(pixels);
    if (bitmap) {
        __FIAsyncOperation_1_Windows__CMedia__COcr__COcrResult *op = NULL;
        if (SUCCEEDED(engine->lpVtbl->RecognizeAsync(engine, bitmap, &op)) && op) {
            __x_ABI_CWindows_CMedia_COcr_CIOcrResult *result = NULL;
            if (SUCCEEDED(ocr_wait_operation(op, &result)) && result) {
                ocr_lines(result, text);
                result->lpVtbl->Release(result);
            }
            op->lpVtbl->Release(op);
        }
        bitmap->lpVtbl->Release(bitmap);
    }
    engine->lpVtbl->Release(engine);
}

static DWORD WINAPI ocr_thread(LPVOID param) {
    OcrJob *job = param;
    OcrText text = { 0 };
    if (SUCCEEDED(RoInitialize(RO_INIT_MULTITHREADED))) {
        ocr_read(job, &text);
        RoUninitialize();
    }
    AcquireSRWLockExclusive(&g_ocr_mu);
    free(g_ocr_text);
    g_ocr_text = text.s;
    ReleaseSRWLockExclusive(&g_ocr_mu);
    kliq_win_push(KLIQ_EVENT_OCR, job->ticket, kliq_now_ns());
    free(job->rgba);
    free(job);
    return 0;
}

uint32_t kliq_ocr_start(const uint8_t *rgba, size_t len, uint32_t w, uint32_t h, uint32_t exact) {
    if (!rgba || w == 0 || h == 0 || len < (size_t)w * h * 4) return 0;
    OcrJob *job = calloc(1, sizeof *job);
    if (!job) return 0;
    *job = (OcrJob){ .ticket = ++g_ocr_ticket, .w = w, .h = h, .rgba = malloc((size_t)w * h * 4) };
    if (job->rgba) {
        memcpy(job->rgba, rgba, (size_t)w * h * 4);
        uint32_t ticket = job->ticket;
        HANDLE thread = CreateThread(NULL, 0, ocr_thread, job, 0, NULL);
        if (thread) {
            CloseHandle(thread);
            return ticket;
        }
    }
    free(job->rgba);
    free(job);
    return 0;
}

size_t kliq_ocr_text(uint8_t *out, size_t cap) {
    AcquireSRWLockShared(&g_ocr_mu);
    size_t n = kliq_win_copy_text(g_ocr_text, out, cap);
    ReleaseSRWLockShared(&g_ocr_mu);
    return n;
}

size_t kliq_ocr_words(uint8_t *out, size_t cap) { return 0; }  // to be written
