/* Allocation failure test. Each module is decoded, instantiated and run once to
 * count its allocations, then again with each of those allocations failing in
 * turn. Every run must report exhaustion rather than blame the module, and must
 * free everything.
 * usage: oom FILE... */
#include "../src/wasi.h"
#include "../src/exec.h"
#include "../src/file.h"
#include "../src/module.h"
#include "../src/validate.h"

#include <string.h>

/* Modules needing more allocations than this have only a spread of them failed. */
#define MAX_POINTS 20000

typedef enum { MALFORMED, INVALID, UNLINKABLE, TRAPPED, RAN, EXHAUSTED } outcome;

static const char *const outcome_names[] = {"malformed", "invalid",   "unlinkable",
                                            "trapped",   "completed", "exhausted"};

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
    int exhausted;
} imports;

static int resolve(void *context, pb_bytes module, pb_bytes name, pb_extern *out) {
    (void)module;
    (void)name;
    imports *im = context;
    const pb_import *i = &im->m->imports[im->next++]; /* asked for in order */
    int ok = 0;
    out->kind = i->kind;
    switch (i->kind) {
    case PB_EXT_FUNC: {
        const pb_functype *t = &im->m->types[i->u.type_index];
        ok = (out->u.func = pb_host_func(im->store, t, host, (void *)(uintptr_t)t)) != NULL;
        break;
    }
    case PB_EXT_TABLE: ok = (out->u.table = pb_table_new(im->store, i->u.limits)) != NULL; break;
    case PB_EXT_MEMORY: ok = (out->u.memory = pb_memory_new(im->store, i->u.limits)) != NULL; break;
    default: ok = (out->u.global = pb_global_new(im->store, i->u.global, 0)) != NULL;
    }
    if (!ok) im->exhausted = 1;
    return ok ? 0 : -1;
}

static outcome instantiate_and_call(const pb_module *m, int *calling) {
    pb_config config = {.stack_slots = 4096, .call_depth = 64, .max_pages = 1024,
                        .max_elements = 65536, .fuel = 2000};
    pb_store *s = pb_store_new(&config);
    if (!s) return EXHAUSTED;
    imports im = {s, m, 0, 0};
    pb_instance *in;
    outcome result = RAN;
    /* A start function runs inside pb_instantiate and may grow the memory. */
    *calling = m->has_start;
    switch (pb_instantiate(s, m, resolve, &im, &in, NULL)) {
    case PB_INVALID: result = INVALID; break;
    case PB_UNLINKABLE: result = im.exhausted ? EXHAUSTED : UNLINKABLE; break;
    case PB_TRAP: result = TRAPPED; break;
    case PB_EXHAUSTED: result = EXHAUSTED; break;
    case PB_OK:
        *calling = 1;
        for (uint32_t i = 0; i < m->nexports; i++) {
            pb_extern x;
            if (pb_find_export(in, m->exports[i].name, &x) != 0 || x.kind != PB_EXT_FUNC) continue;
            const pb_functype *t = pb_func_type(x.u.func);
            if (t->nparams > 32) continue;
            uint64_t args[32] = {0}, results[1];
            pb_invoke(s, x.u.func, args, results, NULL);
        }
    }
    pb_store_free(s);
    return result;
}

/* *calling is set once wasm code may be running. */
static outcome scenario(const uint8_t *bytes, size_t size, int *calling) {
    *calling = 0;
    pb_module m;
    pb_error e;
    int status = pb_decode(bytes, size, &m, &e);
    if (status) return status == PB_NO_MEMORY ? EXHAUSTED : MALFORMED;
    pb_invalid why;
    status = pb_validate(&m, &why);
    outcome result = status == 0 ? instantiate_and_call(&m, calling)
                     : status == PB_NO_MEMORY ? EXHAUSTED : INVALID;
    pb_module_free(&m);
    return result;
}

/* (memory 1), and exports g (grow), s (size), p (store), l (load). */
static const uint8_t growing[] = {
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
    0x01, 0x0f, 0x03, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x60, 0x00, 0x01, 0x7f,
                      0x60, 0x02, 0x7f, 0x7f, 0x00,
    0x03, 0x05, 0x04, 0x00, 0x01, 0x02, 0x00,
    0x05, 0x03, 0x01, 0x00, 0x01,
    0x07, 0x11, 0x04, 0x01, 'g', 0x00, 0x00, 0x01, 's', 0x00, 0x01,
                      0x01, 'p', 0x00, 0x02, 0x01, 'l', 0x00, 0x03,
    0x0a, 0x1f, 0x04,
    0x06, 0x00, 0x20, 0x00, 0x40, 0x00, 0x0b,
    0x04, 0x00, 0x3f, 0x00, 0x0b,
    0x09, 0x00, 0x20, 0x00, 0x20, 0x01, 0x36, 0x02, 0x00, 0x0b,
    0x07, 0x00, 0x20, 0x00, 0x28, 0x02, 0x00, 0x0b,
};

