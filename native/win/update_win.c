// Newer versions: fetching with WinHTTP, and swapping the program while it runs.
#include "kliq_win.h"
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <winhttp.h>

static volatile LONG g_busy;

static bool begin(void) { return InterlockedExchange(&g_busy, 1) == 0; }
static void finish(uint32_t id) {
    InterlockedExchange(&g_busy, 0);
    kliq_win_push(KLIQ_EVENT_UPDATE, id, kliq_now_ns());
}

static bool start(LPTHREAD_START_ROUTINE what, void *arg) {
    HANDLE thread = CreateThread(NULL, 0, what, arg, 0, NULL);
    if (thread) CloseHandle(thread);
    return thread != NULL;
}

#define PATH_CAP 1024

static bool exists(const wchar_t *path) { return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES; }

// `folder`\`name`; false when that doesn't fit.
static bool join(wchar_t *out, const wchar_t *folder, const wchar_t *name) {
    int n = _snwprintf(out, PATH_CAP, L"%ls\\%ls", folder, name);
    return n > 0 && n < PATH_CAP;
}

// The folder this program is in; false when it can't be replaced there.
static bool installed(wchar_t *folder) {
    wchar_t path[PATH_CAP];
    DWORD n = GetModuleFileNameW(NULL, folder, PATH_CAP);
    wchar_t *name = n > 0 && n < PATH_CAP ? wcsrchr(folder, L'\\') : NULL;
    if (!name || _wcsicmp(name, L"\\Kliq.exe") != 0) return false;
    *name = 0;
    // Built from the source, in build\windows\Kliq.
    if (!join(path, folder, L"..\\..\\..\\app\\main.blood") || exists(path)) return false;
    if (!join(path, folder, L"Kliq.probe")) return false;
    HANDLE probe = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, NULL);
    if (probe == INVALID_HANDLE_VALUE) return false;
    CloseHandle(probe);
    return true;
}

size_t kliq_update_ending(uint8_t *out, size_t cap) {
    wchar_t folder[PATH_CAP];
    return kliq_win_copy_text(installed(folder) ? L"-windows.zip" : L"", out, cap);
}

void kliq_win_updated(void) {
    wchar_t folder[PATH_CAP], old[PATH_CAP];
    DWORD n = GetModuleFileNameW(NULL, folder, PATH_CAP);
    wchar_t *name = n > 0 && n < PATH_CAP ? wcsrchr(folder, L'\\') : NULL;
    if (!name) return;
    *name = 0;
    if (join(old, folder, L"Kliq.old.exe")) DeleteFileW(old);
}

typedef struct Fetch { wchar_t *url, *path; uint64_t most; } Fetch;

static bool fetch(const Fetch *f) {
    wchar_t host[256], where[2048];
    URL_COMPONENTS u = { .dwStructSize = sizeof u, .lpszHostName = host, .dwHostNameLength = 256, .lpszUrlPath = where, .dwUrlPathLength = 2048 };
    if (!WinHttpCrackUrl(f->url, 0, 0, &u)) return false;
    bool secure = u.nScheme == INTERNET_SCHEME_HTTPS;
    if (!secure && wcscmp(host, L"127.0.0.1") != 0) return false;
    HINTERNET all = WinHttpOpen(L"Kliq", secure ? WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY : WINHTTP_ACCESS_TYPE_NO_PROXY, NULL, NULL, 0);
    HINTERNET to = all ? WinHttpConnect(all, host, u.nPort, 0) : NULL;
    HINTERNET ask = to ? WinHttpOpenRequest(to, L"GET", where, NULL, NULL, NULL, secure ? WINHTTP_FLAG_SECURE : 0) : NULL;
    DWORD code = 0, size = sizeof code;
    // Redirects are followed, but never from HTTPS to HTTP: that is WinHTTP's default.
    bool ok = ask && WinHttpSendRequest(ask, NULL, 0, NULL, 0, 0, 0) && WinHttpReceiveResponse(ask, NULL)
        && WinHttpQueryHeaders(ask, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, NULL, &code, &size, NULL) && code == 200;
    HANDLE file = ok ? CreateFileW(f->path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL) : INVALID_HANDLE_VALUE;
    ok = file != INVALID_HANDLE_VALUE;
    uint64_t total = 0;
    static uint8_t part[65536];  // one fetch at a time
    while (ok) {
        DWORD got = 0, put = 0;
        ok = WinHttpReadData(ask, part, sizeof part, &got);
        if (!ok || got == 0) break;
        total += got;
        ok = total <= f->most && WriteFile(file, part, got, &put, NULL) && put == got;
    }
    if (file != INVALID_HANDLE_VALUE) ok = CloseHandle(file) && ok;
    // A connection that broke off early also ends with nothing more to read.
    wchar_t text[32] = L"";
    size = sizeof text;
    if (ok && WinHttpQueryHeaders(ask, WINHTTP_QUERY_CONTENT_LENGTH, NULL, text, &size, NULL)) ok = _wcstoui64(text, NULL, 10) == total;
    if (ask) WinHttpCloseHandle(ask);
    if (to) WinHttpCloseHandle(to);
    if (all) WinHttpCloseHandle(all);
    if (!ok) DeleteFileW(f->path);
    return ok;
}

static DWORD WINAPI fetch_thread(LPVOID arg) {
    Fetch *f = arg;
    bool ok = fetch(f);
    free(f->url);
    free(f->path);
    free(f);
    finish(ok ? KLIQ_UPDATE_FETCHED : KLIQ_UPDATE_LOST);
    return 0;
}

