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
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>

#define OCR_DEFAULT_MAX_DIM 2600u  // used only when the engine doesn't say
#define OCR_MAX_SOURCE_DIM 16384u
#define OCR_WAIT_MS 30000u
#define OCR_MIN(a, b) ((a) < (b) ? (a) : (b))
#define OCR_MAX(a, b) ((a) > (b) ? (a) : (b))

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

// Places are pixels of the whole picture; x1 and y1 are just outside.
typedef struct OcrBox { int x0, y0, x1, y1; } OcrBox;
// over: `at` with what other looks at the same word saw of it. cut: a part's edge may go through it.
typedef struct OcrWord { wchar_t *text; OcrBox at, over; bool cut; } OcrWord;
typedef struct OcrLine { OcrWord *words; size_t count, cap; wchar_t *text; } OcrLine;  // text: as the engine gave it
typedef struct OcrLines { OcrLine *at; size_t count, cap; } OcrLines;

typedef struct OcrJob { uint32_t ticket, w, h, exact; uint8_t *rgba; } OcrJob;
// What is given to the engine at once: `box` of the picture, each `k` by `k` pixels as one.
typedef struct OcrPart { OcrBox box; int k; } OcrPart;

static bool ocr_room(void **at, size_t *cap, size_t count, size_t size) {
    if (count < *cap) return true;
    size_t more = *cap ? *cap * 2 : 16;
    void *grown = realloc(*at, more * size);
    if (!grown) return false;
    *at = grown;
    *cap = more;
    return true;
}

static bool ocr_add_word(OcrLine *line, OcrWord word) {
    if (!ocr_room((void **)&line->words, &line->cap, line->count, sizeof word)) return false;
    line->words[line->count++] = word;
    return true;
}

static bool ocr_add_line(OcrLines *all, OcrLine line) {
    if (!ocr_room((void **)&all->at, &all->cap, all->count, sizeof line)) return false;
    all->at[all->count++] = line;
    return true;
}

static void ocr_free_line(OcrLine *line) {
    for (size_t i = 0; i < line->count; i++) free(line->words[i].text);
    free(line->words);
    free(line->text);
    *line = (OcrLine){ 0 };
}

static void ocr_free_lines(OcrLines *all) {
    for (size_t i = 0; i < all->count; i++) ocr_free_line(&all->at[i]);
    free(all->at);
    *all = (OcrLines){ 0 };
}

// A copy of what is in `raw`, which is let go; without its white space if so asked.
static wchar_t *ocr_take_string(HSTRING raw, bool solid) {
    UINT32 n = 0, kept = 0;
    const wchar_t *s = WindowsGetStringRawBuffer(raw, &n);
    wchar_t *out = malloc(((size_t)n + 1) * sizeof(wchar_t));
    for (UINT32 i = 0; out && i < n; i++) if (!solid || !iswspace(s[i])) out[kept++] = s[i];
    if (out) out[kept] = 0;
    WindowsDeleteString(raw);
    return out;
}

// The usual colour in a box, channel by channel, which is the paper: letters fill less than half.
static void ocr_paper(const OcrJob *job, OcrBox b, int paper[3]) {
    uint32_t count[3][256] = { 0 }, half = (uint32_t)(b.x1 - b.x0) * (uint32_t)(b.y1 - b.y0) / 2;
    for (int y = b.y0; y < b.y1; y++) {
        const uint8_t *q = job->rgba + ((size_t)y * job->w + b.x0) * 4;
        for (int x = b.x0; x < b.x1; x++, q += 4) for (int c = 0; c < 3; c++) count[c][q[c]]++;
    }
    for (int c = 0; c < 3; c++) {
        uint32_t seen = 0;
        int v = 0;
        while (v < 255 && (seen += count[c][v]) <= half) v++;
        paper[c] = v;
    }
}

