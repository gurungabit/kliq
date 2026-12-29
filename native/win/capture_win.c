// Displays, windows and screen capture through GDI. Every coordinate from Windows is in physical
// pixels, because the process is per-monitor DPI aware (kliq_start sets that).
#include "kliq_win.h"
#include <dwmapi.h>
#include <shellapi.h>
#include <shellscalingapi.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef PW_RENDERFULLCONTENT
#define PW_RENDERFULLCONTENT 0x00000002
#endif
#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

#define MAX_FRAMES 16u

typedef struct Monitor {
    uint32_t id;
    RECT px;
    float scale;
    bool primary;
} Monitor;

typedef struct Frame {
    uint32_t display, w, h;
    uint8_t *rgba;
} Frame;
static Frame g_frames[MAX_FRAMES];
static uint32_t g_frame_count;

// Monitor handles change; the device name stays the same while the monitor is attached.
static uint32_t name_id(const wchar_t *name) {
    uint32_t h = 2166136261u;
    for (; *name; name++) h = (h ^ (uint32_t)*name) * 16777619u;
    return h ? h : 1u;
}

typedef struct MonitorList { Monitor items[MAX_FRAMES]; uint32_t count; } MonitorList;

static BOOL CALLBACK add_monitor(HMONITOR mon, HDC dc, LPRECT rc, LPARAM ctx) {
    (void)dc;
    (void)rc;
    MonitorList *list = (MonitorList *)ctx;
    MONITORINFOEXW mi = { .cbSize = sizeof mi };
    if (list->count >= MAX_FRAMES || !GetMonitorInfoW(mon, (MONITORINFO *)&mi)) return TRUE;
    UINT dx = 96, dy = 96;
    if (FAILED(GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dx, &dy)) || dx == 0) dx = 96;
    list->items[list->count++] = (Monitor){
        .id = name_id(mi.szDevice),
        .px = mi.rcMonitor,
        .scale = (float)dx / 96.0f,
        .primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0,
    };
    return TRUE;
}

// The primary display comes first, as on the other platforms.
static MonitorList monitors(void) {
    MonitorList list = { 0 };
    EnumDisplayMonitors(NULL, NULL, add_monitor, (LPARAM)&list);
    for (uint32_t i = 1; i < list.count; i++) {
        if (!list.items[i].primary) continue;
        Monitor first = list.items[0];
        list.items[0] = list.items[i];
        list.items[i] = first;
    }
    return list;
}

bool kliq_win_monitor(uint32_t id, RECT *px) {
    MonitorList list = monitors();
    for (uint32_t i = 0; i < list.count; i++) {
        if (list.items[i].id != id) continue;
        *px = list.items[i].px;
        return true;
    }
    return false;
}

// Displays keep their physical corner and only their extent is scaled, which is the convention
// of the UI toolkit's window origins on Windows.
size_t kliq_displays(KliqDisplay *out, size_t cap) {
    MonitorList list = monitors();
    POINT mouse = { 0, 0 };
    GetCursorPos(&mouse);
    for (uint32_t i = 0; i < list.count && i < cap; i++) {
        const Monitor *m = &list.items[i];
        LONG w = m->px.right - m->px.left, h = m->px.bottom - m->px.top;
        out[i] = (KliqDisplay){
            .id = m->id,
            .flags = (m->primary ? KLIQ_DISPLAY_PRIMARY : 0u) | (PtInRect(&m->px, mouse) ? KLIQ_DISPLAY_POINTER : 0u),
            .x = (float)m->px.left,
            .y = (float)m->px.top,
            .w = (float)w / m->scale,
            .h = (float)h / m->scale,
            .panel_x = (float)m->px.left,
            .panel_y = (float)m->px.top,
            .scale = m->scale,
            .px_w = (uint32_t)w,
            .px_h = (uint32_t)h,
        };
    }
    return list.count;
}

// The visible frame of a window: GetWindowRect alone includes an invisible resize border.
bool kliq_win_window_rect(HWND hwnd, RECT *r) {
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, r, sizeof *r))) return true;
    return GetWindowRect(hwnd, r) != FALSE;
}

typedef struct WindowList { KliqWindow *out; size_t cap, count; MonitorList mons; } WindowList;

