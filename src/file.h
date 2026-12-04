#ifndef PEBBLE_FILE_H
#define PEBBLE_FILE_H

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>

/* Reads a whole file into an exactly sized allocation, so that sanitizers see
 * any read past the end. Returns NULL on failure. */
static inline uint8_t *read_file(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    uint8_t *buf = NULL;
    long n;
    if (fseek(f, 0, SEEK_END) == 0 && (n = ftell(f)) >= 0 && fseek(f, 0, SEEK_SET) == 0) {
        buf = malloc(n ? (size_t)n : 1);
        if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) {
            free(buf);
            buf = NULL;
        }
        *size = (size_t)n;
    }
    fclose(f);
    return buf;
}

#endif
