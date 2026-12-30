// Events, hotkeys, the tray icon, clipboard, dialogs, folders and starting at login.
//
// Hotkeys and the tray belong to a hidden window on a thread of their own, so they keep working
// while the UI thread is busy or shows a dialog. Everything it learns goes through one queue.
#include "kliq_win.h"
#include <aclapi.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <sddl.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wincodec.h>
#include <windowsx.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// Events

#define QUEUE_CAP 64u
static KliqEvent g_queue[QUEUE_CAP];
static uint32_t g_head, g_count;
static SRWLOCK g_mu = SRWLOCK_INIT;

uint64_t kliq_now_ns(void) {
    static LARGE_INTEGER freq;
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    uint64_t f = (uint64_t)freq.QuadPart, n = (uint64_t)t.QuadPart;
    return n / f * 1000000000u + n % f * 1000000000u / f;
}

void kliq_win_push(uint32_t kind, uint32_t id, uint64_t t_ns) {
    AcquireSRWLockExclusive(&g_mu);
    if (g_count < QUEUE_CAP) {
        g_queue[(g_head + g_count) % QUEUE_CAP] = (KliqEvent){ .kind = kind, .id = id, .t_ns = t_ns };
        g_count++;
    }
    ReleaseSRWLockExclusive(&g_mu);
}

uint32_t kliq_next_event(KliqEvent *out) {
    AcquireSRWLockExclusive(&g_mu);
    bool got = g_count > 0 && out;
    if (got) {
        *out = g_queue[g_head];
        g_head = (g_head + 1) % QUEUE_CAP;
        g_count--;
    }
    ReleaseSRWLockExclusive(&g_mu);
    return got ? 1u : 0u;
}

int32_t kliq_wake_fd(void) { return -1; }  // the UI loop looks at the queue on a timer
void kliq_wake_drain(void) {}

// Text

wchar_t *kliq_win_wide(const uint8_t *bytes, size_t len) {
    if (len > INT_MAX) return NULL;
    int n = len == 0 ? 0 : MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)bytes, (int)len, NULL, 0);
    if (len > 0 && n <= 0) return NULL;
    wchar_t *out = malloc(((size_t)n + 1) * sizeof(wchar_t));
    if (!out) return NULL;
    if (n > 0) MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)bytes, (int)len, out, n);
    out[n] = 0;
    return out;
}

wchar_t *kliq_win_wide_path(const uint8_t *bytes, size_t len) {
    wchar_t *out = kliq_win_wide(bytes, len);
    for (wchar_t *p = out; p && *p; p++) if (*p == L'/') *p = L'\\';
    return out;
}

size_t kliq_win_copy_text(const wchar_t *s, uint8_t *out, size_t cap) {
    int n = s ? WideCharToMultiByte(CP_UTF8, 0, s, -1, NULL, 0, NULL, NULL) : 0;
    if (n <= 1) return 0;
    char *tmp = malloc((size_t)n);
    if (!tmp) return 0;
    WideCharToMultiByte(CP_UTF8, 0, s, -1, tmp, n, NULL, NULL);
    size_t len = (size_t)n - 1;
    if (out && len <= cap) memcpy(out, tmp, len);
    free(tmp);
    return len;
}

size_t kliq_win_copy_path(const wchar_t *s, uint8_t *out, size_t cap) {
    size_t n = kliq_win_copy_text(s, out, cap);
    if (out && n <= cap) for (size_t i = 0; i < n; i++) if (out[i] == '\\') out[i] = '/';
    return n;
}

// The hidden window

#define WM_KLIQ_HOTKEY (WM_APP + 1)  // wParam: id, lParam: key | mods << 16, or 0 to clear
#define WM_KLIQ_TRAY (WM_APP + 2)
#define WM_KLIQ_SHOW_TRAY (WM_APP + 3)
#define WM_KLIQ_OPEN (WM_APP + 4)  // from a second Kliq, which then ends
#define WM_KLIQ_RECORDING (WM_APP + 5)  // wParam: paused; lParam: seconds, or -1
#define MENU_BASE 1000u
#define MAX_ITEMS 64u

static HWND g_host;
static UINT g_taskbar_created;
static bool g_tray_on;

typedef enum LineKind { LINE_ITEM, LINE_GROUP, LINE_GROUP_END } LineKind;
typedef struct MenuLine { LineKind kind; uint32_t id; wchar_t text[96]; bool checked; uint8_t *rgba; uint32_t w, h; } MenuLine;
static MenuLine g_menu[MAX_ITEMS];
static uint32_t g_menu_count;

HWND kliq_win_host(void) { return g_host; }

static wchar_t g_tip[64] = L"Kliq";  // on the host thread
static bool g_red, g_paused;

