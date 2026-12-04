/* A small part of WASI preview 1: arguments, environment, the three standard
 * streams, clocks, random bytes and exit. There is no file system.
 *
 * Needs POSIX. */
#ifndef PEBBLE_WASI_H
#define PEBBLE_WASI_H

#include "exec.h"

typedef struct pb_wasi pb_wasi;

typedef struct {
    int argc;
    const char *const *argv;
    int envc;
    const char *const *env; /* "NAME=value" */
    int fds[3];             /* host descriptors behind the guest's 0, 1 and 2 */
} pb_wasi_config;

/* The configuration's strings must outlive the result, and the result must
 * outlive every call into the store. NULL when out of memory. */
pb_wasi *pb_wasi_new(pb_store *s, const pb_wasi_config *config);
void pb_wasi_free(pb_wasi *w);

/* A pb_resolver whose context is the pb_wasi. */
int pb_wasi_resolve(void *context, pb_bytes module, pb_bytes name, pb_extern *out);

/* Calls the "_start" export of an instance linked through pb_wasi_resolve, with
 * its exported "memory". Returns PB_OK and the exit code when the program
 * returns or exits, PB_TRAP when it traps, and PB_UNLINKABLE when the instance
 * lacks either export. */
pb_status pb_wasi_start(pb_wasi *w, pb_instance *in, uint32_t *exit_code, const char **message);

#endif