static BOOL CALLBACK add_window(HWND hwnd, LPARAM ctx) {
    WindowList *list = (WindowList *)ctx;
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return TRUE;
    // Click-through windows and the desktop itself aren't what someone points at.
    if (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TRANSPARENT) return TRUE;
    wchar_t cls[64] = L"";
    GetClassNameW(hwnd, cls, 64);
    if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0) return TRUE;
    DWORD cloaked = 0;
    DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof cloaked);
    RECT r;
    if (cloaked != 0 || !kliq_win_window_rect(hwnd, &r) || r.right - r.left < 40 || r.bottom - r.top < 40) return TRUE;
    // The monitor holding the window's centre decides which scale applies.
    POINT mid = { (r.left + r.right) / 2, (r.top + r.bottom) / 2 };
    const Monitor *m = NULL;
    for (uint32_t i = 0; i < list->mons.count; i++) if (PtInRect(&list->mons.items[i].px, mid)) m = &list->mons.items[i];
    if (!m) return TRUE;
    if (list->count < list->cap) {
        list->out[list->count] = (KliqWindow){
            .id = (uint64_t)(uintptr_t)hwnd,
            .x = (float)m->px.left + (float)(r.left - m->px.left) / m->scale,
            .y = (float)m->px.top + (float)(r.top - m->px.top) / m->scale,
            .w = (float)(r.right - r.left) / m->scale,
            .h = (float)(r.bottom - r.top) / m->scale,
        };
    }
    list->count++;
    return TRUE;
}

size_t kliq_windows(KliqWindow *out, size_t cap) {
    WindowList list = { .out = out, .cap = cap, .mons = monitors() };
    EnumWindows(add_window, (LPARAM)&list);  // front to back
    return list.count;
}

uint32_t kliq_see_through(void) { return 1; }
void kliq_leave_out(const uint8_t *title, size_t len) { (void)title; (void)len; }

// Windows has no permission for this.
uint32_t kliq_capture_allowed(void) { return 1; }
void kliq_capture_request(void) {}
void kliq_capture_open_settings(void) {}

// A top-down 32-bit bitmap GDI can draw into.
typedef struct Canvas { HDC dc; HBITMAP bmp; HGDIOBJ old; uint8_t *bgra; int w, h; } Canvas;

static bool canvas_open(Canvas *c, int w, int h) {
    *c = (Canvas){ .w = w, .h = h };
    if (w <= 0 || h <= 0) return false;
    BITMAPINFO bi = { .bmiHeader = {
        .biSize = sizeof(BITMAPINFOHEADER), .biWidth = w, .biHeight = -h, .biPlanes = 1, .biBitCount = 32, .biCompression = BI_RGB } };
    c->dc = CreateCompatibleDC(NULL);
    if (!c->dc) return false;
    c->bmp = CreateDIBSection(c->dc, &bi, DIB_RGB_COLORS, (void **)&c->bgra, NULL, 0);
    if (!c->bmp) { DeleteDC(c->dc); c->dc = NULL; return false; }
    c->old = SelectObject(c->dc, c->bmp);
    return true;
}

static void canvas_close(Canvas *c) {
    if (!c->dc) return;
    SelectObject(c->dc, c->old);
    DeleteObject(c->bmp);
    DeleteDC(c->dc);
    c->dc = NULL;
}

// GDI leaves the alpha byte undefined, so it is set to opaque here.
static void copy_rgba(const Canvas *c, int x, int y, int w, int h, uint8_t *out) {
    for (int row = 0; row < h; row++) {
        const uint8_t *src = c->bgra + ((size_t)(y + row) * (size_t)c->w + (size_t)x) * 4;
        uint8_t *dst = out + (size_t)row * (size_t)w * 4;
        for (int i = 0; i < w; i++, src += 4, dst += 4) {
            dst[0] = src[2];
            dst[1] = src[1];
            dst[2] = src[0];
            dst[3] = 255;
        }
    }
}

static bool grab(Canvas *c, RECT r) {
    if (!canvas_open(c, r.right - r.left, r.bottom - r.top)) return false;
    HDC screen = GetDC(NULL);
    bool ok = screen && BitBlt(c->dc, 0, 0, c->w, c->h, screen, r.left, r.top, SRCCOPY | CAPTUREBLT);
    if (screen) ReleaseDC(NULL, screen);
    GdiFlush();
    if (!ok) canvas_close(c);
    return ok;
}

static bool add_frame(const Canvas *c, uint32_t display, int x, int y, int w, int h) {
    uint8_t *rgba = malloc((size_t)w * (size_t)h * 4);
    if (!rgba) return false;
    copy_rgba(c, x, y, w, h, rgba);
    g_frames[g_frame_count++] = (Frame){ .display = display, .w = (uint32_t)w, .h = (uint32_t)h, .rgba = rgba };
    return true;
}

void kliq_frames_release(void) {
    for (uint32_t i = 0; i < g_frame_count; i++) free(g_frames[i].rgba);
    g_frame_count = 0;
}

// Kliq's own windows are left out of scrolling captures and recordings, and put back for normal captures.
typedef struct Affinity { DWORD want; bool changed; } Affinity;
static BOOL CALLBACK set_affinity(HWND hwnd, LPARAM ctx) {
    Affinity *a = (Affinity *)ctx;
    DWORD now = 0;
    if (!IsWindowVisible(hwnd) || !GetWindowDisplayAffinity(hwnd, &now) || now == a->want) return TRUE;
    if (SetWindowDisplayAffinity(hwnd, a->want)) a->changed = true;
    return TRUE;
}
static bool g_leave_out;
static void hide_own_windows(bool hide) {
    hide = hide || g_leave_out;  // a screenshot during a recording must not put them in the video
    Affinity a = { .want = hide ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE };
    EnumThreadWindows(GetCurrentThreadId(), set_affinity, (LPARAM)&a);
    if (a.changed) DwmFlush();  // the change shows up with the next composed frame
}

