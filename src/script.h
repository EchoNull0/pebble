#ifndef PEBBLE_SCRIPT_H
#define PEBBLE_SCRIPT_H

#include <stdio.h>

/* Runs the line protocol that tools/run-spec-tests.py speaks: one command per
 * line on in, one reply per line on out. Returns a process exit status. */
int pb_script(FILE *in, FILE *out);

#endif
