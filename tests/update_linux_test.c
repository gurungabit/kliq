// Tries native/linux/update_linux.c without a desktop; update_linux.sh sets everything up and runs
// this as ~/.local/opt/kliq/kliq in a home folder of its own.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "kliq_linux.h"

static volatile uint32_t g_news;

void kliq_linux_push(uint32_t kind, uint32_t id, uint64_t t_ns) { if (kind == KLIQ_EVENT_UPDATE) g_news = id; }
uint64_t kliq_now_ns(void) { return 0; }
const char *kliq_linux_wayland_address(void) { return NULL; }
size_t kliq_linux_copy_text(const char *s, uint8_t *out, size_t cap) {
    size_t n = strlen(s);
    if (out && n <= cap) memcpy(out, s, n);
    return n;
}
char *kliq_linux_text(const uint8_t *bytes, size_t len) { return strndup((const char *)bytes, len); }

#define CHECK(x) do { if (!(x)) { printf("line %d failed: %s\n", __LINE__, #x); exit(1); } } while (0)

static uint32_t news(void) {
    for (int i = 0; i < 1000 && !g_news; i++) nanosleep(&(struct timespec){ .tv_nsec = 10000000 }, NULL);
    uint32_t got = g_news;
    g_news = 0;
    return got;
}

static uint32_t get(const char *base, const char *name, const char *to, uint64_t most) {
    char url[256];
    snprintf(url, sizeof url, "%s%s", base, name);
    return kliq_fetch((const uint8_t *)url, strlen(url), (const uint8_t *)to, strlen(to), most) ? news() : 0;
}

int main(int argc, char **argv) {
    uint8_t ending[64];
    size_t n = kliq_update_ending(ending, sizeof ending);
    if (argc == 2 && strcmp(argv[1], "elsewhere") == 0) {
        CHECK(n == 0 && kliq_update_place((const uint8_t *)"x", 1) == 0);
        return 0;
    }
    CHECK(argc == 3);
    const char *web = argv[1], *file = argv[2];
    CHECK(n > 7 && memcmp(ending + n - 7, ".tar.gz", 7) == 0);
    CHECK(get("http://example.com", "/new.tar.gz", file, 1000000) == 0);
    CHECK(get(web, "/none", file, 1000000) == KLIQ_UPDATE_LOST && access(file, F_OK) != 0);
    CHECK(get(web, "/new.tar.gz", file, 10) == KLIQ_UPDATE_LOST && access(file, F_OK) != 0);
    CHECK(get(web, "/bad.tar.gz", file, 1000000) == KLIQ_UPDATE_FETCHED);
    CHECK(kliq_update_place((const uint8_t *)file, strlen(file)) && news() == KLIQ_UPDATE_REFUSED);
    CHECK(kliq_update_ending(ending, sizeof ending) == n);  // still this one
    CHECK(get(web, "/new.tar.gz", file, 1000000) == KLIQ_UPDATE_FETCHED);
    CHECK(kliq_update_place((const uint8_t *)file, strlen(file)) && news() == KLIQ_UPDATE_PLACED);
    CHECK(kliq_update_restart());
    puts("placed");
    return 0;
}
