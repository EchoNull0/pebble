/* Static checks of a decoded module against the WebAssembly 1.0 rules. */
#ifndef PEBBLE_VALIDATE_H
#define PEBBLE_VALIDATE_H

#include "module.h"

typedef struct {
    const char *message; /* wording follows the spec test suite */
    int in_code;         /* nonzero when func and instr are meaningful */
    uint32_t func;       /* index among the defined functions */
    uint32_t instr;      /* instruction index within its body */
} pb_invalid;

/* Returns 0 when the module is valid. */
int pb_validate(const pb_module *m, pb_invalid *why);

#endif
