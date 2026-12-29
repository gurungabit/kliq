// QR codes on every platform, read with quirc.
#include "kliq_native.h"
#include <stdbool.h>
#include "quirc/quirc.h"
#include <stdlib.h>
#include <string.h>

// Reads one code, trying its mirror image too.
static bool read_code(struct quirc *q, int index, struct quirc_code *code, struct quirc_data *data) {
    quirc_extract(q, index, code);
    quirc_decode_error_t err = quirc_decode(code, data);
    if (err == QUIRC_ERROR_DATA_ECC) {
        quirc_flip(code);
        err = quirc_decode(code, data);
    }
    return err == QUIRC_SUCCESS;
}

size_t kliq_qr_read(const uint8_t *rgba, size_t len, uint32_t w, uint32_t h, uint8_t *out, size_t cap) {
    if (w == 0 || h == 0 || w > 32767 || h > 32767 || len < (size_t)w * h * 4) return 0;
    struct quirc *q = quirc_new();
    struct quirc_code *code = malloc(sizeof *code);
    struct quirc_data *data = malloc(sizeof *data);
    size_t used = 0;
    if (q && code && data && quirc_resize(q, (int)w, (int)h) == 0) {
        uint8_t *gray = quirc_begin(q, NULL, NULL);
        for (size_t i = 0; i < (size_t)w * h; i++) {
            const uint8_t *p = rgba + i * 4;
            gray[i] = (uint8_t)((p[0] * 77u + p[1] * 150u + p[2] * 29u) >> 8);
        }
        quirc_end(q);
        int n = quirc_count(q);
        for (int i = 0; i < n; i++) {
            if (!read_code(q, i, code, data)) continue;
            size_t need = (size_t)data->payload_len + (used > 0 ? 1 : 0);
            if (used + need > cap) break;
            if (used > 0) out[used++] = '\n';
            memcpy(out + used, data->payload, (size_t)data->payload_len);
            used += (size_t)data->payload_len;
        }
    }
    free(data);
    free(code);
    if (q) quirc_destroy(q);
    return used;
}