static bool ocr_ink(const OcrJob *job, int x0, int y0, int x1, int y1, const int paper[3]) {
    for (int y = y0; y < y1; y++) {
        const uint8_t *q = job->rgba + ((size_t)y * job->w + x0) * 4;
        for (int x = x0; x < x1; x++, q += 4) for (int c = 0; c < 3; c++) if (abs(q[c] - paper[c]) > 20) return true;
    }
    return false;
}

// Moves each side outwards for as long as there is ink, over gaps as small as those between letters,
// but by half a line's height at most. Too large does no harm; too small would show a part of what
// the box is meant to cover. False when nothing of the box is in the picture.
static bool ocr_whole_word(const OcrJob *job, OcrBox *box) {
    int w = (int)job->w, h = (int)job->h, paper[3];
    OcrBox b = { OCR_MAX(0, box->x0), OCR_MAX(0, box->y0), OCR_MIN(w, box->x1), OCR_MIN(h, box->y1) };
    if (b.x0 >= b.x1 || b.y0 >= b.y1) return false;
    int side = OCR_MIN(b.x1 - b.x0, b.y1 - b.y0), reach = OCR_MAX(3, side / 2), gap = OCR_MAX(2, side / 10);
    OcrBox most = { OCR_MAX(0, b.x0 - reach), OCR_MAX(0, b.y0 - reach), OCR_MIN(w, b.x1 + reach), OCR_MIN(h, b.y1 + reach) };
    ocr_paper(job, b, paper);
    for (int turn = 0; turn < 2; turn++) {
        for (int x = b.x0 - 1; x >= most.x0 && x >= b.x0 - gap; x--) if (ocr_ink(job, x, b.y0, x + 1, b.y1, paper)) b.x0 = x;
        for (int x = b.x1; x < most.x1 && x < b.x1 + gap; x++) if (ocr_ink(job, x, b.y0, x + 1, b.y1, paper)) b.x1 = x + 1;
        for (int y = b.y0 - 1; y >= most.y0 && y >= b.y0 - gap; y--) if (ocr_ink(job, b.x0, y, b.x1, y + 1, paper)) b.y0 = y;
        for (int y = b.y1; y < most.y1 && y < b.y1 + gap; y++) if (ocr_ink(job, b.x0, y, b.x1, y + 1, paper)) b.y1 = y + 1;
    }
    // One more for the faint rim of the letters.
    *box = (OcrBox){ OCR_MAX(0, b.x0 - 1), OCR_MAX(0, b.y0 - 1), OCR_MIN(w, b.x1 + 1), OCR_MIN(h, b.y1 + 1) };
    return true;
}

// How far the engine turned the part before it measured the words, in radians.
static double ocr_angle(__x_ABI_CWindows_CMedia_COcr_CIOcrResult *result) {
    __FIReference_1_double *angle = NULL;
    double degrees = 0;
    if (FAILED(result->lpVtbl->get_TextAngle(result, &angle)) || !angle) return 0;
    if (FAILED(angle->lpVtbl->get_Value(angle, &degrees)) || !isfinite(degrees)) degrees = 0;
    angle->lpVtbl->Release(angle);
    return degrees * 3.14159265358979323846 / 180;
}

// From the engine's box to the picture. With an angle, its places are those in the part turned back
// around its centre, so the corners are turned the way the text is, which is clockwise.
static OcrBox ocr_place(const OcrPart *part, __x_ABI_CWindows_CFoundation_CRect r, double angle) {
    double cx = (part->box.x1 - part->box.x0) / part->k / 2.0, cy = (part->box.y1 - part->box.y0) / part->k / 2.0;
    double x0 = INFINITY, y0 = INFINITY, x1 = -INFINITY, y1 = -INFINITY;
    for (int i = 0; i < 4; i++) {
        double dx = r.X + (i & 1 ? r.Width : 0) - cx, dy = r.Y + (i & 2 ? r.Height : 0) - cy;
        double x = angle == 0 ? cx + dx : cx + dx * cos(angle) - dy * sin(angle);
        double y = angle == 0 ? cy + dy : cy + dx * sin(angle) + dy * cos(angle);
        x0 = fmin(x0, x); y0 = fmin(y0, y); x1 = fmax(x1, x); y1 = fmax(y1, y);
    }
    return (OcrBox){ part->box.x0 + (int)floor(x0 * part->k), part->box.y0 + (int)floor(y0 * part->k),
                     part->box.x0 + (int)ceil(x1 * part->k), part->box.y0 + (int)ceil(y1 * part->k) };
}

