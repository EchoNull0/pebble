#ifndef PEBBLE_RUN_H
#define PEBBLE_RUN_H

/* Returns the process exit status: 0, 1 for a trap, 2 for anything else. */
int pb_run(const char *path, const char *name, int nargs, char **args);

/* Returns the program's exit code (255 for larger ones), 134 for a trap, 2 for
 * anything else. argv is the program's, its name first. */
int pb_run_wasi(const char *path, int argc, const char *const *argv, int envc,
                const char *const *env);

#endif
