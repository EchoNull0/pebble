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

/* What translating one function body needs to know about it. */
typedef struct {
    uint32_t max_height; /* upper bound of the operand stack height */
} pb_funcinfo;

typedef struct {
    pb_funcinfo *funcs; /* one per defined function */
    uint32_t nfuncs;
} pb_analysis;

/* Returns 0 when the module is valid, -1 when it is not or PB_NO_MEMORY. */
int pb_validate(const pb_module *m, pb_invalid *why);

/* Like pb_validate, and also fills out when the module is valid. On failure
 * out is left empty. */
int pb_analyze(const pb_module *m, pb_invalid *why, pb_analysis *out);
void pb_analysis_free(pb_analysis *a);

#endif