// A red dot in a white ring, which reads on light and dark taskbars. Orange with two bars in a pause.
static HICON red_icon(void) {
    static HICON icons[2];
    if (icons[g_paused]) return icons[g_paused];
    int side = GetSystemMetrics(SM_CXSMICON);
    BITMAPINFO bi = { .bmiHeader = { .biSize = sizeof(BITMAPINFOHEADER), .biWidth = side, .biHeight = -side, .biPlanes = 1, .biBitCount = 32 } };
    uint32_t *px = NULL;
    ICONINFO ii = { .fIcon = TRUE, .hbmColor = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, (void **)&px, NULL, 0), .hbmMask = CreateBitmap(side, side, 1, 1, NULL) };
    if (px && ii.hbmMask) {
        for (int y = 0; y < side; y++) {
            for (int x = 0; x < side; x++) {
                int dx = 2 * x + 1 - side, dy = 2 * y + 1 - side, d = (dx * dx + dy * dy) * 100 / (side * side);
                bool bar = g_paused && abs(dy) * 100 <= 32 * side && abs(dx) * 100 >= 10 * side && abs(dx) * 100 <= 32 * side;
                px[y * side + x] = bar ? 0xffffffffu : d <= 56 ? (g_paused ? 0xffff9500u : 0xffe0312au) : d <= 98 ? 0xffffffffu : 0u;
            }
        }
        icons[g_paused] = CreateIconIndirect(&ii);
    }
    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    if (ii.hbmMask) DeleteObject(ii.hbmMask);
    return icons[g_paused];
}

static bool tray_icon(DWORD what) {
    NOTIFYICONDATAW n = { .cbSize = sizeof n, .hWnd = g_host, .uID = 1, .uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP,
        .uCallbackMessage = WM_KLIQ_TRAY };
    // The icon is the program's own first icon; Windows' stock one stands in should it fail to load.
    n.hIcon = LoadImageW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(1), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED);
    if (!n.hIcon) n.hIcon = LoadIconW(NULL, IDI_APPLICATION);
    if (g_red && red_icon()) n.hIcon = red_icon();
    wcscpy(n.szTip, g_tip);
    if (!Shell_NotifyIconW(what, &n)) return false;
    if (what == NIM_ADD) {
        n.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &n);
    }
    return true;
}

// The line's picture at half its size in points, as menus want it: BGRA with the colours multiplied by alpha.
static HBITMAP menu_picture(const MenuLine *l, UINT dpi) {
    int w = MulDiv((int)l->w, (int)dpi, 192), h = MulDiv((int)l->h, (int)dpi, 192);
    if (!l->rgba || w <= 0 || h <= 0) return NULL;
    BITMAPINFO bi = { .bmiHeader = { .biSize = sizeof(BITMAPINFOHEADER), .biWidth = w, .biHeight = -h, .biPlanes = 1, .biBitCount = 32 } };
    uint8_t *out = NULL;
    HBITMAP bmp = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, (void **)&out, NULL, 0);
    if (!bmp || !out) return bmp;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            // The average of the source pixels this one covers.
            uint32_t x0 = (uint32_t)x * l->w / (uint32_t)w, x1 = ((uint32_t)x + 1) * l->w / (uint32_t)w;
            uint32_t y0 = (uint32_t)y * l->h / (uint32_t)h, y1 = ((uint32_t)y + 1) * l->h / (uint32_t)h;
            if (x1 <= x0) x1 = x0 + 1;
            if (y1 <= y0) y1 = y0 + 1;
            uint32_t sum[4] = { 0 }, n = (x1 - x0) * (y1 - y0);
            for (uint32_t v = y0; v < y1; v++) {
                for (uint32_t u = x0; u < x1; u++) {
                    const uint8_t *p = l->rgba + ((size_t)v * l->w + u) * 4;
                    for (int c = 0; c < 3; c++) sum[c] += p[c] * p[3] / 255u;
                    sum[3] += p[3];
                }
            }
            uint8_t *q = out + ((size_t)y * (size_t)w + (size_t)x) * 4;
            q[0] = (uint8_t)(sum[2] / n);
            q[1] = (uint8_t)(sum[1] / n);
            q[2] = (uint8_t)(sum[0] / n);
            q[3] = (uint8_t)(sum[3] / n);
        }
    }
    return bmp;
}

static void show_menu(int x, int y) {
    HMENU root = CreatePopupMenu(), menu = root;
    HBITMAP pictures[MAX_ITEMS];
    uint32_t drawn = 0;
    if (!root) return;
    UINT dpi = GetDpiForSystem();
    AcquireSRWLockShared(&g_mu);
    for (uint32_t i = 0; i < g_menu_count; i++) {
        const MenuLine *l = &g_menu[i];
        if (l->kind == LINE_GROUP) {
            HMENU sub = CreatePopupMenu();
            if (!sub) continue;
            AppendMenuW(root, MF_POPUP | MF_STRING, (UINT_PTR)sub, l->text);
            menu = sub;
        } else if (l->kind == LINE_GROUP_END) {
            menu = root;
        } else if (!l->text[0]) {
            AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
        } else {
            AppendMenuW(menu, MF_STRING | (l->checked ? MF_CHECKED : 0u) | (l->id == 0 ? MF_GRAYED : 0u), MENU_BASE + l->id, l->text);
            HBITMAP bmp = menu_picture(l, dpi);
            if (!bmp) continue;
            MENUITEMINFOW info = { .cbSize = sizeof info, .fMask = MIIM_BITMAP, .hbmpItem = bmp };
            SetMenuItemInfoW(menu, MENU_BASE + l->id, FALSE, &info);
            pictures[drawn++] = bmp;
        }
    }
    ReleaseSRWLockShared(&g_mu);
    // Without this the menu stays open when the user clicks somewhere else.
    SetForegroundWindow(g_host);
    UINT picked = (UINT)TrackPopupMenuEx(root, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, x, y, g_host, NULL);
    PostMessageW(g_host, WM_NULL, 0, 0);
    DestroyMenu(root);  // and its submenus
    for (uint32_t i = 0; i < drawn; i++) DeleteObject(pictures[i]);
    if (picked > MENU_BASE) kliq_win_push(KLIQ_EVENT_MENU, picked - MENU_BASE, kliq_now_ns());
}