static void ocr_words(const OcrJob *job, const OcrPart *part, double angle, __x_ABI_CWindows_CMedia_COcr_CIOcrLine *from, OcrLine *line) {
    __FIVectorView_1_Windows__CMedia__COcr__COcrWord *words = NULL;
    if (FAILED(from->lpVtbl->get_Words(from, &words)) || !words) return;
    UINT32 count = 0;
    words->lpVtbl->get_Size(words, &count);
    for (UINT32 i = 0; i < count; i++) {
        __x_ABI_CWindows_CMedia_COcr_CIOcrWord *one = NULL;
        __x_ABI_CWindows_CFoundation_CRect r = { 0 };
        HSTRING raw = NULL;
        if (FAILED(words->lpVtbl->GetAt(words, i, &one)) || !one) continue;
        if (SUCCEEDED(one->lpVtbl->get_BoundingRect(one, &r)) && SUCCEEDED(one->lpVtbl->get_Text(one, &raw)) && raw) {
            OcrWord word = { .text = ocr_take_string(raw, true), .at = ocr_place(part, r, angle) };
            int edge = OCR_MAX(3 * part->k, (word.at.y1 - word.at.y0) / 4);
            const OcrBox *b = &part->box;
            word.cut = (b->x0 > 0 && word.at.x0 < b->x0 + edge) || (b->x1 < (int)job->w && word.at.x1 > b->x1 - edge)
                || (b->y0 > 0 && word.at.y0 < b->y0 + edge) || (b->y1 < (int)job->h && word.at.y1 > b->y1 - edge);
            bool inside = ocr_whole_word(job, &word.at);
            word.over = word.at;
            if (!word.text || !word.text[0] || !inside || !ocr_add_word(line, word)) free(word.text);
        }
        one->lpVtbl->Release(one);
    }
    words->lpVtbl->Release(words);
}

static void ocr_lines(const OcrJob *job, const OcrPart *part, __x_ABI_CWindows_CMedia_COcr_CIOcrResult *result, OcrLines *all) {
    __FIVectorView_1_Windows__CMedia__COcr__COcrLine *lines = NULL;
    if (FAILED(result->lpVtbl->get_Lines(result, &lines)) || !lines) return;
    double angle = ocr_angle(result);
    UINT32 count = 0;
    lines->lpVtbl->get_Size(lines, &count);
    for (UINT32 i = 0; i < count; i++) {
        __x_ABI_CWindows_CMedia_COcr_CIOcrLine *from = NULL;
        HSTRING raw = NULL;
        if (FAILED(lines->lpVtbl->GetAt(lines, i, &from)) || !from) continue;
        if (SUCCEEDED(from->lpVtbl->get_Text(from, &raw)) && raw) {
            OcrLine line = { .text = ocr_take_string(raw, false) };
            ocr_words(job, part, angle, from, &line);
            if (!ocr_add_line(all, line)) ocr_free_line(&line);
        }
        from->lpVtbl->Release(from);
    }
    lines->lpVtbl->Release(lines);
}

