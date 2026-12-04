/* The host functions called directly, mostly with arguments the C library never
 * passes. The expected output is calls.expected: runtimes differ here. */
#include <stdint.h>
#include <stdio.h>
#include <wasi/api.h>

#define IMPORT(name) __attribute__((import_module("wasi_snapshot_preview1"), import_name(#name)))
IMPORT(fd_write) int raw_write(int fd, uint32_t list, uint32_t count, uint32_t done);
IMPORT(fd_read) int raw_read(int fd, uint32_t list, uint32_t count, uint32_t done);
IMPORT(args_sizes_get) int raw_args_sizes(uint32_t count, uint32_t bytes);
IMPORT(args_get) int raw_args(uint32_t list, uint32_t buffer);
IMPORT(environ_get) int raw_environ(uint32_t list, uint32_t buffer);
IMPORT(clock_time_get) int raw_time(uint32_t id, uint64_t precision, uint32_t at);
IMPORT(random_get) int raw_random(uint32_t at, uint32_t length);
IMPORT(fd_fdstat_get) int raw_fdstat(int fd, uint32_t at);
IMPORT(fd_close) int raw_close(int fd);
IMPORT(fd_seek) int raw_seek(int fd, int64_t offset, int whence, uint32_t at);
IMPORT(fd_prestat_get) int raw_prestat(int fd, uint32_t at);

#define SHOW(call) printf("%s -> %d\n", #call, call)
#define AT(p) ((uint32_t)(uintptr_t)(p))

int main(void) {
    uint32_t end = (uint32_t)__builtin_wasm_memory_size(0) * 65536u;
    static uint32_t out, other;
    static uint64_t when;
    static char text[] = "direct\n", input[8];
    static struct { uint32_t at, length; } list[2], bad[2], wrap, empty;
    list[0].at = AT(text), list[0].length = 3;
    list[1].at = AT(text) + 3, list[1].length = 4;
    /* A good pair before a bad one: nothing may be written. */
    bad[0] = list[0], bad[1].at = end - 2, bad[1].length = 3;
    wrap.at = 0xfffffff0u, wrap.length = 0x20;
    empty.at = end, empty.length = 0;

    fflush(stdout);
    int written = raw_write(1, AT(list), 2, AT(&out));
    printf("write -> %d, %u bytes\n", written, (unsigned)out);
    out = 99;
    fflush(stdout);
    SHOW(raw_write(1, AT(bad), 2, AT(&out)));
    SHOW(raw_write(1, AT(&wrap), 1, AT(&out)));
    SHOW(raw_write(1, end - 4, 1, AT(&out)));
    SHOW(raw_write(1, AT(list), 0x20000000u, AT(&out)));
    SHOW(raw_write(1, AT(list), 2, end - 3));
    SHOW(raw_write(0, AT(list), 1, AT(&out)));
    SHOW(raw_write(3, AT(list), 1, AT(&out)));
    SHOW(raw_write(-1, AT(list), 1, AT(&out)));
    printf("out still %u\n", (unsigned)out);
    SHOW(raw_write(1, AT(&empty), 1, AT(&out)));

    /* A failed read consumes nothing. */
    static struct { uint32_t at, length; } into;
    into.at = AT(input), into.length = 4;
    SHOW(raw_read(0, AT(&into), 1, end));
    SHOW(raw_read(1, AT(&into), 1, AT(&out)));
    int got = raw_read(0, AT(&into), 1, AT(&out));
    printf("read -> %d, %u bytes [%.4s]\n", got, (unsigned)out, input);

    /* One read fills only the first buffer, so it cannot block with data in hand. */
    static struct { uint32_t at, length; } halves[2];
    halves[0].at = AT(input), halves[0].length = 2;
    halves[1].at = AT(input) + 2, halves[1].length = 2;
    got = raw_read(0, AT(halves), 2, AT(&out));
    printf("read -> %d, %u bytes [%.4s]\n", got, (unsigned)out, input);

    SHOW(raw_args_sizes(end - 3, AT(&other)));
    SHOW(raw_args_sizes(AT(&out), end));
    SHOW(raw_args(end - 2, AT(input)));
    SHOW(raw_args(AT(&out), end - 1));
    SHOW(raw_environ(end, end));
    SHOW(raw_time(0, 0, end - 7));
    SHOW(raw_time(9, 0, AT(&when)));
    SHOW(raw_random(end - 1, 2));
    SHOW(raw_random(end, 0));
    SHOW(raw_random(16, 0xffffffffu));
    SHOW(raw_fdstat(1, end - 23));
    SHOW(raw_fdstat(7, AT(input)));
    SHOW(raw_seek(1, 0, 1, AT(&when)));
    SHOW(raw_seek(5, 0, 1, AT(&when)));
    SHOW(raw_prestat(3, AT(&when)));
    /* More bytes in all than the result can count. */
    static struct { uint32_t at, length; } many[65537];
    for (int i = 0; i < 65537; i++) many[i].length = 65536;
    SHOW(raw_write(1, AT(many), 65537, AT(&out)));

    SHOW(raw_close(0));
    SHOW(raw_close(0));
    SHOW(raw_read(0, AT(&into), 1, AT(&out)));
    SHOW(raw_close(3));
    return 0;
}
