/* Work that goes through the C library: allocation, sorting through a function
 * pointer, copies. Standard input and output wait for WASI. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static int ascending(const void *a, const void *b) {
    int32_t x = *(const int32_t *)a, y = *(const int32_t *)b;
    return x < y ? -1 : x > y;
}

static uint32_t hash(uint32_t h, const void *p, size_t n) {
    const unsigned char *b = p;
    while (n--) h = (h ^ *b++) * 16777619u;
    return h;
}

uint32_t run(uint32_t seed) {
    uint32_t h = 2166136261u, x = seed * 2654435761u + 1;
    for (int round = 0; round < 40; round++) {
        size_t n = 1 + x % 3000;
        int32_t *v = malloc(n * sizeof *v), *w = malloc(n * sizeof *w);
        if (!v || !w) return 0;
        for (size_t i = 0; i < n; i++) {
            x ^= x << 13, x ^= x >> 17, x ^= x << 5;
            v[i] = (int32_t)x;
        }
        memcpy(w, v, n * sizeof *v);
        qsort(w, n, sizeof *w, ascending);
        memmove(w + 1, w, (n - 1) * sizeof *w);
        h = hash(h, w, n * sizeof *w);
        double d = (double)v[0] / (1 + (x & 1023));
        h = hash(h, &d, sizeof d);
        int64_t product = (int64_t)v[0] * v[n - 1];
        h = hash(h, &product, sizeof product);
        free(v);
        free(w);
    }
    return h;
}
