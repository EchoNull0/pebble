/* Decoded form of a binary module: WebAssembly 1.0, plus the later additions
 * that C compilers emit by default. */
#ifndef PEBBLE_MODULE_H
#define PEBBLE_MODULE_H

#include <stddef.h>
#include <stdint.h>

enum { PB_I32 = 0x7f, PB_I64 = 0x7e, PB_F32 = 0x7d, PB_F64 = 0x7c, PB_VOID = 0x40 };
/* Instructions behind the 0xfc prefix keep it as their op and put the number
 * that follows in u.index: 0 to 7 are the saturating truncations. */
enum { PB_PREFIX = 0xfc, PB_MEMORY_COPY = 10, PB_MEMORY_FILL = 11 };

enum { PB_EXT_FUNC, PB_EXT_TABLE, PB_EXT_MEMORY, PB_EXT_GLOBAL };

typedef struct {
    const uint8_t *ptr; /* points into the input buffer, not NUL terminated */
    uint32_t len;
} pb_bytes;

typedef struct {
    uint32_t nparams, nresults;
    const uint8_t *params, *results; /* value types */
} pb_functype;

typedef struct {
    uint32_t min, max;
    int has_max;
} pb_limits;

typedef struct {
    uint8_t type;
    uint8_t is_mutable;
} pb_globaltype;

typedef struct {
    uint8_t op;
    union {
        uint32_t index; /* br, br_if, call, call_indirect (type), local.*, global.* */
        uint32_t i32;   /* i32.const */
        uint64_t i64;   /* i64.const */
        uint32_t f32;   /* f32.const, raw bits */
        uint64_t f64;   /* f64.const, raw bits */
        struct {
            uint32_t align, offset;
        } mem; /* loads and stores */
        struct {
            uint32_t end;   /* index of the matching end */
            uint32_t other; /* if: index of else, or 0 when there is none */
            uint8_t type;   /* result type or PB_VOID */
        } block; /* block, loop, if */
        struct {
            const uint32_t *labels; /* count entries followed by the default */
            uint32_t count;
        } table; /* br_table */
    } u;
} pb_instr;

typedef struct {
    const pb_instr *code; /* the last instruction is the closing end */
    uint32_t len;
} pb_expr;

typedef struct {
    pb_bytes module, name;
    uint8_t kind;
    union {
        uint32_t type_index;
        pb_limits limits; /* table or memory */
        pb_globaltype global;
    } u;
} pb_import;

typedef struct {
    pb_bytes name;
    uint8_t kind;
    uint32_t index;
} pb_export;

typedef struct {
    pb_globaltype type;
    pb_expr init;
} pb_global;

typedef struct {
    uint32_t table;
    pb_expr offset;
    uint32_t count;
    const uint32_t *funcs;
} pb_elem;

typedef struct {
    uint32_t memory;
    pb_expr offset;
    pb_bytes init;
} pb_data;

typedef struct {
    uint32_t count;
    uint8_t type;
} pb_localrun;

typedef struct {
    uint32_t nruns;
    const pb_localrun *runs;
    uint32_t nlocals; /* sum of run counts, parameters not included */
    pb_expr body;
} pb_code;

typedef struct pb_chunk pb_chunk;

typedef struct {
    uint32_t ntypes, nimports, nfuncs, ntables, nmemories, nglobals;
    uint32_t nexports, nelems, ncodes, ndata;
    const pb_functype *types;
    const pb_import *imports;
    const uint32_t *funcs; /* type index of each defined function */
    const pb_limits *tables;
    const pb_limits *memories;
    const pb_global *globals;
    const pb_export *exports;
    const pb_elem *elems;
    const pb_code *codes;
    const pb_data *data;
    int has_start;
    uint32_t start;
    pb_chunk *chunks; /* owns every allocation above */
} pb_module;

typedef struct {
    const char *message; /* wording follows the spec test suite */
    size_t offset;
} pb_error;

/* Returned by the decoder and the validator when an allocation fails, which says
 * nothing about the module. */
#define PB_NO_MEMORY (-2)

/* Returns 0 on success, -1 for a malformed module or PB_NO_MEMORY. The input
 * buffer must outlive the module. On failure the module is left empty and does
 * not need freeing. */
int pb_decode(const uint8_t *bytes, size_t size, pb_module *out, pb_error *err);
void pb_module_free(pb_module *m);

#endif