static LRESULT set_hotkey(uint32_t id, uint32_t packed) {
    UnregisterHotKey(g_host, (int)id);
    if (packed == 0) return 1;
    uint32_t key = packed & 0xffffu, mods = packed >> 16;
    UINT vk = key > 0x100u ? VK_F1 + key - 0x101u : key;  // letters and digits are their own codes
    UINT m = MOD_NOREPEAT;
    if (mods & KLIQ_MOD_CMD) m |= MOD_WIN;
    if (mods & KLIQ_MOD_SHIFT) m |= MOD_SHIFT;
    if (mods & KLIQ_MOD_ALT) m |= MOD_ALT;
    if (mods & KLIQ_MOD_CTRL) m |= MOD_CONTROL;
    return RegisterHotKey(g_host, (int)id, m, vk) ? 1 : 0;
}

static LRESULT CALLBACK host_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_HOTKEY: {
        // The message says when the key went down, in milliseconds.
        DWORD waited = GetTickCount() - (DWORD)GetMessageTime();
        kliq_win_push(KLIQ_EVENT_HOTKEY, (uint32_t)wp, kliq_now_ns() - (waited < 10000 ? waited * 1000000ull : 0));
        return 0;
    }
    case WM_KLIQ_HOTKEY: return set_hotkey((uint32_t)wp, (uint32_t)lp);
    case WM_KLIQ_SHOW_TRAY:
        if (!g_tray_on) g_tray_on = tray_icon(NIM_ADD);
        return g_tray_on;
    case WM_KLIQ_RECORDING: {
        int64_t s = (int64_t)lp;
        g_red = s >= 0;
        g_paused = g_red && wp != 0;
        const wchar_t *say = g_paused ? L"Kliq's recording is paused" : L"Kliq is recording";
        if (s < 0) wcscpy(g_tip, L"Kliq");
        else if (s < 3600) swprintf(g_tip, 64, L"%ls: %d:%02d", say, (int)(s / 60), (int)(s % 60));
        else swprintf(g_tip, 64, L"%ls: %d:%02d:%02d", say, (int)(s / 3600), (int)(s / 60 % 60), (int)(s % 60));
        if (g_tray_on) tray_icon(NIM_MODIFY);
        return 0;
    }
    case WM_KLIQ_TRAY: {
        UINT ev = LOWORD(lp);
        if (ev == WM_CONTEXTMENU || ev == NIN_SELECT || ev == NIN_KEYSELECT) show_menu(GET_X_LPARAM(wp), GET_Y_LPARAM(wp));
        return 0;
    }
    case WM_KLIQ_OPEN:
        kliq_win_push(KLIQ_EVENT_OPEN, 0, kliq_now_ns());
        return 0;
    case WM_DISPLAYCHANGE:
        kliq_win_push(KLIQ_EVENT_DISPLAYS, 0, kliq_now_ns());
        return 0;
    case WM_SETTINGCHANGE:
        if (lp && wcscmp((const wchar_t *)lp, L"ImmersiveColorSet") == 0) kliq_win_push(KLIQ_EVENT_LOOK, 0, kliq_now_ns());
        return 0;
    case WM_DESTROY:
        if (g_tray_on) tray_icon(NIM_DELETE);
        PostQuitMessage(0);
        return 0;
    default:
        // Explorer restarted and forgot every tray icon.
        if (g_taskbar_created && msg == g_taskbar_created && g_tray_on) g_tray_on = tray_icon(NIM_ADD);
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

static DWORD WINAPI host_thread(LPVOID ready) {
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    WNDCLASSEXW wc = { .cbSize = sizeof wc, .lpfnWndProc = host_proc, .hInstance = GetModuleHandleW(NULL), .lpszClassName = L"KliqHost" };
    RegisterClassExW(&wc);
    g_taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
    // A hidden top-level window: message-only windows don't get broadcasts such as display changes.
    g_host = CreateWindowExW(WS_EX_TOOLWINDOW, L"KliqHost", L"Kliq host", WS_POPUP, 0, 0, 0, 0, NULL, NULL, wc.hInstance, NULL);
    SetEvent((HANDLE)ready);
    MSG msg;
    while (g_host && GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}

static void remove_tray(void) { if (g_host) SendMessageTimeoutW(g_host, WM_CLOSE, 0, 0, SMTO_ABORTIFHUNG, 1000, NULL); }

int32_t kliq_start(void) {
    if (g_host) return KLIQ_OK;
    // Before any window exists, so that every size and position is in real pixels.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    kliq_win_await_last();
    // A second Kliq would fight the first over the hotkeys, so it only tells the first to open.
    CreateMutexW(NULL, FALSE, L"Local\\app.kliq.Kliq");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND first = FindWindowW(L"KliqHost", NULL);
        if (first) {
            DWORD pid = 0;
            GetWindowThreadProcessId(first, &pid);
            AllowSetForegroundWindow(pid);
            PostMessageW(first, WM_KLIQ_OPEN, 0, 0);
        }
        return KLIQ_ERR_FAILED;
    }
    kliq_win_updated();
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    HANDLE ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    HANDLE thread = ready ? CreateThread(NULL, 0, host_thread, ready, 0, NULL) : NULL;
    if (thread) {
        WaitForSingleObject(ready, 5000);
        CloseHandle(thread);
    }
    if (!g_host) return KLIQ_ERR_FAILED;  // `ready` stays open: a slow thread may still signal it
    CloseHandle(ready);
    atexit(remove_tray);
    return KLIQ_OK;
}

