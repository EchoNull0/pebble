/* One pass over a body, tracking where each operand stack value currently is.
 * A value read from a local or a constant is not copied to its slot until
 * something needs it there. Code that cannot be reached is not translated. */
#include "compile.h"

#include <stdlib.h>

#define NONE UINT32_MAX
/* At most this many values from the top of the stack may be away from their
 * slots, which bounds the search a write to a local has to make. */
#define LAZY 8

enum { IN_SLOT, IN_LOCAL, IS_CONST };

typedef struct {
    uint8_t where;
    uint64_t value; /* local index or constant */
} operand;

typedef struct {
    uint8_t op;      /* the opcode that opened the frame; 0 for the body */
    uint8_t arity;   /* results */
    uint32_t height; /* operand stack height on entry */
    uint32_t start;  /* loops: where a branch goes */
    uint32_t exits;  /* other frames: jumps to the end, chained through d */
    uint32_t skip;   /* if: the jump taken when the condition is false */
} control;

typedef struct {
    pb_op *code;
    uint32_t len, cap;
    operand *stack;
    uint32_t height, settled; /* values below settled are in their slots */
    control *frames;
    uint32_t nframes, frames_cap;
    uint32_t first;    /* slot of the bottom of the operand stack */
    uint32_t producer; /* the last instruction, if it just computed d */
    int failed;        /* out of memory */
} compiler;

static uint32_t emit(compiler *c, uint32_t op, uint32_t d, uint32_t a, uint32_t b) {
    c->producer = NONE;
    if (c->len == c->cap) {
        uint32_t next = c->cap ? c->cap * 2 : 64;
        pb_op *code = next > c->cap && next < NONE ? realloc(c->code, (size_t)next * sizeof *code)
                                                   : NULL;
        if (!code) {
            c->failed = 1;
            return 0; /* the caller stops after this instruction */
        }
        c->code = code;
        c->cap = next;
    }
    c->code[c->len] = (pb_op){(uint16_t)op, d, a, b};
    return c->len++;
}

/* An instruction whose only effect on the frame is to write d. */
static void produce(compiler *c, uint32_t op, uint32_t d, uint32_t a, uint32_t b) {
    uint32_t at = emit(c, op, d, a, b);
    if (!c->failed) c->producer = at;
}

/* ---- the operand stack ---- */

static uint32_t slot(const compiler *c, uint32_t position) { return c->first + position; }

/* Writes the value at a stack position to any slot. */
static void copy_to(compiler *c, uint32_t position, uint32_t dst) {
    operand v = c->stack[position];
    if (v.where == IS_CONST)
        produce(c, OP_CONST, dst, (uint32_t)v.value, (uint32_t)(v.value >> 32));
    else
        produce(c, OP_MOVE, dst, v.where == IN_LOCAL ? (uint32_t)v.value : slot(c, position), 0);
}

static void settle(compiler *c, uint32_t position) {
    if (c->stack[position].where == IN_SLOT) return;
    copy_to(c, position, slot(c, position));
    c->stack[position].where = IN_SLOT;
}

static void settle_all(compiler *c) {
    while (c->settled < c->height) settle(c, c->settled++);
}

static void push(compiler *c, uint8_t where, uint64_t value) {
    c->stack[c->height++] = (operand){where, value};
    if (where == IN_SLOT && c->settled == c->height - 1) c->settled = c->height;
    while (c->height - c->settled > LAZY) settle(c, c->settled++);
}

static void drop(compiler *c, uint32_t count) {
    c->height -= count;
    if (c->settled > c->height) c->settled = c->height;
}

/* The slot an instruction can read the value at a position from. */
static uint32_t use(compiler *c, uint32_t position) {
    if (c->stack[position].where == IN_LOCAL) return (uint32_t)c->stack[position].value;
    settle(c, position);
    return slot(c, position);
}

