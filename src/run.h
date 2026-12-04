#ifndef PEBBLE_RUN_H
#define PEBBLE_RUN_H

/* Returns the process exit status: 0, 1 for a trap, 2 for anything else. */
int pb_run(const char *path, const char *name, int nargs, char **args);

#endif
