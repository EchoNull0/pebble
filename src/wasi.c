/* WASI preview 1 host functions. Every guest pointer is checked against the
 * memory before it is used, and every range an operation will write is checked
 * before the operation consumes anything. */
#define _POSIX_C_SOURCE 200809L

#include "wasi.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* Error numbers of the interface, not of the host. */
#define ERR_OK 0u
#define ERR_BADF 8u
#define ERR_FAULT 21u
#define ERR_INVAL 28u
#define ERR_IO 29u
#define ERR_NOTSUP 58u
#define ERR_OVERFLOW 61u
#define ERR_PIPE 64u
#define ERR_SPIPE 70u

#define FILETYPE_UNKNOWN 0u
#define FILETYPE_CHARACTER_DEVICE 2u
#define RIGHT_FD_READ (1u << 1)
#define RIGHT_FD_WRITE (1u << 6)

#define FUNCTION_COUNT 19

struct pb_wasi {
    pb_wasi_config config;
    pb_store *store;
    pb_memory *memory;
    pb_func *funcs[FUNCTION_COUNT]; /* in the order of the table below */
    int closed[3];
    int exited;
    uint32_t exit_code;
};

/* ---- guest memory ---- */

/* NULL unless [address, address + length) lies in the memory. */
static uint8_t *range(pb_wasi *w, uint32_t address, uint64_t length) {
    uint64_t size;
    uint8_t *data = pb_memory_data(w->memory, &size);
    if (address > size || length > size - address) return NULL;
    return data + address;
}

/* The memory is little-endian, and so is every host Pebble builds on. */
static uint32_t load32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, sizeof v);
    return v;
}
static void store16(uint8_t *p, uint16_t v) { memcpy(p, &v, sizeof v); }
static void store32(uint8_t *p, uint32_t v) { memcpy(p, &v, sizeof v); }
static void store64(uint8_t *p, uint64_t v) { memcpy(p, &v, sizeof v); }

/* ---- arguments and environment ---- */

static uint32_t sizes(pb_wasi *w, int count, const char *const *strings, uint32_t count_at,
                      uint32_t bytes_at) {
    uint8_t *n = range(w, count_at, 4), *b = range(w, bytes_at, 4);
    if (!n || !b) return ERR_FAULT;
    uint64_t total = 0;
    for (int i = 0; i < count; i++) total += strlen(strings[i]) + 1;
    if (total > UINT32_MAX) return ERR_OVERFLOW;
    store32(n, (uint32_t)count);
    store32(b, (uint32_t)total);
    return ERR_OK;
}

static uint32_t strings_get(pb_wasi *w, int count, const char *const *strings, uint32_t list_at,
                            uint32_t buffer_at) {
    uint64_t total = 0;
    for (int i = 0; i < count; i++) total += strlen(strings[i]) + 1;
    uint8_t *list = range(w, list_at, (uint64_t)count * 4);
    uint8_t *buffer = range(w, buffer_at, total);
    if (!list || !buffer) return ERR_FAULT;
    uint32_t used = 0;
    for (int i = 0; i < count; i++) {
        size_t n = strlen(strings[i]) + 1;
        store32(list + (size_t)i * 4, buffer_at + used);
        memcpy(buffer + used, strings[i], n);
        used += (uint32_t)n;
    }
    return ERR_OK;
}

static uint32_t args_sizes_get(pb_wasi *w, const uint64_t *a) {
    return sizes(w, w->config.argc, w->config.argv, (uint32_t)a[0], (uint32_t)a[1]);
}
static uint32_t args_get(pb_wasi *w, const uint64_t *a) {
    return strings_get(w, w->config.argc, w->config.argv, (uint32_t)a[0], (uint32_t)a[1]);
}
static uint32_t environ_sizes_get(pb_wasi *w, const uint64_t *a) {
    return sizes(w, w->config.envc, w->config.env, (uint32_t)a[0], (uint32_t)a[1]);
}
static uint32_t environ_get(pb_wasi *w, const uint64_t *a) {
    return strings_get(w, w->config.envc, w->config.env, (uint32_t)a[0], (uint32_t)a[1]);
}

/* ---- streams ---- */

static int is_open(const pb_wasi *w, uint32_t fd) { return fd < 3 && !w->closed[fd]; }

/* Reads from standard input or writes to standard output or error through a
 * list of (address, length) pairs. Like the system calls, it may transfer less
 * than asked. */