// Runs before a window of this thread handles a message, so a new one is left out before it shows.
static LRESULT CALLBACK before_message(int code, WPARAM wp, LPARAM lp) {
    const CWPSTRUCT *m = (const CWPSTRUCT *)lp;
    bool shows = code >= 0 && ((m->message == WM_SHOWWINDOW && m->wParam) || (m->message == WM_WINDOWPOSCHANGING && (((const WINDOWPOS *)m->lParam)->flags & SWP_SHOWWINDOW)));
    if (shows && GetAncestor(m->hwnd, GA_ROOT) == m->hwnd) SetWindowDisplayAffinity(m->hwnd, WDA_EXCLUDEFROMCAPTURE);
    return CallNextHookEx(NULL, code, wp, lp);
}

void kliq_win_leave_out_own(bool on) {
    static HHOOK hook;
    if (on && !hook) hook = SetWindowsHookExW(WH_CALLWNDPROC, before_message, NULL, GetCurrentThreadId());
    if (!on && hook) { UnhookWindowsHookEx(hook); hook = NULL; }
    g_leave_out = on;
    hide_own_windows(on);
}

int32_t kliq_capture(void) {
    kliq_frames_release();
    hide_own_windows(false);
    MonitorList list = monitors();
    if (list.count == 0) return KLIQ_ERR_FAILED;
    RECT all = list.items[0].px;
    for (uint32_t i = 1; i < list.count; i++) UnionRect(&all, &all, &list.items[i].px);
    // One copy of the whole desktop, so the displays belong to the same moment.
    Canvas c;
    if (!grab(&c, all)) return KLIQ_ERR_FAILED;
    for (uint32_t i = 0; i < list.count; i++) {
        RECT r = list.items[i].px;
        if (!add_frame(&c, list.items[i].id, r.left - all.left, r.top - all.top, r.right - r.left, r.bottom - r.top)) break;
    }
    canvas_close(&c);
    return g_frame_count > 0 ? (int32_t)g_frame_count : KLIQ_ERR_FAILED;
}

int32_t kliq_capture_window(uint64_t id) {
    kliq_frames_release();
    HWND hwnd = (HWND)(uintptr_t)id;
    RECT outer, seen;
    if (!IsWindow(hwnd) || !GetWindowRect(hwnd, &outer) || !kliq_win_window_rect(hwnd, &seen)) return KLIQ_ERR_FAILED;
    if (!IntersectRect(&seen, &seen, &outer)) return KLIQ_ERR_FAILED;
    Canvas c;
    if (!canvas_open(&c, outer.right - outer.left, outer.bottom - outer.top)) return KLIQ_ERR_FAILED;
    bool ok = PrintWindow(hwnd, c.dc, PW_RENDERFULLCONTENT) != FALSE;
    GdiFlush();
    ok = ok && add_frame(&c, 0, seen.left - outer.left, seen.top - outer.top, seen.right - seen.left, seen.bottom - seen.top);
    canvas_close(&c);
    return ok ? 1 : KLIQ_ERR_FAILED;
}

uint32_t kliq_frame_info(uint32_t index, KliqFrame *out) {
    if (index >= g_frame_count || !out) return 0;
    *out = (KliqFrame){ .display = g_frames[index].display, .px_w = g_frames[index].w, .px_h = g_frames[index].h };
    return 1;
}

size_t kliq_frame_copy(uint32_t index, uint8_t *out, size_t cap) {
    if (index >= g_frame_count) return 0;
    size_t need = (size_t)g_frames[index].w * g_frames[index].h * 4;
    if (out && cap >= need) memcpy(out, g_frames[index].rgba, need);
    return need;
}

int32_t kliq_capture_area(uint32_t display, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint8_t *out, size_t cap) {
    if (!out || w == 0 || h == 0 || w > 65535 || h > 65535 || cap < (size_t)w * h * 4) return KLIQ_ERR_FAILED;
    hide_own_windows(true);
    MonitorList list = monitors();
    for (uint32_t i = 0; i < list.count; i++) {
        if (list.items[i].id != display) continue;
        LONG left = list.items[i].px.left + (LONG)x, top = list.items[i].px.top + (LONG)y;
        Canvas c;
        if (!grab(&c, (RECT){ left, top, left + (LONG)w, top + (LONG)h })) return KLIQ_ERR_FAILED;
        copy_rgba(&c, 0, 0, (int)w, (int)h, out);
        canvas_close(&c);
        return KLIQ_OK;
    }
    return KLIQ_ERR_FAILED;
}
