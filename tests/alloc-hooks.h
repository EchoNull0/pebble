/* Forced into every translation unit of the allocation tests (-include), so that
 * the library's allocations can be counted and made to fail. Apple's clang has
 * no LeakSanitizer and its linker no --wrap. */
#ifndef PEBBLE_ALLOC_HOOKS_H
#define PEBBLE_ALLOC_HOOKS_H

#include <stdlib.h>

void *pb_test_malloc(size_t size);
void *pb_test_calloc(size_t count, size_t size);
void *pb_test_realloc(void *p, size_t size);
void pb_test_free(void *p);

/* Blocks allocated and not yet freed. */
long pb_test_live(void);
/* Makes the nth allocation from now fail, once. 0 cancels. */
void pb_test_fail_at(long n);
/* Allocations attempted, and whether the requested failure has happened. */
long pb_test_attempts(void);
int pb_test_failed(void);

#define malloc(n) pb_test_malloc(n)
#define calloc(n, size) pb_test_calloc(n, size)
#define realloc(p, n) pb_test_realloc(p, n)
#define free(p) pb_test_free(p)

#endif