// The part as opaque BGRA, averaged down by its whole factor.
static uint8_t *ocr_bgra(const OcrJob *job, const OcrPart *part, uint32_t *w, uint32_t *h) {
    uint32_t k = (uint32_t)part->k;
    *w = (uint32_t)(part->box.x1 - part->box.x0) / k;
    *h = (uint32_t)(part->box.y1 - part->box.y0) / k;
    if (*w == 0 || *h == 0) return NULL;
    uint8_t *out = malloc((size_t)*w * *h * 4);
    for (uint32_t y = 0; out && y < *h; y++) {
        for (uint32_t x = 0; x < *w; x++) {
            uint32_t sum[3] = { 0, 0, 0 };
            for (uint32_t j = 0; j < k; j++) {
                const uint8_t *p = job->rgba + (((size_t)part->box.y0 + y * k + j) * job->w + part->box.x0 + (size_t)x * k) * 4;
                for (uint32_t i = 0; i < k; i++, p += 4) for (int c = 0; c < 3; c++) sum[c] += p[c];
            }
            uint8_t *q = out + ((size_t)y * *w + x) * 4;
            for (int c = 0; c < 3; c++) q[2 - c] = (uint8_t)(sum[c] / (k * k));
            q[3] = 255;
        }
    }
    return out;
}

static OcrLines ocr_read_part(const OcrJob *job, const OcrPart *part, __x_ABI_CWindows_CMedia_COcr_CIOcrEngine *engine) {
    OcrLines found = { 0 };
    uint32_t w = 0, h = 0;
    uint8_t *pixels = ocr_bgra(job, part, &w, &h);
    __x_ABI_CWindows_CGraphics_CImaging_CISoftwareBitmap *bitmap = ocr_software_bitmap(pixels, w, h);
    free(pixels);
    if (!bitmap) return found;
    __FIAsyncOperation_1_Windows__CMedia__COcr__COcrResult *op = NULL;
    if (SUCCEEDED(engine->lpVtbl->RecognizeAsync(engine, bitmap, &op)) && op) {
        __x_ABI_CWindows_CMedia_COcr_CIOcrResult *result = NULL;
        if (SUCCEEDED(ocr_wait_operation(op, &result)) && result) {
            ocr_lines(job, part, result, &found);
            result->lpVtbl->Release(result);
        }
        op->lpVtbl->Release(op);
    }
    bitmap->lpVtbl->Release(bitmap);
    return found;
}

static int64_t ocr_shared(OcrBox a, OcrBox b) {
    int w = OCR_MIN(a.x1, b.x1) - OCR_MAX(a.x0, b.x0), h = OCR_MIN(a.y1, b.y1) - OCR_MAX(a.y0, b.y0);
    return w > 0 && h > 0 ? (int64_t)w * h : 0;
}

// Whether half of a word or more lies under the words of a line.
static bool ocr_under(const OcrWord *word, const OcrLine *line, bool also_cut) {
    int64_t area = 0;
    for (size_t i = 0; i < line->count; i++) {
        if (also_cut || !line->words[i].cut) area += ocr_shared(word->at, line->words[i].at);
    }
    return area * 2 >= (int64_t)(word->at.x1 - word->at.x0) * (word->at.y1 - word->at.y0);
}

// Drops the words of `line` that `other` has too, or only those among them that were cut. The word
// that stays covers the one that goes too, so that nothing either part showed is left out.
static bool ocr_drop(OcrLine *line, OcrLine *other, bool only_cut) {
    size_t kept = 0, had = line->count;
    for (size_t i = 0; i < had; i++) {
        OcrWord w = line->words[i], *best = NULL;
        if ((only_cut && !w.cut) || !ocr_under(&w, other, !only_cut)) {
            line->words[kept++] = w;
            continue;
        }
        int64_t most = 0;
        for (size_t j = 0; j < other->count; j++) {
            OcrWord *k = &other->words[j];
            int64_t area = only_cut && k->cut ? 0 : ocr_shared(w.at, k->at);
            if (area > most) { most = area; best = k; }
        }
        if (best) best->over = (OcrBox){ OCR_MIN(best->over.x0, w.over.x0), OCR_MIN(best->over.y0, w.over.y0),
                                         OCR_MAX(best->over.x1, w.over.x1), OCR_MAX(best->over.y1, w.over.y1) };
        free(w.text);
    }
    line->count = kept;
    return kept < had;
}

