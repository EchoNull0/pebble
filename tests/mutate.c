/* Mutation fuzzer for the decoder, validator and interpreter, meant to run under
 * sanitizers. Apple's clang
 * ships without libFuzzer, so this is a plain seeded loop over a corpus.
 * usage: mutate ITERATIONS SEED FILE... */
#include "../src/exec.h"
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

static long instantiated, calls, returned;

static const char *host(void *context, uint64_t *slots) {
    const pb_functype *t = context;
    if (t->nresults) slots[0] = 0;
    return NULL;
}

/* Satisfies every import with something of the requested type. */
typedef struct {
    pb_store *store;
    const pb_module *m;
    uint32_t next;
} imports;

static int resolve(void *context, pb_bytes module, pb_bytes name, pb_extern *out) {
    (void)module;
    (void)name;
    imports *im = context;
    const pb_import *i = &im->m->imports[im->next++]; /* asked for in order */
    out->kind = i->kind;
    switch (i->kind) {
    case PB_EXT_FUNC: {
        const pb_functype *t = &im->m->types[i->u.type_index];
        out->u.func = pb_host_func(im->store, t, host, (void *)(uintptr_t)t);
        return out->u.func ? 0 : -1;
    }
    case PB_EXT_TABLE: return (out->u.table = pb_table_new(im->store, i->u.limits)) ? 0 : -1;
    case PB_EXT_MEMORY: return (out->u.memory = pb_memory_new(im->store, i->u.limits)) ? 0 : -1;
    default: return (out->u.global = pb_global_new(im->store, i->u.global, 0)) ? 0 : -1;
    }
}

/* Instantiates a valid mutant and calls each exported function with random
 * arguments, under small limits so that every run ends. */
static void execute(const pb_module *m) {
    pb_config config = {.stack_slots = 4096, .call_depth = 64, .max_pages = 4,
                        .max_elements = 1024, .fuel = 2000};
    pb_store *s = pb_store_new(&config);
    if (!s) return;
    imports im = {s, m, 0};
    pb_instance *in;
    if (pb_instantiate(s, m, resolve, &im, &in, NULL) == PB_OK) {
        instantiated++;
        for (uint32_t i = 0; i < m->nexports; i++) {
            pb_extern x;
            if (pb_find_export(in, m->exports[i].name, &x) != 0 || x.kind != PB_EXT_FUNC) continue;
            const pb_functype *t = pb_func_type(x.u.func);
            if (t->nparams > 32) continue;
            uint64_t args[32], result[1];
            for (uint32_t a = 0; a < t->nparams; a++) {
                uint64_t v = rnd(4) ? rnd(8) : state;
                args[a] = t->params[a] == PB_I32 || t->params[a] == PB_F32 ? (uint32_t)v : v;
            }
            calls++;
            returned += pb_invoke(s, x.u.func, args, result, NULL) == PB_OK;
        }
    }
    pb_store_free(s);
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
            if (pb_validate(&m, &why) == 0) {
                valid++;
                execute(&m);
            }
            pb_module_free(&m);
        }
        free(exact);
        free(work);
    }
    printf("%ld mutants, %ld decoded, %ld valid, %ld instantiated, %ld calls, %ld returned\n",
           iterations, decoded, valid, instantiated, calls, returned);
    for (int i = 0; i < nfiles; i++) free(data[i]);
    free(data);
    free(sizes);
    return 0;
}
