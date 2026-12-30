// Copying a file on Windows, read back as Explorer does. It changes the clipboard:
//   clang -std=c23 -DUNICODE -D_UNICODE -DWIN32_LEAN_AND_MEAN -DNOMINMAX -DCOBJMACROS -Inative -Inative\win tests\clipboard_win_test.c native\win\*.c
//     native\mix.c native\gif.c -o clipboard.exe and the libraries in native\package.blood
#include "kliq_win.h"
#include <shellapi.h>
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { printf("line %d failed: %s (error %lu)\n", __LINE__, #x, GetLastError()); return 1; } } while (0)

int main(int argc, char **argv) {
    CHECK(argc > 1 && kliq_start() == 0);
    CHECK(!kliq_clipboard_file((const uint8_t *)"C:/nowhere", 10));
    CHECK(kliq_clipboard_file((const uint8_t *)argv[1], strlen(argv[1])));
    CHECK(OpenClipboard(NULL));
    HDROP drop = GetClipboardData(CF_HDROP);
    wchar_t path[MAX_PATH] = { 0 };
    CHECK(drop && DragQueryFileW(drop, 0xffffffff, NULL, 0) == 1 && DragQueryFileW(drop, 0, path, MAX_PATH));
    CHECK(GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES && !wcschr(path, L'/'));
    CloseClipboard();
    printf("A copied file reads back on Windows: %ls\n", path);
    return 0;
}