// Adds what one part shows to what the parts before it did. A word that both have is kept once, from
// the part that shows it whole; a word that only one of them has always stays.
static void ocr_add_part(OcrLines *all, OcrLines *part) {
    size_t before = all->count;
    for (size_t n = 0; n < part->count; n++) {
        OcrLine *line = &part->at[n];
        for (size_t i = 0; i < before && line->count > 0; i++) {
            OcrLine *old = &all->at[i];
            bool same = ocr_drop(old, line, true);
            same |= ocr_drop(line, old, false);
            if (!same) continue;
            // The rest of a line that is there already goes to its place in it.
            size_t moved = 0;
            while (moved < line->count && ocr_add_word(old, line->words[moved])) moved++;
            memmove(line->words, line->words + moved, (line->count - moved) * sizeof *line->words);
            line->count -= moved;
            for (size_t j = 1; j < old->count; j++) {
                OcrWord w = old->words[j];
                size_t to = j;
                for (; to > 0 && old->words[to - 1].at.x0 > w.at.x0; to--) old->words[to] = old->words[to - 1];
                old->words[to] = w;
            }
        }
        if (line->count > 0 && ocr_add_line(all, *line)) *line = (OcrLine){ 0 };
    }
    ocr_free_lines(part);
}

// The engine refuses pictures above its size, and shrinking those makes small text unreadable. Read
// exactly, a large picture is taken in parts at full size, which overlap by more than a line's
// height, and sideways by more than most long words.
#define OCR_PART 2600
#define OCR_OVER_X 800
#define OCR_OVER_Y 200

static int ocr_parts(int size, int part, int over) { return size <= part ? 1 : (size - over + part - over - 1) / (part - over); }

static void ocr_read(const OcrJob *job, OcrLines *all) {
    uint32_t max_dim = OCR_DEFAULT_MAX_DIM;
    __x_ABI_CWindows_CMedia_COcr_CIOcrEngine *engine = ocr_engine_open(&max_dim);
    if (!engine) return;
    int w = (int)job->w, h = (int)job->h, most = (int)max_dim;
    if (job->exact) {
        int side = OCR_MIN(most, OCR_PART), over_x = OCR_MIN(OCR_OVER_X, side / 3), over_y = OCR_MIN(OCR_OVER_Y, side / 4);
        int across = ocr_parts(w, side, over_x), down = ocr_parts(h, side, over_y);
        for (int i = 0; i < across * down; i++) {
            int x = i % across * (side - over_x), y = i / across * (side - over_y);
            OcrPart part = { { x, y, OCR_MIN(w, x + side), OCR_MIN(h, y + side) }, 1 };
            OcrLines found = ocr_read_part(job, &part, engine);
            ocr_add_part(all, &found);
        }
    } else {
        OcrPart part = { { 0, 0, w, h }, (OCR_MAX(w, h) + most - 1) / most };
        *all = ocr_read_part(job, &part, engine);
    }
    engine->lpVtbl->Release(engine);
}

// Handing over. The calls that read a result don't say whose, so the next one waits until the last has
// been read and the UI thread has moved on, or for ten seconds when nobody wants it.
#define OCR_SETTLE_MS 250u
#define OCR_UNREAD_MS 10000u
static SRWLOCK g_ocr_mu = SRWLOCK_INIT;
static wchar_t *g_ocr_text, *g_ocr_rows;
static bool g_ocr_waiting;  // a result is there that hasn't been read
static ULONGLONG g_ocr_shown_at, g_ocr_read_at;
static uint32_t g_ocr_ticket;