uint32_t kliq_hotkeys_elsewhere(void) { return 0; }

uint32_t kliq_hotkey_set(uint32_t id, uint32_t key, uint32_t mods) {
    bool plain = (key >= 'A' && key <= 'Z') || (key >= '0' && key <= '9');
    if (!g_host || (!plain && (key <= 0x100u || key > 0x100u + 24u))) return 0;
    return SendMessageW(g_host, WM_KLIQ_HOTKEY, id, (LPARAM)(key | mods << 16)) ? 1u : 0u;
}
void kliq_hotkey_clear(uint32_t id) { if (g_host) SendMessageW(g_host, WM_KLIQ_HOTKEY, id, 0); }

uint32_t kliq_tray_show(void) { return g_host && SendMessageW(g_host, WM_KLIQ_SHOW_TRAY, 0, 0) ? 1u : 0u; }

void kliq_tray_recording(int64_t seconds, uint32_t paused) {
    static int64_t shown = -1;
    static uint32_t shown_paused;
    if (seconds < 0) kliq_win_leave_out_own(false);
    if (seconds == shown && paused == shown_paused) return;
    shown = seconds;
    shown_paused = paused;
    if (g_host) PostMessageW(g_host, WM_KLIQ_RECORDING, paused, (LPARAM)seconds);
}

void kliq_tray_reset(void) {
    AcquireSRWLockExclusive(&g_mu);
    for (uint32_t i = 0; i < g_menu_count; i++) free(g_menu[i].rgba);
    g_menu_count = 0;
    ReleaseSRWLockExclusive(&g_mu);
}

static void add_line(MenuLine line) {
    AcquireSRWLockExclusive(&g_mu);
    if (g_menu_count < MAX_ITEMS) g_menu[g_menu_count++] = line;
    ReleaseSRWLockExclusive(&g_mu);
}

void kliq_tray_group(const uint8_t *label, size_t label_len) {
    MenuLine line = { .kind = LINE_GROUP };
    wchar_t *text = kliq_win_wide(label, label_len);
    if (text) _snwprintf(line.text, 95, L"%ls", text);
    free(text);
    add_line(line);
}
void kliq_tray_group_end(void) { add_line((MenuLine){ .kind = LINE_GROUP_END }); }

void kliq_tray_picture(const uint8_t *rgba, size_t len, uint32_t w, uint32_t h) {
    size_t need = (size_t)w * h * 4;
    if (!rgba || need == 0 || len < need) return;
    uint8_t *copy = malloc(need);
    if (!copy) return;
    memcpy(copy, rgba, need);
    AcquireSRWLockExclusive(&g_mu);
    if (g_menu_count > 0 && !g_menu[g_menu_count - 1].rgba) {
        MenuLine *l = &g_menu[g_menu_count - 1];
        l->rgba = copy;
        l->w = w;
        l->h = h;
        copy = NULL;
    }
    ReleaseSRWLockExclusive(&g_mu);
    free(copy);
}

void kliq_tray_item(uint32_t id, const uint8_t *label, size_t label_len, uint32_t key, uint32_t mods, uint32_t checked) {
    wchar_t *text = kliq_win_wide(label, label_len);
    if (!text) return;
    MenuLine line = { .id = id, .checked = checked != 0 };
    if (key == 0) {
        _snwprintf(line.text, 95, L"%ls", text);
    } else {
        // Whatever follows the tab lines up on the right.
        wchar_t name[8];
        if (key > 0x100u) _snwprintf(name, 7, L"F%u", key - 0x100u);
        else _snwprintf(name, 7, L"%lc", (wint_t)key);
        name[7] = 0;
        _snwprintf(line.text, 95, L"%ls\t%ls%ls%ls%ls%ls", text, mods & KLIQ_MOD_CTRL ? L"Ctrl+" : L"", mods & KLIQ_MOD_ALT ? L"Alt+" : L"",
            mods & KLIQ_MOD_SHIFT ? L"Shift+" : L"", mods & KLIQ_MOD_CMD ? L"Win+" : L"", name);
    }
    free(text);
    add_line(line);
}

// Clipboard

static bool open_clipboard(void) {
    // Another program may hold it for a moment.
    for (int i = 0; i < 20; i++) {
        if (OpenClipboard(g_host)) return true;
        Sleep(10);
    }
    return false;
}

static bool put(UINT format, HGLOBAL data) {
    if (data && format && SetClipboardData(format, data)) return true;
    if (data) GlobalFree(data);
    return false;
}

static HGLOBAL global_copy(const void *bytes, size_t len) {
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, len);
    void *p = g ? GlobalLock(g) : NULL;
    if (!p) { if (g) GlobalFree(g); return NULL; }
    memcpy(p, bytes, len);
    GlobalUnlock(g);
    return g;
}

