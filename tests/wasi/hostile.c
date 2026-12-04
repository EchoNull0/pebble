/* Calls the host functions with random arguments. The pointers lie in pages
 * grown for the purpose, at their edges or past the end of the memory, so the
 * program itself stays intact. Nothing it prints is compared: it is run under
 * the sanitizers and has to finish. */
#include <stdint.h>
#include <string.h>

#define IMPORT(name) __attribute__((import_module("wasi_snapshot_preview1"), import_name(#name)))
IMPORT(fd_write) int raw_write(uint32_t fd, uint32_t list, uint32_t count, uint32_t done);
IMPORT(fd_read) int raw_read(uint32_t fd, uint32_t list, uint32_t count, uint32_t done);
IMPORT(args_sizes_get) int raw_args_sizes(uint32_t count, uint32_t bytes);
IMPORT(args_get) int raw_args(uint32_t list, uint32_t buffer);
IMPORT(environ_sizes_get) int raw_environ_sizes(uint32_t count, uint32_t bytes);
IMPORT(environ_get) int raw_environ(uint32_t list, uint32_t buffer);
IMPORT(clock_res_get) int raw_resolution(uint32_t id, uint32_t at);
IMPORT(clock_time_get) int raw_time(uint32_t id, uint64_t precision, uint32_t at);
IMPORT(random_get) int raw_random(uint32_t at, uint32_t length);
IMPORT(fd_fdstat_get) int raw_fdstat(uint32_t fd, uint32_t at);
IMPORT(fd_close) int raw_close(uint32_t fd);

static uint32_t state = 12345, base, end;

static uint32_t next(void) {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

static uint32_t pointer(void) {
    switch (next() % 6) {
    case 0: return end - next() % 40;
    case 1: return end + next() % 40;
    case 2: return 0xffffffffu - next() % 40;
    case 3: return next() | 0x80000000u;
    default: return base + next() % (end - base);
    }
}

static uint32_t length(void) {
    switch (next() % 4) {
    case 0: return next();
    case 1: return end - base;
    default: return next() % 64;
    }
}

int main(void) {
    base = (uint32_t)__builtin_wasm_memory_grow(0, 2) * 65536u;
    end = base + 2 * 65536u;
    for (int i = 0; i < 200000; i++) {
        /* A few iovecs, somewhere in the grown pages. */
        uint32_t list = base + next() % 1000;
        for (int k = 0; k < 4; k++) {
            uint32_t pair[2] = {pointer(), length()};
            memcpy((void *)(uintptr_t)(list + 8u * (uint32_t)k), pair, sizeof pair);
        }
        if (next() % 8 == 0) list = pointer();
        uint32_t count = next() % 8 == 0 ? next() | 0x1000000u : next() % 5;
        uint32_t fd = next() % 6;
        switch (next() % 10) {
        case 0:
            if (next() % 16 == 0) raw_write(fd, list, count, pointer());
            break;
        case 1: raw_read(fd, list, count, pointer()); break;
        case 2: raw_args_sizes(pointer(), pointer()); break;
        case 3: raw_args(pointer(), pointer()); break;
        case 4: raw_environ_sizes(pointer(), pointer()); break;
        case 5: raw_environ(pointer(), pointer()); break;
        case 6: raw_resolution(next() % 4, pointer()); raw_time(next() % 4, next(), pointer()); break;
        case 7: raw_random(pointer(), length()); break;
        case 8: raw_fdstat(fd, pointer()); break;
        default:
            if (i > 150000 && next() % 1000 == 0) raw_close(next() % 5);
        }
    }
    return 0;
}