uint32_t kliq_fetch(const uint8_t *url, size_t url_len, const uint8_t *path, size_t path_len, uint64_t most) {
    Fetch *f = calloc(1, sizeof *f);
    if (!f) return 0;
    *f = (Fetch){ kliq_win_wide(url, url_len), kliq_win_wide_path(path, path_len), most };
    if (f->url && f->path && begin()) {
        if (start(fetch_thread, f)) return 1;
        InterlockedExchange(&g_busy, 0);
    }
    free(f->url);
    free(f->path);
    free(f);
    return 0;
}

// Runs a program without a window and waits for it. `cmd` is changed by the system.
static bool run(const wchar_t *program, wchar_t *cmd) {
    STARTUPINFOW si = { .cb = sizeof si };
    PROCESS_INFORMATION pi;
    DWORD code = 1;
    if (!CreateProcessW(program, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) return false;
    WaitForSingleObject(pi.hProcess, INFINITE);
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code == 0;
}

// Copies what is in `from`, folders too, over what is in `to`. The program itself is left out.
static void copy_rest(const wchar_t *from, const wchar_t *to) {
    wchar_t all[PATH_CAP], a[PATH_CAP], b[PATH_CAP];
    WIN32_FIND_DATAW d;
    HANDLE find = join(all, from, L"*") ? FindFirstFileW(all, &d) : INVALID_HANDLE_VALUE;
    if (find == INVALID_HANDLE_VALUE) return;
    do {
        if (wcscmp(d.cFileName, L".") == 0 || wcscmp(d.cFileName, L"..") == 0 || _wcsicmp(d.cFileName, L"Kliq.exe") == 0) continue;
        if (!join(a, from, d.cFileName) || !join(b, to, d.cFileName)) continue;
        if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            CreateDirectoryW(b, NULL);
            copy_rest(a, b);
        } else CopyFileW(a, b, FALSE);
    } while (FindNextFileW(find, &d));
    FindClose(find);
}

static bool place(const wchar_t *zip) {
    wchar_t folder[PATH_CAP], dir[PATH_CAP], tar[PATH_CAP], cmd[PATH_CAP * 3], next[PATH_CAP], here[PATH_CAP], fresh[PATH_CAP], old[PATH_CAP];
    if (!installed(folder) || wcslen(zip) >= PATH_CAP) return false;
    wcscpy(next, zip);
    wchar_t *name = wcsrchr(next, L'\\');
    if (!name) return false;
    *name = 0;
    if (!join(dir, next, L"unpacked")) return false;
    CreateDirectoryW(dir, NULL);
    // Part of Windows since 2018; it reads zip files too.
    UINT n = GetSystemDirectoryW(tar, PATH_CAP - 16);
    if (n == 0 || n >= PATH_CAP - 16) return false;
    wcscat(tar, L"\\tar.exe");
    int len = _snwprintf(cmd, PATH_CAP * 3, L"\"%ls\" -xf \"%ls\" -C \"%ls\"", tar, zip, dir);
    if (len <= 0 || len >= PATH_CAP * 3 || !run(tar, cmd)) return false;
    if (!join(next, dir, L"Kliq.exe") || !join(here, folder, L"Kliq.exe") || !join(fresh, folder, L"Kliq.new.exe") || !join(old, folder, L"Kliq.old.exe")) return false;
    // A program that runs can be renamed, though not replaced.
    DeleteFileW(old);
    if (!CopyFileW(next, fresh, FALSE) || !MoveFileExW(here, old, MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(fresh);
        return false;
    }
    if (!MoveFileExW(fresh, here, MOVEFILE_WRITE_THROUGH)) {
        MoveFileExW(old, here, 0);
        DeleteFileW(fresh);
        return false;
    }
    copy_rest(dir, folder);
    return true;
}

static DWORD WINAPI place_thread(LPVOID arg) {
    bool ok = place(arg);
    free(arg);
    finish(ok ? KLIQ_UPDATE_PLACED : KLIQ_UPDATE_REFUSED);
    return 0;
}

uint32_t kliq_update_place(const uint8_t *file, size_t len) {
    wchar_t *zip = kliq_win_wide_path(file, len);
    if (zip && begin()) {
        if (start(place_thread, zip)) return 1;
        InterlockedExchange(&g_busy, 0);
    }
    free(zip);
    return 0;
}

uint32_t kliq_update_restart(void) {
    wchar_t folder[PATH_CAP], program[PATH_CAP], cmd[PATH_CAP + 64];
    if (!installed(folder) || !join(program, folder, L"Kliq.exe")) return 0;
    // `kliq_start` waits for the program with that number to end.
    _snwprintf(cmd, PATH_CAP + 64, L"\"%ls\" --login --after %lu", program, GetCurrentProcessId());
    STARTUPINFOW si = { .cb = sizeof si };
    PROCESS_INFORMATION pi;
    if (!CreateProcessW(program, cmd, NULL, NULL, FALSE, 0, NULL, folder, &si, &pi)) return 0;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 1;
}

void kliq_win_await_last(void) {
    const wchar_t *after = wcsstr(GetCommandLineW(), L" --after ");
    HANDLE last = after ? OpenProcess(SYNCHRONIZE, FALSE, wcstoul(after + 9, NULL, 10)) : NULL;
    if (!last) return;
    WaitForSingleObject(last, 15000);
    CloseHandle(last);
}

void kliq_open_page(const uint8_t *url, size_t len) {
    wchar_t *page = kliq_win_wide(url, len);
    if (page && wcsncmp(page, L"http", 4) == 0) ShellExecuteW(NULL, L"open", page, NULL, NULL, SW_SHOWNORMAL);
    free(page);
}