static uint32_t transfer(pb_wasi *w, const uint64_t *a, int writing) {
    uint32_t fd = (uint32_t)a[0], count = (uint32_t)a[2];
    if (!is_open(w, fd) || (fd == 0) == writing) return ERR_BADF;
    uint8_t *list = range(w, (uint32_t)a[1], (uint64_t)count * 8);
    uint8_t *done_at = range(w, (uint32_t)a[3], 4);
    if (!list || !done_at) return ERR_FAULT;
    uint64_t total = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t length = load32(list + (size_t)i * 8 + 4);
        if (!range(w, load32(list + (size_t)i * 8), length)) return ERR_FAULT;
        total += length;
    }
    if (total > UINT32_MAX) return ERR_INVAL;
    uint32_t done = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t length = load32(list + (size_t)i * 8 + 4);
        if (!length) continue;
        uint8_t *p = range(w, load32(list + (size_t)i * 8), length);
        ssize_t n;
        do
            n = writing ? write(w->config.fds[fd], p, length) : read(w->config.fds[fd], p, length);
        while (n < 0 && errno == EINTR);
        if (n < 0) {
            if (done) break;
            return errno == EPIPE ? ERR_PIPE : ERR_IO;
        }
        done += (uint32_t)n;
        /* A second read could block although the first one returned data. */
        if (!writing || (uint32_t)n < length) break;
    }
    store32(done_at, done);
    return ERR_OK;
}

static uint32_t fd_read(pb_wasi *w, const uint64_t *a) { return transfer(w, a, 0); }
static uint32_t fd_write(pb_wasi *w, const uint64_t *a) { return transfer(w, a, 1); }

static uint32_t fd_close(pb_wasi *w, const uint64_t *a) {
    uint32_t fd = (uint32_t)a[0];
    if (!is_open(w, fd)) return ERR_BADF;
    w->closed[fd] = 1; /* the host descriptor stays open */
    return ERR_OK;
}

/* The standard streams are not seekable here, whatever is behind them. */
static uint32_t fd_seek(pb_wasi *w, const uint64_t *a) {
    return is_open(w, (uint32_t)a[0]) ? ERR_SPIPE : ERR_BADF;
}

/* A character device without the seek rights is what the C library takes for a
 * terminal, and then it buffers output by line. */
static uint32_t fd_fdstat_get(pb_wasi *w, const uint64_t *a) {
    uint32_t fd = (uint32_t)a[0];
    if (!is_open(w, fd)) return ERR_BADF;
    uint8_t *p = range(w, (uint32_t)a[1], 24);
    if (!p) return ERR_FAULT;
    memset(p, 0, 24);
    p[0] = (uint8_t)(isatty(w->config.fds[fd]) ? FILETYPE_CHARACTER_DEVICE : FILETYPE_UNKNOWN);
    store16(p + 2, 0);
    store64(p + 8, fd == 0 ? RIGHT_FD_READ : RIGHT_FD_WRITE);
    return ERR_OK;
}

static uint32_t fd_fdstat_set_flags(pb_wasi *w, const uint64_t *a) {
    if (!is_open(w, (uint32_t)a[0])) return ERR_BADF;
    return (uint32_t)a[1] ? ERR_NOTSUP : ERR_OK;
}

/* No directory is ever opened for the program, so it has no way to name a file. */
static uint32_t no_directory(pb_wasi *w, const uint64_t *a) {
    (void)w;
    (void)a;
    return ERR_BADF;
}

/* ---- clocks, random bytes, scheduling ---- */

static int host_clock(uint32_t id, clockid_t *out) {
    switch (id) {
    case 0: *out = CLOCK_REALTIME; return 0;
    case 1: *out = CLOCK_MONOTONIC; return 0;
    default: return -1;
    }
}

static uint32_t clock_report(pb_wasi *w, uint32_t id, uint32_t at, int resolution) {
    clockid_t clock;
    if (host_clock(id, &clock) != 0) return ERR_INVAL;
    uint8_t *p = range(w, at, 8);
    if (!p) return ERR_FAULT;
    struct timespec t;
    if ((resolution ? clock_getres(clock, &t) : clock_gettime(clock, &t)) != 0) return ERR_IO;
    store64(p, (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec);
    return ERR_OK;
}

static uint32_t clock_res_get(pb_wasi *w, const uint64_t *a) {
    return clock_report(w, (uint32_t)a[0], (uint32_t)a[1], 1);
}
static uint32_t clock_time_get(pb_wasi *w, const uint64_t *a) {
    return clock_report(w, (uint32_t)a[0], (uint32_t)a[2], 0);
}

static uint32_t random_get(pb_wasi *w, const uint64_t *a) {
    uint32_t length = (uint32_t)a[1];
    uint8_t *p = range(w, (uint32_t)a[0], length);
    if (!p) return ERR_FAULT;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) return ERR_IO;
    uint32_t result = ERR_OK;
    while (length) {
        ssize_t n = read(fd, p, length);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            result = ERR_IO;
            break;
        }
        p += n;
        length -= (uint32_t)n;
    }
    close(fd);
    return result;
}

static uint32_t sched_yield_(pb_wasi *w, const uint64_t *a) {
    (void)w;
    (void)a;
    return ERR_OK;
}