/* Replaces the top count values with one computed by an instruction. */
static void result(compiler *c, uint32_t count, uint32_t op, uint32_t a, uint32_t b) {
    drop(c, count);
    produce(c, op, slot(c, c->height), a, b);
    push(c, IN_SLOT, 0);
}

static int has_immediate(uint8_t op) {
    return (op >= 0x46 && op <= 0x4f) || (op >= 0x51 && op <= 0x5a) ||
           (op >= 0x6a && op <= 0x6c) || (op >= 0x71 && op <= 0x76) ||
           (op >= 0x7c && op <= 0x7e) || (op >= 0x83 && op <= 0x88);
}

static void binary(compiler *c, uint8_t op) {
    uint32_t y = c->height - 1, x = y - 1;
    operand v = c->stack[y];
    int narrow = op <= 0x4f || (op >= 0x6a && op <= 0x78); /* i32 operands */
    if (v.where == IS_CONST && has_immediate(op) &&
        (narrow || v.value == (uint64_t)(int64_t)(int32_t)(uint32_t)v.value)) {
        uint32_t a = use(c, x);
        result(c, 2, OP_IMM + (uint32_t)op, a, (uint32_t)v.value);
    } else {
        uint32_t a = use(c, x);
        uint32_t b = use(c, y);
        result(c, 2, op, a, b);
    }
}

static void unary(compiler *c, uint32_t op) {
    uint32_t a = use(c, c->height - 1);
    result(c, 1, op, a, 0);
}

static void numeric(compiler *c, uint8_t op) {
    if (op == 0x45 || op == 0x50) unary(c, op);
    else if (op <= 0x66) binary(c, op);
    else if (op <= 0x69) unary(c, op);
    else if (op <= 0x78) binary(c, op);
    else if (op <= 0x7b) unary(c, op);
    else if (op <= 0x8a) binary(c, op);
    else if (op <= 0x91) unary(c, op);
    else if (op <= 0x98) binary(c, op);
    else if (op <= 0x9f) unary(c, op);
    else if (op <= 0xa6) binary(c, op);
    /* i32 slots already have a zero upper half, and reinterpretation keeps the
     * bits, so these change nothing. */
    else if ((op != 0xad && op < 0xbc) || op >= 0xc0) unary(c, op);
}

static void set_local(compiler *c, uint32_t local) {
    uint32_t top = c->height - 1;
    int aliased = 0;
    for (uint32_t i = c->settled; i < top; i++)
        aliased |= c->stack[i].where == IN_LOCAL && c->stack[i].value == local;
    if (!aliased && c->stack[top].where == IN_SLOT && c->producer != NONE &&
        c->code[c->producer].d == slot(c, top)) {
        /* Have the instruction that computed the value write the local. */
        c->code[c->producer].d = local;
        c->producer = NONE;
    } else {
        for (uint32_t i = c->settled; aliased && i < top; i++)
            if (c->stack[i].where == IN_LOCAL && c->stack[i].value == local) settle(c, i);
        if (c->stack[top].where != IN_LOCAL || c->stack[top].value != local) copy_to(c, top, local);
        c->producer = NONE;
    }
    drop(c, 1);
}

/* ---- branches ---- */

/* A condition popped off the stack: either a slot to test for zero, or an i32
 * comparison that has not been emitted. */
typedef struct {
    uint32_t op; /* OP_JUMP_IF, OP_JUMP_UNLESS, OP_BR_CMP + x or OP_BR_CMP_IMM + x */
    uint32_t a, b;
} condition;

static condition take_condition(compiler *c) {
    uint32_t top = c->height - 1;
    if (c->stack[top].where == IN_SLOT && c->producer != NONE &&
        c->code[c->producer].d == slot(c, top)) {
        pb_op last = c->code[c->producer];
        uint32_t base = last.op & 0xff00u, op = last.op & 0xffu;
        condition made = {0, last.a, last.b};
        if (last.op == 0x45) made.op = OP_JUMP_UNLESS;
        else if ((base == 0 || base == OP_IMM) && op >= 0x46 && op <= 0x4f)
            made.op = (base ? OP_BR_CMP_IMM : OP_BR_CMP) + op;
        if (made.op) {
            c->len = c->producer;
            c->producer = NONE;
            drop(c, 1);
            return made;
        }
    }
    uint32_t a = use(c, top);
    drop(c, 1);
    return (condition){OP_JUMP_IF, a, 0};
}

