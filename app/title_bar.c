// The one touch of Kliq's own title bars that the UI toolkit has no Blood call for. It is here and
// not in kliq_native because only the app is linked with the toolkit.
#include <stddef.h>
#include <stdint.h>

#ifdef _WIN32
#include <windows.h>

// From the toolkit's win/ui_win.h.
void *blood_win_hwnd_for_host(uint64_t host);
uint32_t blood_win_set_titlebar(void *hwnd, float height_pt, uint32_t flags, const float *client_rects_xywh, uint32_t rect_count);
#define TITLE_BAR_H 36.0f  // BLOOD_WIN_TITLEBAR_DEFAULT_HEIGHT_PT

uint32_t kliq_bar_buttons(uint64_t host, const float *xywh, size_t len) {
    void *hwnd = blood_win_hwnd_for_host(host);
    return hwnd ? blood_win_set_titlebar(hwnd, TITLE_BAR_H, 0, xywh, (uint32_t)(len / 4)) : 0;
}

uint32_t kliq_bar_clickable(uint64_t host, float x, float y) {
    HWND hwnd = (HWND)blood_win_hwnd_for_host(host);
    if (!hwnd) return 0;
    float scale = (float)GetDpiForWindow(hwnd) / 96.0f;
    POINT p = { (LONG)(x * scale), (LONG)(y * scale) };
    ClientToScreen(hwnd, &p);
    return SendMessageW(hwnd, WM_NCHITTEST, 0, MAKELPARAM(p.x, p.y)) == HTCLIENT;
}
#else
uint32_t kliq_bar_buttons(uint64_t host, const float *xywh, size_t len) {
    (void)host, (void)xywh, (void)len;
    return 1;
}
uint32_t kliq_bar_clickable(uint64_t host, float x, float y) {
    (void)host, (void)x, (void)y;
    return 1;
}
#endif