/* ---- linking ---- */

static const char exit_message[] = "exit";

static const char *proc_exit(void *context, uint64_t *slots) {
    pb_wasi *w = context;
    w->exited = 1;
    w->exit_code = (uint32_t)slots[0];
    return exit_message; /* unwinds the guest */
}

/* Parameter types as letters: i for i32, I for i64. Every function here except
 * proc_exit returns an error number. */
#define FUNCTIONS(F) \
    F(args_get, args_get, "ii") \
    F(args_sizes_get, args_sizes_get, "ii") \
    F(environ_get, environ_get, "ii") \
    F(environ_sizes_get, environ_sizes_get, "ii") \
    F(clock_res_get, clock_res_get, "ii") \
    F(clock_time_get, clock_time_get, "iIi") \
    F(fd_close, fd_close, "i") \
    F(fd_fdstat_get, fd_fdstat_get, "ii") \
    F(fd_fdstat_set_flags, fd_fdstat_set_flags, "ii") \
    F(fd_prestat_get, no_directory, "ii") \
    F(fd_prestat_dir_name, no_directory, "iii") \
    F(fd_read, fd_read, "iiii") \
    F(fd_seek, fd_seek, "iIii") \
    F(fd_tell, fd_seek, "ii") \
    F(fd_write, fd_write, "iiii") \
    F(path_open, no_directory, "iiiiiIIii") \
    F(random_get, random_get, "ii") \
    F(sched_yield, sched_yield_, "")

#define ADAPTER(name, fn, params) \
    static const char *host_##name(void *context, uint64_t *slots) { \
        pb_wasi *w = context; \
        if (!w->memory) return "WASI call before the program's memory is known"; \
        slots[0] = fn(w, slots); \
        return NULL; \
    }
FUNCTIONS(ADAPTER)

static const struct {
    const char *name, *params;
    int returns;
    pb_hostfn fn;
} functions[] = {
#define ENTRY(name, fn, params) {#name, params, 1, host_##name},
    FUNCTIONS(ENTRY){"proc_exit", "i", 0, proc_exit},
};

_Static_assert(sizeof functions / sizeof *functions == FUNCTION_COUNT, "function count");

/* Every host function is made here, so that linking cannot run out of memory
 * and report an import as unknown. */
pb_wasi *pb_wasi_new(pb_store *s, const pb_wasi_config *config) {
    pb_wasi *w = calloc(1, sizeof *w);
    if (!w) return NULL;
    w->store = s;
    w->config = *config;
    for (size_t i = 0; i < FUNCTION_COUNT; i++) {
        uint8_t params[16], result = PB_I32;
        uint32_t n = 0;
        for (const char *p = functions[i].params; *p; p++) params[n++] = *p == 'I' ? PB_I64 : PB_I32;
        pb_functype type = {n, (uint32_t)functions[i].returns, params, &result};
        w->funcs[i] = pb_host_func(s, &type, functions[i].fn, w);
        if (!w->funcs[i]) {
            free(w);
            return NULL;
        }
    }
    return w;
}

void pb_wasi_free(pb_wasi *w) { free(w); }

static int is(pb_bytes b, const char *s) {
    return b.len == strlen(s) && memcmp(b.ptr, s, b.len) == 0;
}

int pb_wasi_resolve(void *context, pb_bytes module, pb_bytes name, pb_extern *out) {
    pb_wasi *w = context;
    if (!is(module, "wasi_snapshot_preview1")) return -1;
    for (size_t i = 0; i < FUNCTION_COUNT; i++) {
        if (!is(name, functions[i].name)) continue;
        out->kind = PB_EXT_FUNC;
        out->u.func = w->funcs[i];
        return 0;
    }
    return -1;
}

pb_status pb_wasi_start(pb_wasi *w, pb_instance *in, uint32_t *exit_code, const char **message) {
    pb_extern memory, start;
    pb_bytes memory_name = {(const uint8_t *)"memory", 6};
    pb_bytes start_name = {(const uint8_t *)"_start", 6};
    if (pb_find_export(in, memory_name, &memory) != 0 || memory.kind != PB_EXT_MEMORY) {
        *message = "no exported memory";
        return PB_UNLINKABLE;
    }
    if (pb_find_export(in, start_name, &start) != 0 || start.kind != PB_EXT_FUNC ||
        pb_func_type(start.u.func)->nparams || pb_func_type(start.u.func)->nresults) {
        *message = "no exported function _start without parameters and results";
        return PB_UNLINKABLE;
    }
    w->memory = memory.u.memory;
    w->exited = 0;
    pb_status status = pb_invoke(w->store, start.u.func, NULL, NULL, message);
    if (w->exited) {
        *exit_code = w->exit_code;
        return PB_OK;
    }
    if (status == PB_OK) *exit_code = 0;
    return status;
}