static void ocr_hand_over(uint32_t ticket, wchar_t *text, wchar_t *rows) {
    for (;;) {
        AcquireSRWLockExclusive(&g_ocr_mu);
        ULONGLONG now = GetTickCount64();
        bool settled = g_ocr_read_at == 0 || now - g_ocr_read_at >= OCR_SETTLE_MS;
        if (g_ocr_waiting ? now - g_ocr_shown_at >= OCR_UNREAD_MS : settled) break;
        ReleaseSRWLockExclusive(&g_ocr_mu);
        Sleep(20u);
    }
    free(g_ocr_text);
    free(g_ocr_rows);
    g_ocr_text = text;
    g_ocr_rows = rows;
    g_ocr_waiting = true;
    g_ocr_shown_at = GetTickCount64();
    kliq_win_push(KLIQ_EVENT_OCR, ticket, kliq_now_ns());
    ReleaseSRWLockExclusive(&g_ocr_mu);
}

static size_t ocr_copy(wchar_t **s, uint8_t *out, size_t cap) {
    AcquireSRWLockExclusive(&g_ocr_mu);
    size_t n = kliq_win_copy_text(*s, out, cap);
    if (n <= cap) g_ocr_waiting = false;
    g_ocr_read_at = GetTickCount64();
    ReleaseSRWLockExclusive(&g_ocr_mu);
    return n;
}

static void ocr_write(const OcrJob *job, const OcrLines *all, OcrText *text, OcrText *rows) {
    size_t number = 0;
    for (size_t i = 0; i < all->count; i++) {
        const OcrLine *line = &all->at[i];
        if (job->exact && line->count == 0) continue;
        if (number > 0) ocr_append(text, L"\n", 1);
        if (!job->exact && line->text) ocr_append(text, line->text, wcslen(line->text));
        for (size_t j = 0; j < line->count; j++) {
            const OcrWord *w = &line->words[j];
            wchar_t place[96];
            int n = swprintf(place, 96, L"%zu %d %d %d %d ", number, w->over.x0, w->over.y0, w->over.x1 - w->over.x0, w->over.y1 - w->over.y0);
            ocr_append(rows, place, (size_t)n);
            ocr_append(rows, w->text, wcslen(w->text));
            ocr_append(rows, L"\n", 1);
            if (!job->exact) continue;
            if (j > 0) ocr_append(text, L" ", 1);
            ocr_append(text, w->text, wcslen(w->text));
        }
        number++;
    }
}

static DWORD WINAPI ocr_thread(LPVOID param) {
    OcrJob *job = param;
    OcrLines all = { 0 };
    OcrText text = { 0 }, rows = { 0 };
    if (SUCCEEDED(RoInitialize(RO_INIT_MULTITHREADED))) {
        ocr_read(job, &all);
        RoUninitialize();
    }
    ocr_write(job, &all, &text, &rows);
    ocr_free_lines(&all);
    uint32_t ticket = job->ticket;
    free(job->rgba);
    free(job);
    ocr_hand_over(ticket, text.s, rows.s);
    return 0;
}

uint32_t kliq_ocr_start(const uint8_t *rgba, size_t len, uint32_t w, uint32_t h, uint32_t exact) {
    if (!rgba || w == 0 || h == 0 || w > INT32_MAX / 2 || h > INT32_MAX / 2 || len < (size_t)w * h * 4) return 0;
    OcrJob *job = calloc(1, sizeof *job);
    if (!job) return 0;
    *job = (OcrJob){ .ticket = ++g_ocr_ticket, .w = w, .h = h, .exact = exact, .rgba = malloc((size_t)w * h * 4) };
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

size_t kliq_ocr_text(uint8_t *out, size_t cap) { return ocr_copy(&g_ocr_text, out, cap); }

size_t kliq_ocr_words(uint8_t *out, size_t cap) { return ocr_copy(&g_ocr_rows, out, cap); }