// The PNG as a 32-bit bitmap, for programs that don't read PNG from the clipboard.
static HGLOBAL as_dibv5(const uint8_t *png, size_t len) {
    IWICImagingFactory *wic = NULL;
    IStream *stream = NULL;
    IWICBitmapDecoder *dec = NULL;
    IWICBitmapFrameDecode *frame = NULL;
    IWICBitmapSource *bgra = NULL;
    HGLOBAL out = NULL;
    UINT w = 0, h = 0;
    HGLOBAL src = global_copy(png, len);
    if (src && SUCCEEDED(CreateStreamOnHGlobal(src, TRUE, &stream)) &&
        SUCCEEDED(CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory, (void **)&wic)) &&
        SUCCEEDED(IWICImagingFactory_CreateDecoderFromStream(wic, stream, NULL, WICDecodeMetadataCacheOnDemand, &dec)) &&
        SUCCEEDED(IWICBitmapDecoder_GetFrame(dec, 0, &frame)) &&
        SUCCEEDED(WICConvertBitmapSource(&GUID_WICPixelFormat32bppBGRA, (IWICBitmapSource *)frame, &bgra)) &&
        SUCCEEDED(IWICBitmapSource_GetSize(bgra, &w, &h)) && w > 0 && h > 0 && (uint64_t)w * h < (1u << 28)) {
        size_t bytes = (size_t)w * h * 4;
        out = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(BITMAPV5HEADER) + bytes);
        BITMAPV5HEADER *hd = out ? GlobalLock(out) : NULL;
        if (hd) {
            *hd = (BITMAPV5HEADER){ .bV5Size = sizeof *hd, .bV5Width = (LONG)w, .bV5Height = (LONG)h, .bV5Planes = 1, .bV5BitCount = 32,
                .bV5Compression = BI_BITFIELDS, .bV5SizeImage = (DWORD)bytes, .bV5RedMask = 0xff0000, .bV5GreenMask = 0xff00,
                .bV5BlueMask = 0xff, .bV5AlphaMask = 0xff000000u, .bV5CSType = LCS_sRGB, .bV5Intent = LCS_GM_IMAGES };
            // Bitmaps on the clipboard are expected bottom row first.
            BYTE *px = (BYTE *)(hd + 1);
            bool ok = true;
            for (UINT y = 0; y < h && ok; y++) {
                WICRect row = { 0, (INT)y, (INT)w, 1 };
                ok = SUCCEEDED(IWICBitmapSource_CopyPixels(bgra, &row, w * 4, w * 4, px + (size_t)(h - 1 - y) * w * 4));
            }
            GlobalUnlock(out);
            if (!ok) { GlobalFree(out); out = NULL; }
        }
    }
    if (bgra) IWICBitmapSource_Release(bgra);
    if (frame) IWICBitmapFrameDecode_Release(frame);
    if (dec) IWICBitmapDecoder_Release(dec);
    if (wic) IWICImagingFactory_Release(wic);
    if (stream) IStream_Release(stream);
    else if (src) GlobalFree(src);
    return out;
}

uint32_t kliq_clipboard_png(const uint8_t *png, size_t len) {
    if (!png || len == 0) return 0;
    HGLOBAL dib = as_dibv5(png, len);
    if (!open_clipboard()) { if (dib) GlobalFree(dib); return 0; }
    EmptyClipboard();
    bool ok = put(RegisterClipboardFormatW(L"PNG"), global_copy(png, len));
    ok = put(CF_DIBV5, dib) && ok;
    CloseClipboard();
    return ok ? 1u : 0u;
}


uint32_t kliq_clipboard_text(const uint8_t *text, size_t len) {
    wchar_t *w = kliq_win_wide(text, len);
    if (!w) return 0;
    HGLOBAL data = global_copy(w, (wcslen(w) + 1) * sizeof(wchar_t));
    free(w);
    if (!open_clipboard()) { if (data) GlobalFree(data); return 0; }
    EmptyClipboard();
    bool ok = put(CF_UNICODETEXT, data);
    CloseClipboard();
    return ok ? 1u : 0u;
}

uint32_t kliq_clipboard_file(const uint8_t *path, size_t len) {
    wchar_t *w = kliq_win_wide_path(path, len);
    if (!w || GetFileAttributesW(w) == INVALID_FILE_ATTRIBUTES) { free(w); return 0; }
    // The list of files ends with an empty name.
    size_t chars = wcslen(w) + 2;
    HGLOBAL data = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DROPFILES) + chars * sizeof(wchar_t));
    DROPFILES *drop = data ? GlobalLock(data) : NULL;
    if (drop) {
        *drop = (DROPFILES){ .pFiles = sizeof *drop, .fWide = TRUE };
        memcpy(drop + 1, w, (chars - 1) * sizeof(wchar_t));
        GlobalUnlock(data);
    }
    free(w);
    if (!drop || !open_clipboard()) { if (data) GlobalFree(data); return 0; }
    EmptyClipboard();
    bool ok = put(CF_HDROP, data);
    CloseClipboard();
    return ok ? 1u : 0u;
}

// Dialogs and folders

static void start_in(IFileDialog *dlg, const uint8_t *dir, size_t dir_len) {
    wchar_t *path = kliq_win_wide_path(dir, dir_len);
    IShellItem *item = NULL;
    if (path && path[0] && SUCCEEDED(SHCreateItemFromParsingName(path, NULL, &IID_IShellItem, (void **)&item))) {
        IFileDialog_SetFolder(dlg, item);
        IShellItem_Release(item);
    }
    free(path);
}