static condition negate(condition k) {
    /* eq ne lt_s lt_u gt_s gt_u le_s le_u ge_s ge_u */
    static const uint8_t inverse[] = {0x47, 0x46, 0x4e, 0x4f, 0x4c, 0x4d, 0x4a, 0x4b, 0x48, 0x49};
    if (k.op == OP_JUMP_IF) k.op = OP_JUMP_UNLESS;
    else if (k.op == OP_JUMP_UNLESS) k.op = OP_JUMP_IF;
    else k.op = (k.op & 0xff00u) + inverse[(k.op & 0xffu) - 0x46];
    return k;
}

/* Points every jump in a chain at the next instruction. */
static void land(compiler *c, uint32_t chain) {
    while (chain != NONE && !c->failed) {
        uint32_t next = c->code[chain].d;
        c->code[chain].d = c->len;
        chain = next;
    }
    c->producer = NONE;
}

/* Adds an emitted jump to the branches going to a frame's label. */
static void aim(compiler *c, control *f, uint32_t jump) {
    if (c->failed) return;
    if (f->op == 0x03) {
        c->code[jump].d = f->start;
    } else {
        c->code[jump].d = f->exits;
        f->exits = jump;
    }
}

static void emit_return(compiler *c, uint8_t arity) {
    if (arity) {
        uint32_t a = use(c, c->height - 1);
        emit(c, OP_RETURN_VALUE, 0, a, 0);
    } else {
        emit(c, OP_RETURN, 0, 0, 0);
    }
}

/* Whether branching to f takes more than a jump. */
static int needs_work(const compiler *c, const control *f) {
    if (f->op == 0) return 1; /* the body's label returns */
    if (f->op == 0x03 || !f->arity) return 0;
    return c->height - 1 != f->height || c->stack[c->height - 1].where != IN_SLOT;
}

/* Emits an unconditional branch, leaving the stack as it was. */
static void branch(compiler *c, uint32_t depth) {
    control *f = &c->frames[c->nframes - 1 - depth];
    if (f->op == 0) {
        if (!f->arity) {
            emit(c, OP_RETURN, 0, 0, 0);
            return;
        }
        /* use() would record a move that only this path makes. */
        operand v = c->stack[c->height - 1];
        uint32_t from = v.where == IN_LOCAL ? (uint32_t)v.value : slot(c, c->height - 1);
        if (v.where == IS_CONST) copy_to(c, c->height - 1, from);
        emit(c, OP_RETURN_VALUE, 0, from, 0);
        return;
    }
    if (needs_work(c, f)) copy_to(c, c->height - 1, slot(c, f->height));
    aim(c, f, emit(c, OP_JUMP, 0, 0, 0));
}

static void branch_if(compiler *c, uint32_t depth) {
    condition k = take_condition(c);
    control *f = &c->frames[c->nframes - 1 - depth];
    if (!needs_work(c, f)) {
        aim(c, f, emit(c, k.op, 0, k.a, k.b));
        return;
    }
    k = negate(k);
    uint32_t over = emit(c, k.op, NONE, k.a, k.b);
    branch(c, depth);
    land(c, over);
}

static void branch_table(compiler *c, const pb_instr *in) {
    uint32_t index = use(c, c->height - 1);
    drop(c, 1);
    uint32_t count = in->u.table.count;
    emit(c, OP_JUMP_TABLE, 0, index, count);
    uint32_t table = c->len;
    for (uint32_t i = 0; i <= count && !c->failed; i++) emit(c, OP_JUMP, NONE, 0, 0);
    for (uint32_t i = 0; i <= count && !c->failed; i++) {
        uint32_t depth = in->u.table.labels[i];
        control *f = &c->frames[c->nframes - 1 - depth];
        if (!needs_work(c, f)) {
            aim(c, f, table + i);
        } else {
            land(c, table + i); /* its d is NONE, a chain of one */
            branch(c, depth);
        }
    }
}

