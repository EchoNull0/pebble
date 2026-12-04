/* Translation of validated function bodies into the code the interpreter runs.
 *
 * WebAssembly's operand stack has a height known at every instruction, so each
 * stack position is a fixed slot of the frame, after the parameters and locals.
 * Instructions here name their operand and result slots directly. Reading a
 * local or a constant usually costs nothing: the instruction that consumes it
 * refers to the local, or carries the constant. */
#ifndef PEBBLE_COMPILE_H
#define PEBBLE_COMPILE_H

#include "validate.h"

/* Numeric operators and loads and stores keep their WebAssembly opcode. */
enum {
    OP_IMM = 0x100,    /* + opcode: the second operand is b, sign extended */
    OP_BR_CMP = 0x200, /* + i32 comparison: branch to d when a ? fp[b] */
    OP_BR_CMP_IMM = 0x300, /* the same with b as the second operand */
    OP_MOVE = 0x400,   /* d = a */
    OP_CONST,          /* d = a | b << 32 */
    OP_JUMP,           /* continue at d */
    OP_JUMP_IF,        /* if a is nonzero */
    OP_JUMP_UNLESS,
    OP_JUMP_TABLE,     /* index a, b labels: the b + 1 jumps that follow */
    OP_RETURN,
    OP_RETURN_VALUE,   /* with a */
    OP_CALL,           /* function a, arguments and result from d */
    OP_CALL_INDIRECT,  /* type a, table index b, arguments and result from d */
    OP_SELECT,         /* unless a is nonzero, d = b */
    OP_GLOBAL_GET,     /* d = global a */
    OP_GLOBAL_SET,     /* global a = b */
    OP_MEMORY_SIZE,    /* d */
    OP_MEMORY_GROW,    /* d = grow by a */
    OP_UNREACHABLE,
    OP_MEMORY_COPY,    /* b bytes from address a to address d */
    OP_MEMORY_FILL,    /* b bytes at address d, with the byte in a */
    OP_TRUNC_SAT,      /* + 0 to 7, in the order of their numbers after 0xfc */
    OP_TRUNC_SAT_LAST = OP_TRUNC_SAT + 7,
    OP_COUNT
};

/* Operands are slot numbers unless noted. Loads read address a with offset b
 * into d; stores write d to address a with offset b. */
typedef struct {
    uint16_t op;
    uint32_t d, a, b;
} pb_op;

typedef struct {
    pb_op *code;
    uint64_t frame_slots; /* parameters, locals and the deepest operand stack */
} pb_compiled;

/* Translates defined function index of a module that pb_analyze accepted.
 * Returns 0, or PB_NO_MEMORY. The caller frees out->code. */
int pb_compile(const pb_module *m, const pb_functype *const *func_types, uint32_t index,
               uint32_t max_height, pb_compiled *out);

#endif
