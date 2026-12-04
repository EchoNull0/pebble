/* Mutation fuzzer for the decoder and validator, meant to run under sanitizers. Apple's clang
 * ships without libFuzzer, so this is a plain seeded loop over a corpus.
 * usage: mutate ITERATIONS SEED FILE... */
#include "../src/file.h"
#include "../src/module.h"
#include "../src/validate.h"

#include <string.h>

static uint64_t state;

static uint32_t rnd(uint32_t n) { /* xorshift64 */
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return (uint32_t)(state % n);
}

static size_t mutate(uint8_t *buf, size_t n, size_t cap) {
    static const uint8_t interesting[] = {0x00, 0x01, 0x04, 0x05, 0x0b, 0x0e, 0x40, 0x7f, 0x80, 0xff};
    for (uint32_t k = 1 + rnd(8); k > 0; k--) {
        /* Leave the 8 byte header alone most of the time. */
        size_t at = n > 8 ? 8 + rnd((uint32_t)(n - 8)) : 0;
        switch (rnd(6)) {
        case 0: if (n) buf[at] ^= (uint8_t)(1u << rnd(8)); break;
        case 1: if (n) buf[at] = interesting[rnd(sizeof interesting)]; break;
        case 2: if (n) buf[at] = (uint8_t)rnd(256); break;
        case 3: if (n) n = at; break; /* truncate */
        case 4: /* insert */
            if (n < cap) {
                memmove(buf + at + 1, buf + at, n - at);
                buf[at] = interesting[rnd(sizeof interesting)];
                n++;
            }
            break;
        default: /* delete */
            if (at < n) memmove(buf + at, buf + at + 1, --n - at);
        }
    }
    return n;
}

int main(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: %s ITERATIONS SEED FILE...\n", argv[0]);
        return 2;
    }
    long iterations = atol(argv[1]);
    state = strtoull(argv[2], NULL, 10) * 2654435761u + 1;
    int nfiles = argc - 3;
    uint8_t **data = calloc((size_t)nfiles, sizeof *data);
    size_t *sizes = calloc((size_t)nfiles, sizeof *sizes);
    if (!data || !sizes) return 2;
    for (int i = 0; i < nfiles; i++)
        if (!(data[i] = read_file(argv[i + 3], &sizes[i]))) return 2;

    long decoded = 0, valid = 0;
    for (long it = 0; it < iterations; it++) {
        uint32_t f = rnd((uint32_t)nfiles);
        size_t cap = sizes[f] + 16;
        uint8_t *work = malloc(cap);
        if (!work) return 2;
        memcpy(work, data[f], sizes[f]);
        size_t n = mutate(work, sizes[f], cap);
        uint8_t *exact = malloc(n ? n : 1); /* tight bound for ASan */
        if (!exact) return 2;
        memcpy(exact, work, n);
        pb_module m;
        pb_error e;
        if (pb_decode(exact, n, &m, &e) == 0) {
            decoded++;
            pb_invalid why;
            valid += pb_validate(&m, &why) == 0;
            pb_module_free(&m);
        }
        free(exact);
        free(work);
    }
    printf("%ld mutants, %ld decoded, %ld valid\n", iterations, decoded, valid);
    for (int i = 0; i < nfiles; i++) free(data[i]);
    free(data);
    free(sizes);
    return 0;
}