static size_t run_dialog(IFileDialog *dlg, uint8_t *out, size_t cap) {
    size_t n = 0;
    IShellItem *item = NULL;
    PWSTR path = NULL;
    if (SUCCEEDED(IFileDialog_Show(dlg, GetActiveWindow())) && SUCCEEDED(IFileDialog_GetResult(dlg, &item)) &&
        SUCCEEDED(IShellItem_GetDisplayName(item, SIGDN_FILESYSPATH, &path))) n = kliq_win_copy_path(path, out, cap);
    if (path) CoTaskMemFree(path);
    if (item) IShellItem_Release(item);
    IFileDialog_Release(dlg);
    return n;
}

size_t kliq_save_dialog(const uint8_t *name, size_t name_len, const uint8_t *dir, size_t dir_len, uint8_t *out, size_t cap) {
    IFileDialog *dlg = NULL;
    if (FAILED(CoCreateInstance(&CLSID_FileSaveDialog, NULL, CLSCTX_INPROC_SERVER, &IID_IFileDialog, (void **)&dlg))) return 0;
    static const COMDLG_FILTERSPEC types[] = { { L"PNG", L"*.png" }, { L"JPEG", L"*.jpg;*.jpeg" } };
    IFileDialog_SetFileTypes(dlg, 2, types);
    wchar_t *file = kliq_win_wide(name, name_len);
    if (file) {
        const wchar_t *dot = wcsrchr(file, L'.');
        bool png = !dot || _wcsicmp(dot, L".png") == 0;
        IFileDialog_SetFileTypeIndex(dlg, png ? 1 : 2);
        IFileDialog_SetDefaultExtension(dlg, png ? L"png" : L"jpg");
        IFileDialog_SetFileName(dlg, file);
        free(file);
    }
    start_in(dlg, dir, dir_len);
    return run_dialog(dlg, out, cap);
}

size_t kliq_folder_dialog(const uint8_t *dir, size_t dir_len, uint8_t *out, size_t cap) {
    IFileDialog *dlg = NULL;
    if (FAILED(CoCreateInstance(&CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER, &IID_IFileDialog, (void **)&dlg))) return 0;
    FILEOPENDIALOGOPTIONS opts = 0;
    IFileDialog_GetOptions(dlg, &opts);
    IFileDialog_SetOptions(dlg, opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    start_in(dlg, dir, dir_len);
    return run_dialog(dlg, out, cap);
}

void kliq_reveal(const uint8_t *path, size_t len) {
    wchar_t *w = kliq_win_wide_path(path, len);
    PIDLIST_ABSOLUTE id = NULL;
    DWORD kind = w ? GetFileAttributesW(w) : INVALID_FILE_ATTRIBUTES;
    if (kind != INVALID_FILE_ATTRIBUTES && (kind & FILE_ATTRIBUTE_DIRECTORY)) {
        ShellExecuteW(NULL, L"open", w, NULL, NULL, SW_SHOWNORMAL);
    } else if (w && SUCCEEDED(SHParseDisplayName(w, NULL, &id, 0, NULL))) {
        SHOpenFolderAndSelectItems(id, 0, NULL, 0);
        CoTaskMemFree(id);
    }
    free(w);
}

static size_t folder(const KNOWNFOLDERID *which, uint8_t *out, size_t cap) {
    PWSTR base = NULL;
    wchar_t path[MAX_PATH * 2];
    size_t n = 0;
    if (SUCCEEDED(SHGetKnownFolderPath(which, KF_FLAG_DEFAULT, NULL, &base)) && wcslen(base) + 6 < MAX_PATH * 2) {
        wcscpy(path, base);
        wcscat(path, L"\\Kliq");
        n = kliq_win_copy_path(path, out, cap);
    }
    CoTaskMemFree(base);
    return n;
}
uint32_t kliq_lock_folder(const uint8_t *path, size_t len) {
    wchar_t *folder_path = kliq_win_wide_path(path, len), *sid = NULL, rights[256];
    union { TOKEN_USER user; uint8_t room[256]; } me;
    HANDLE token = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    PACL acl = NULL;
    BOOL there = FALSE, usual = FALSE, ok = FALSE;
    DWORD n = 0;
    if (folder_path && OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) && GetTokenInformation(token, TokenUser, &me, sizeof me, &n)
        && ConvertSidToStringSidW(me.user.User.Sid, &sid)) {
        // Protected, so nothing comes from the folder above; all inside takes over just these two.
        _snwprintf(rights, 255, L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;%ls)", sid);
        rights[255] = 0;
        ok = ConvertStringSecurityDescriptorToSecurityDescriptorW(rights, SDDL_REVISION_1, &sd, NULL)
            && GetSecurityDescriptorDacl(sd, &there, &acl, &usual) && there
            && SetNamedSecurityInfoW(folder_path, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, NULL, NULL, acl, NULL) == ERROR_SUCCESS;
    }
    if (sd) LocalFree(sd);
    if (sid) LocalFree(sid);
    if (token) CloseHandle(token);
    free(folder_path);
    return ok;
}

size_t kliq_config_dir(uint8_t *out, size_t cap) { return folder(&FOLDERID_RoamingAppData, out, cap); }
size_t kliq_pictures_dir(uint8_t *out, size_t cap) { return folder(&FOLDERID_Pictures, out, cap); }

