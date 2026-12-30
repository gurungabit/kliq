// Copying a file on Linux: holds the clipboard for a few seconds while clipboard_linux.sh reads it.
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "kliq_native.h"

int main(int argc, char **argv) {
    if (argc < 2 || kliq_start() != 0) return 1;
    if (kliq_clipboard_file((const uint8_t *)"/nowhere", 8)) return 2;
    if (!kliq_clipboard_file((const uint8_t *)argv[1], strlen(argv[1]))) return 3;
    puts("ready");
    fflush(stdout);
    sleep(4);
    return 0;
}
