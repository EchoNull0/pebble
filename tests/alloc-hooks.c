/* See alloc-hooks.h. A process that ends with blocks still allocated exits with
 * status 97. */
#include "alloc-hooks.h"

#include <stdio.h>
#include <unistd.h>

#undef malloc
#undef calloc
#undef realloc
#undef free

static long live, attempts, countdown;
static int failed;

static int fail_now(void) {
    attempts++;
    if (countdown == 0 || --countdown != 0) return 0;
    failed = 1;
    return 1;
}

void *pb_test_malloc(size_t size) {
    void *p = fail_now() ? NULL : malloc(size);
    if (p) live++;
    return p;
}

void *pb_test_calloc(size_t count, size_t size) {
    void *p = fail_now() ? NULL : calloc(count, size);
    if (p) live++;
    return p;
}

void *pb_test_realloc(void *old, size_t size) {
    void *p = fail_now() ? NULL : realloc(old, size);
    if (p && !old) live++;
    return p;
}

void pb_test_free(void *p) {
    if (p) live--;
    free(p);
}

long pb_test_live(void) { return live; }
long pb_test_attempts(void) { return attempts; }
int pb_test_failed(void) { return failed; }

void pb_test_fail_at(long n) {
    countdown = n;
    failed = 0;
}

__attribute__((destructor)) static void report(void) {
    if (live != 0) {
        fprintf(stderr, "leak: %ld blocks still allocated at exit\n", live);
        _exit(97);
    }
}