size_t kliq_file_stamp(uint8_t *out, size_t cap) {
    char buf[64];
    SYSTEMTIME t;
    GetLocalTime(&t);
    int n = snprintf(buf, sizeof buf, "%04u-%02u-%02u at %02u.%02u.%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    if (n <= 0) return 0;
    if (out && (size_t)n <= cap) memcpy(out, buf, (size_t)n);
    return (size_t)n;
}

size_t kliq_time_text(uint64_t ms, uint8_t *out, size_t cap) {
    ULARGE_INTEGER ticks = { .QuadPart = ms * 10000u + 116444736000000000u };  // from 1970 to 1601, in 100 ns
    FILETIME ft = { ticks.LowPart, ticks.HighPart };
    SYSTEMTIME utc, t, now;
    wchar_t day[64] = L"", hour[64] = L"", all[130];
    if (!FileTimeToSystemTime(&ft, &utc) || !SystemTimeToTzSpecificLocalTime(NULL, &utc, &t)) return 0;
    GetLocalTime(&now);
    GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, &t, NULL, hour, 64);
    bool today = t.wYear == now.wYear && t.wMonth == now.wMonth && t.wDay == now.wDay;
    if (!today) GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, DATE_SHORTDATE, &t, NULL, day, 64, NULL);
    _snwprintf(all, 129, L"%ls%ls%ls", day, today ? L"" : L" ", hour);
    all[129] = 0;
    return kliq_win_copy_text(all, out, cap);
}

static bool local_time(uint64_t ms, SYSTEMTIME *out) {
    ULARGE_INTEGER ticks = { .QuadPart = ms * 10000u + 116444736000000000u };
    FILETIME ft = { ticks.LowPart, ticks.HighPart };
    SYSTEMTIME utc;
    return FileTimeToSystemTime(&ft, &utc) && SystemTimeToTzSpecificLocalTime(NULL, &utc, out);
}

static bool same_day(const SYSTEMTIME *a, const SYSTEMTIME *b) { return a->wYear == b->wYear && a->wMonth == b->wMonth && a->wDay == b->wDay; }

size_t kliq_day_text(uint64_t ms, uint8_t *out, size_t cap) {
    SYSTEMTIME t, now, before;
    wchar_t day[96] = L"";
    if (!local_time(ms, &t)) return 0;
    GetLocalTime(&now);
    // Noon less a day is yesterday, also when the clocks change.
    now.wHour = 12;
    FILETIME ft;
    if (!SystemTimeToFileTime(&now, &ft)) return 0;
    ULARGE_INTEGER ticks = { .LowPart = ft.dwLowDateTime, .HighPart = ft.dwHighDateTime };
    ticks.QuadPart -= 864000000000u;
    ft = (FILETIME){ ticks.LowPart, ticks.HighPart };
    if (same_day(&t, &now)) return kliq_win_copy_text(L"Today", out, cap);
    if (FileTimeToSystemTime(&ft, &before) && same_day(&t, &before)) return kliq_win_copy_text(L"Yesterday", out, cap);
    GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &t, L"ddd, MMM d", day, 96, NULL);
    return kliq_win_copy_text(day, out, cap);
}

size_t kliq_clock_text(uint64_t ms, uint8_t *out, size_t cap) {
    SYSTEMTIME t;
    wchar_t hour[64] = L"";
    if (!local_time(ms, &t)) return 0;
    GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, &t, NULL, hour, 64);
    return kliq_win_copy_text(hour, out, cap);
}

// Login item and appearance, both in the user's own part of the registry

static const wchar_t *RUN_KEY = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";

uint32_t kliq_login_item(void) {
    return RegGetValueW(HKEY_CURRENT_USER, RUN_KEY, L"Kliq", RRF_RT_REG_SZ, NULL, NULL, NULL) == ERROR_SUCCESS;
}