static void open_frame(compiler *c, uint8_t op, uint8_t arity, uint32_t skip) {
    if (c->nframes == c->frames_cap) {
        uint32_t next = c->frames_cap ? c->frames_cap * 2 : 16;
        control *frames = next > c->frames_cap
                              ? realloc(c->frames, (size_t)next * sizeof *frames)
                              : NULL;
        if (!frames) {
            c->failed = 1;
            return;
        }
        c->frames = frames;
        c->frames_cap = next;
    }
    c->frames[c->nframes++] = (control){op, arity, c->height, c->len, NONE, skip};
    c->producer = NONE;
}

/* ---- instructions ---- */

static void call(compiler *c, const pb_functype *t, uint32_t op, uint32_t a, uint32_t b) {
    settle_all(c);
    drop(c, t->nparams);
    emit(c, op, slot(c, c->height), a, b);
    if (t->nresults) push(c, IN_SLOT, 0);
}

/* Returns nonzero when the instructions that follow cannot be reached. */
static int instruction(compiler *c, const pb_module *m, const pb_functype *const *func_types,
                       const pb_instr *in) {
    switch (in->op) {
    case 0x00: emit(c, OP_UNREACHABLE, 0, 0, 0); return 1;
    case 0x01: break;
    case 0x02: case 0x03:
        settle_all(c);
        open_frame(c, in->op, in->op == 0x02 && in->u.block.type != PB_VOID, NONE);
        /* A loop's label takes no value, but the loop may leave one. */
        if (in->op == 0x03 && !c->failed)
            c->frames[c->nframes - 1].arity = in->u.block.type != PB_VOID;
        break;
    case 0x04: {
        condition k = negate(take_condition(c));
        settle_all(c);
        uint32_t skip = emit(c, k.op, NONE, k.a, k.b);
        open_frame(c, in->op, in->u.block.type != PB_VOID, skip);
        break;
    }
    case 0x0c: branch(c, in->u.index); return 1;
    case 0x0d: branch_if(c, in->u.index); break;
    case 0x0e: branch_table(c, in); return 1;
    case 0x0f: emit_return(c, c->frames[0].arity); return 1;
    case 0x10: {
        const pb_functype *t = func_types[in->u.index];
        call(c, t, OP_CALL, in->u.index, 0);
        break;
    }
    case 0x11: {
        uint32_t index = use(c, c->height - 1);
        drop(c, 1);
        call(c, &m->types[in->u.index], OP_CALL_INDIRECT, in->u.index, index);
        break;
    }
    case 0x1a: drop(c, 1); c->producer = NONE; break;
    case 0x1b: {
        uint32_t cond = use(c, c->height - 1);
        uint32_t other = use(c, c->height - 2);
        drop(c, 2);
        settle(c, c->height - 1);
        emit(c, OP_SELECT, slot(c, c->height - 1), cond, other);
        break;
    }
    case 0x20: push(c, IN_LOCAL, in->u.index); c->producer = NONE; break;
    case 0x21: set_local(c, in->u.index); break;
    case 0x22: set_local(c, in->u.index); push(c, IN_LOCAL, in->u.index); break;
    case 0x23: result(c, 0, OP_GLOBAL_GET, in->u.index, 0); break;
    case 0x24: {
        uint32_t b = use(c, c->height - 1);
        drop(c, 1);
        emit(c, OP_GLOBAL_SET, 0, in->u.index, b);
        break;
    }
    case 0x3f: result(c, 0, OP_MEMORY_SIZE, 0, 0); break;
    case 0x40: {
        uint32_t a = use(c, c->height - 1);
        result(c, 1, OP_MEMORY_GROW, a, 0);
        break;
    }
    case 0x41: push(c, IS_CONST, in->u.i32); c->producer = NONE; break;
    case 0x42: push(c, IS_CONST, in->u.i64); c->producer = NONE; break;
    case 0x43: push(c, IS_CONST, in->u.f32); c->producer = NONE; break;
    case 0x44: push(c, IS_CONST, in->u.f64); c->producer = NONE; break;
    case PB_PREFIX:
        if (in->u.index < 8) {
            unary(c, OP_TRUNC_SAT + in->u.index);
        } else {
            uint32_t n = use(c, c->height - 1);
            uint32_t from = use(c, c->height - 2);
            uint32_t to = use(c, c->height - 3);
            drop(c, 3);
            emit(c, in->u.index == PB_MEMORY_COPY ? OP_MEMORY_COPY : OP_MEMORY_FILL, to, from, n);
        }
        break;
    default:
        if (in->op <= 0x35) { /* loads */
            uint32_t a = use(c, c->height - 1);
            result(c, 1, in->op, a, in->u.mem.offset);
        } else if (in->op <= 0x3e) { /* stores */
            uint32_t value = use(c, c->height - 1);
            uint32_t address = use(c, c->height - 2);
            drop(c, 2);
            emit(c, in->op, value, address, in->u.mem.offset);
        } else {
            numeric(c, in->op);
        }
    }
    return 0;
}

