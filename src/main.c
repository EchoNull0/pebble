/* usage: pebble check FILE...
 * Prints one line per file: "ok", "malformed: ..." or "invalid: ...".
 *        pebble run FILE EXPORT [ARG...]
 * Calls an exported function of a module that imports nothing.
 *        pebble wasi [--env NAME=VALUE]... FILE [ARG...]
 * Runs a WASI program. Its exit code becomes pebble's; a trap exits with 134.
 *        pebble script
 * Reads commands from standard input; see script.c. */
#include "file.h"
#include "module.h"
#include "run.h"
#include "script.h"
#include "validate.h"

#include <string.h>

static int check(const uint8_t *bytes, size_t size) {
    pb_module m;
    pb_error e;
    int decoded = pb_decode(bytes, size, &m, &e);
    if (decoded == PB_NO_MEMORY) {
        puts("error: out of memory");
        return 2;
    }
    if (decoded != 0) {
        printf("malformed: %s (at byte %zu)\n", e.message, e.offset);
        return 1;
    }
    pb_invalid why;
    int status = 0;
    int checked = pb_validate(&m, &why);
    if (checked == 0) {
        puts("ok");
    } else if (checked == PB_NO_MEMORY) {
        status = 2;
        puts("error: out of memory");
    } else {
        status = 1;
        printf("invalid: %s", why.message);
        if (why.in_code) printf(" (function %u, instruction %u)", why.func, why.instr);
        putchar('\n');
    }
    pb_module_free(&m);
    return status;
}

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "script") == 0) return pb_script(stdin, stdout);
    if (argc >= 4 && strcmp(argv[1], "run") == 0)
        return pb_run(argv[2], argv[3], argc - 4, argv + 4);
    if (argc >= 3 && strcmp(argv[1], "wasi") == 0) {
        int first = 2, envc = 0;
        /* The --env values are gathered at the front of the same array. */
        const char **env = (const char **)argv + 2;
        while (first + 1 < argc && strcmp(argv[first], "--env") == 0) {
            env[envc++] = argv[first + 1];
            first += 2;
        }
        if (first < argc)
            return pb_run_wasi(argv[first], argc - first, (const char *const *)argv + first,
                               envc, env);
    }
    if (argc < 3 || strcmp(argv[1], "check") != 0) {
        fprintf(stderr,
                "usage: %s check FILE... | %s run FILE EXPORT [ARG...]\n"
                "       %s wasi [--env NAME=VALUE]... FILE [ARG...] | %s script\n",
                argv[0], argv[0], argv[0], argv[0]);
        return 2;
    }
    int status = 0;
    for (int i = 2; i < argc; i++) {
        size_t size;
        uint8_t *bytes = read_file(argv[i], &size);
        if (!bytes) {
            fprintf(stderr, "cannot read %s\n", argv[i]);
            return 2;
        }
        status |= check(bytes, size);
        free(bytes);
    }
    return status;
}