uint32_t kliq_login_item_set(uint32_t on) {
    if (!on) {
        LSTATUS gone = RegDeleteKeyValueW(HKEY_CURRENT_USER, RUN_KEY, L"Kliq");
        return gone == ERROR_SUCCESS || gone == ERROR_FILE_NOT_FOUND;
    }
    wchar_t cmd[1024] = L"\"";
    DWORD n = GetModuleFileNameW(NULL, cmd + 1, 1000);
    if (n == 0 || n >= 1000) return 0;
    wcscat(cmd, L"\"");
    return RegSetKeyValueW(HKEY_CURRENT_USER, RUN_KEY, L"Kliq", REG_SZ, cmd, (DWORD)((wcslen(cmd) + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}

uint32_t kliq_dark(void) {
    DWORD light = 1, size = sizeof light;
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme",
        RRF_RT_REG_DWORD, NULL, &light, &size);
    return light == 0;
}

// Windows

typedef struct Find { const wchar_t *title; HWND hwnd; } Find;
static BOOL CALLBACK same_title(HWND hwnd, LPARAM ctx) {
    Find *f = (Find *)ctx;
    wchar_t title[128] = L"";
    GetWindowTextW(hwnd, title, 128);
    if (wcscmp(title, f->title) != 0) return TRUE;
    f->hwnd = hwnd;
    return FALSE;
}

static HWND titled(const uint8_t *title, size_t len) {
    wchar_t *want = kliq_win_wide(title, len);
    Find f = { .title = want };
    if (want) EnumThreadWindows(GetCurrentThreadId(), same_title, (LPARAM)&f);
    free(want);
    return f.hwnd;
}

// Windows lets a program bring its window to the front only right after the user has touched that
// program. That isn't so when the timer ends, or when someone goes on typing after the shortcut.
// Once the hidden window is in front, Kliq may bring any of its own there.
static void take_front(void) {
    HWND front = GetForegroundWindow();
    DWORD pid = 0, thread = front ? GetWindowThreadProcessId(front, &pid) : 0;
    if (pid == GetCurrentProcessId() || (SetForegroundWindow(g_host) && GetForegroundWindow() == g_host)) return;
    // Windows sharing their input may do it at any time. One that hangs would hang Kliq too.
    if (!thread || IsHungAppWindow(front) || !AttachThreadInput(GetCurrentThreadId(), thread, TRUE)) return;
    SetForegroundWindow(g_host);
    AttachThreadInput(GetCurrentThreadId(), thread, FALSE);
}

uint32_t kliq_window_keyboard(const uint8_t *title, size_t len) {
    HWND hwnd = titled(title, len);
    return hwnd && GetForegroundWindow() == hwnd && GetFocus() == hwnd;
}

uint32_t kliq_window_overlay(const uint8_t *title, size_t len) {
    HWND hwnd = titled(title, len);
    if (!hwnd) return 0;
    take_front();
    // No opening animation, rounded corners or shadow: the overlay has to look like the screen.
    BOOL off = TRUE;
    DwmSetWindowAttribute(hwnd, 3 /* DWMWA_TRANSITIONS_FORCEDISABLED */, &off, sizeof off);
    DWORD square = 1;  // DWMWCP_DONOTROUND
    DwmSetWindowAttribute(hwnd, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &square, sizeof square);
    SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    return 1;
}

uint32_t kliq_window_panel(const uint8_t *title, size_t len) {
    if (!kliq_window_overlay(title, len)) return 0;
    // It is on the screen already, so nothing else gives it the keyboard.
    HWND hwnd = titled(title, len);
    SetForegroundWindow(hwnd);
    SetFocus(hwnd);
    return 1;
}

static BOOL CALLBACK first_visible(HWND hwnd, LPARAM ctx) {
    if (!IsWindowVisible(hwnd) || GetWindow(hwnd, GW_OWNER)) return TRUE;
    *(HWND *)ctx = hwnd;
    return FALSE;
}
void kliq_app_listed(uint32_t on) { (void)on; }  // the taskbar lists windows, not programs
void kliq_app_activate(void) {
    HWND hwnd = NULL;
    EnumThreadWindows(GetCurrentThreadId(), first_visible, (LPARAM)&hwnd);
    if (hwnd) SetForegroundWindow(hwnd);
}

// Dragging a file out. SHDoDragDrop runs until the drop and draws the file's own picture.
uint32_t kliq_drag_file(const uint8_t *path, size_t len) {
    static bool ole;
    HWND hwnd = GetCapture() ? GetCapture() : GetActiveWindow();
    int button = GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON;  // the keys are the physical ones
    if (!hwnd || !(GetAsyncKeyState(button) & 0x8000)) return 0;
    if (!ole) ole = SUCCEEDED(OleInitialize(NULL));
    wchar_t *w = kliq_win_wide_path(path, len);
    IShellItem *item = NULL;
    IDataObject *data = NULL;
    HRESULT done = E_FAIL;
    if (ole && w && SUCCEEDED(SHCreateItemFromParsingName(w, NULL, &IID_IShellItem, (void **)&item)) &&
        SUCCEEDED(IShellItem_BindToHandler(item, NULL, &BHID_DataObject, &IID_IDataObject, (void **)&data))) {
        DWORD effect = DROPEFFECT_NONE;
        done = SHDoDragDrop(hwnd, data, NULL, DROPEFFECT_COPY, &effect);
        // The drag swallowed the release, and the window still believes the button is down.
        POINT p;
        GetCursorPos(&p);
        ScreenToClient(hwnd, &p);
        PostMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(p.x, p.y));
    }
    if (data) IDataObject_Release(data);
    if (item) IShellItem_Release(item);
    free(w);
    return SUCCEEDED(done) ? 1u : 0u;
}

// Scrolling other apps

// Pixels the pointer may wander before the user is taken to want it back.
#define POINTER_SLACK 60
static POINT g_scroll_at;

uint32_t kliq_scroll_access(void) { return KLIQ_SCROLL_READY; }
void kliq_scroll_ask(void) {}

void kliq_scroll_begin(uint32_t display, uint32_t x, uint32_t y) {
    RECT px;
    if (!kliq_win_monitor(display, &px)) return;
    g_scroll_at = (POINT){ px.left + (LONG)x, px.top + (LONG)y };
    SetCursorPos(g_scroll_at.x, g_scroll_at.y);
}

uint32_t kliq_scroll(int32_t dx, int32_t dy) {
    POINT p;
    if (!GetCursorPos(&p) || abs(p.x - g_scroll_at.x) > POINTER_SLACK || abs(p.y - g_scroll_at.y) > POINTER_SLACK) return 0;
    // A notch of the wheel is about a hundred pixels. Back is positive, but right is too.
    INPUT in[2] = { 0 };
    UINT n = 0;
    if (dy != 0) in[n++] = (INPUT){ .type = INPUT_MOUSE, .mi = { .dwFlags = MOUSEEVENTF_WHEEL, .mouseData = (DWORD)(-dy * WHEEL_DELTA / 100) } };
    if (dx != 0) in[n++] = (INPUT){ .type = INPUT_MOUSE, .mi = { .dwFlags = MOUSEEVENTF_HWHEEL, .mouseData = (DWORD)(dx * WHEEL_DELTA / 100) } };
    return n == 0 || SendInput(n, in, sizeof in[0]) == n ? 1u : 0u;
}