#define EXPECT(condition) \
    do { \
        if (!(condition)) { \
            fprintf(stderr, "memory.grow: failed at line %d: %s\n", __LINE__, #condition); \
            return 1; \
        } \
    } while (0)

static uint32_t call(pb_store *s, pb_instance *in, const char *name, uint32_t a, uint32_t b) {
    pb_extern x;
    uint64_t args[2] = {a, b}, result[1] = {0};
    if (pb_find_export(in, (pb_bytes){(const uint8_t *)name, 1}, &x) != 0 ||
        pb_invoke(s, x.u.func, args, result, NULL) != PB_OK) {
        fprintf(stderr, "memory.grow: cannot call %s\n", name);
        exit(1);
    }
    return (uint32_t)result[0];
}

/* A failed memory.grow answers -1 and leaves the memory as it was. */
static int grow_failure(void) {
    pb_module m;
    pb_error e;
    EXPECT(pb_decode(growing, sizeof growing, &m, &e) == 0);
    pb_store *s = pb_store_new(NULL);
    pb_instance *in;
    EXPECT(s && pb_instantiate(s, &m, NULL, NULL, &in, NULL) == PB_OK);
    call(s, in, "p", 100, 0xdeadbeef);
    pb_test_fail_at(1);
    EXPECT(call(s, in, "g", 1, 0) == UINT32_MAX);
    EXPECT(pb_test_failed());
    EXPECT(call(s, in, "s", 0, 0) == 1);
    EXPECT(call(s, in, "l", 100, 0) == 0xdeadbeef);
    EXPECT(call(s, in, "g", 1, 0) == 1);
    EXPECT(call(s, in, "s", 0, 0) == 2);
    EXPECT(call(s, in, "l", 100, 0) == 0xdeadbeef);
    EXPECT(call(s, in, "l", 65536, 0) == 0);
    pb_store_free(s);
    pb_module_free(&m);
    EXPECT(pb_test_live() == 0);
    return 0;
}

/* Setting up WASI either succeeds or returns NULL, and leaks nothing. */
static int wasi_failure(void) {
    pb_wasi_config config = {0, NULL, 0, NULL, {0, 1, 2}};
    long held = pb_test_live();
    for (long n = 1;; n++) {
        pb_store *s = pb_store_new(NULL);
        EXPECT(s);
        pb_test_fail_at(n);
        pb_wasi *w = pb_wasi_new(s, &config);
        int fired = pb_test_failed();
        pb_test_fail_at(0);
        EXPECT((w == NULL) == fired);
        pb_wasi_free(w);
        pb_store_free(s);
        EXPECT(pb_test_live() == held);
        if (!fired) return 0;
    }
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s FILE...\n", argv[0]);
        return 2;
    }
    if (grow_failure() || wasi_failure()) return 1;
    long injected = 0, sampled = 0, failures = 0;
    long seen[6] = {0};
    for (int i = 1; i < argc; i++) {
        size_t size;
        uint8_t *bytes = read_file(argv[i], &size);
        if (!bytes) {
            fprintf(stderr, "cannot read %s\n", argv[i]);
            return 2;
        }
        long held = pb_test_live(); /* the file */
        int calling;
        pb_test_fail_at(0);
        long before = pb_test_attempts();
        outcome expected = scenario(bytes, size, &calling);
        long count = pb_test_attempts() - before;
        seen[expected]++;
        if (expected == EXHAUSTED || pb_test_live() != held) {
            printf("%s: without failures: %s, %ld blocks leaked\n", argv[i],
                   outcome_names[expected], pb_test_live() - held);
            failures++;
        }
        long step = count > MAX_POINTS ? count / MAX_POINTS + 1 : 1;
        sampled += step > 1;
        for (long n = 1; n <= count && failures < 20; n += step) {
            pb_test_fail_at(n);
            outcome got = scenario(bytes, size, &calling);
            int fired = pb_test_failed();
            pb_test_fail_at(0);
            injected++;
            /* Once code runs, only memory.grow allocates, and it absorbs the
             * failure. */
            int good = fired && (got == EXHAUSTED || calling);
            if (!good || pb_test_live() != held) {
                printf("%s: allocation %ld of %ld: %s%s, %ld blocks leaked\n", argv[i], n, count,
                       outcome_names[got], fired ? "" : " (failure never fired)",
                       pb_test_live() - held);
                failures++;
            }
        }
        free(bytes);
        if (failures >= 20) break;
    }
    printf("%d modules (", argc - 1);
    for (int i = 0; i < 6; i++) printf("%s%ld %s", i ? ", " : "", seen[i], outcome_names[i]);
    printf("), %ld injected failures, %ld modules sampled, %ld problems\n", injected, sampled,
           failures);
    return failures ? 1 : 0;
}