static void body(compiler *c, const pb_module *m, const pb_functype *const *func_types,
                 const pb_expr *e, uint8_t arity) {
    open_frame(c, 0, arity, NONE);
    int dead = 0;
    uint32_t nested = 0; /* frames opened inside unreachable code */
    for (uint32_t i = 0; i < e->len && !c->failed; i++) {
        const pb_instr *in = &e->code[i];
        if (dead) {
            if (in->op == 0x02 || in->op == 0x03 || in->op == 0x04) nested++;
            if (nested) {
                nested -= in->op == 0x0b;
                continue;
            }
            if (in->op != 0x05 && in->op != 0x0b) continue;
        }
        if (in->op == 0x05) { /* else */
            control *f = &c->frames[c->nframes - 1];
            if (!dead) {
                if (f->arity) settle(c, c->height - 1);
                aim(c, f, emit(c, OP_JUMP, 0, 0, 0));
            }
            land(c, f->skip);
            f->skip = NONE;
            drop(c, c->height - f->height);
            dead = 0;
        } else if (in->op == 0x0b) {
            control f = c->frames[--c->nframes];
            if (f.op == 0) {
                if (!dead) emit_return(c, f.arity);
                break;
            }
            if (!dead && f.arity) settle(c, c->height - 1);
            drop(c, c->height - f.height);
            if (f.arity) push(c, IN_SLOT, 0);
            land(c, f.skip);
            land(c, f.exits);
            dead = 0;
        } else {
            dead = instruction(c, m, func_types, in);
        }
    }
}

int pb_compile(const pb_module *m, const pb_functype *const *func_types, uint32_t index,
               uint32_t max_height, pb_compiled *out) {
    const pb_functype *t = &m->types[m->funcs[index]];
    const pb_code *code = &m->codes[index];
    uint64_t locals = (uint64_t)t->nparams + code->nlocals;
    out->frame_slots = locals + max_height;
    out->code = NULL;
    /* Slot numbers have 32 bits. A larger frame fits on no stack, so calling it
     * traps before any of its code would run. */
    if (out->frame_slots >= NONE) {
        out->frame_slots = UINT64_MAX;
        return 0;
    }

    compiler c = {.first = (uint32_t)locals, .producer = NONE};
    c.stack = calloc((size_t)max_height + 1, sizeof *c.stack);
    if (c.stack)
        body(&c, m, func_types, &code->body, t->nresults != 0);
    else
        c.failed = 1;
    free(c.stack);
    free(c.frames);
    if (c.failed) {
        free(c.code);
        return PB_NO_MEMORY;
    }
    out->code = c.code;
    return 0;
}
