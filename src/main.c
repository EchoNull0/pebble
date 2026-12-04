/* usage: pebble decode FILE...
 * Prints one line per file: "ok" or the decode error. */
#include "file.h"
#include "module.h"

#include <string.h>

int main(int argc, char **argv) {
    if (argc < 3 || strcmp(argv[1], "decode") != 0) {
        fprintf(stderr, "usage: %s decode FILE...\n", argv[0]);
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
        pb_module m;
        pb_error e;
        if (pb_decode(bytes, size, &m, &e) == 0) {
            puts("ok");
            pb_module_free(&m);
        } else {
            printf("%s (at byte %zu)\n", e.message, e.offset);
            status = 1;
        }
        free(bytes);
    }
    return status;
}
