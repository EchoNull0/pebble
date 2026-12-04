/* The interpreter. Calls between WebAssembly functions use an explicit frame
 * stack, so recursion in the guest never recurses in C. Validation has already
 * established types and index ranges; only the checks the specification makes
 * at run time remain here. */
#include "exec.h"
#include "validate.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "Pebble copies linear memory directly and needs a little-endian host"
#endif

#define PAGE_SIZE 65536u

const pb_config pb_default_config = {
    .stack_slots = 1u << 20,
    .call_depth = 1u << 16,
    .max_pages = 65536,
    .max_elements = 1u << 24,
    .fuel = 0,
};

struct pb_func {
    const pb_functype *type;
    /* Defined functions. */
    pb_instance *instance;
    const pb_code *code;
    const pb_funcinfo *info;
    /* Host functions. */
    pb_hostfn host;
    void *context;
};

struct pb_table {
    pb_func **elements; /* NULL where uninitialized */
    uint32_t size, max;
    int has_max;
};

struct pb_memory {
    uint8_t *data;
    uint32_t pages, max;
    int has_max;
};

struct pb_global_cell {
    pb_globaltype type;
    uint64_t value;
};

struct pb_instance {
    const pb_module *m;
    pb_analysis analysis;
    pb_func **funcs; /* index spaces: imports first, then definitions */
    pb_global_cell **globals;
    pb_table *table;
    pb_memory *memory;
};

/* Everything a store owns hangs on one list. */
typedef struct block block;
struct block {
    block *next;
    void (*release)(void *);
    max_align_t data[];
};

typedef struct {
    pb_func *func;
    const pb_instr *ip;
    uint64_t *locals;
} activation;

struct pb_store {
    pb_config config;
    block *blocks;
    uint64_t *stack;
    activation *frames;
};

/* ---- store ---- */

static void *own(pb_store *s, size_t size, void (*release)(void *)) {
    if (size > SIZE_MAX - sizeof(block)) return NULL;
    block *b = calloc(1, sizeof(block) + size);
    if (!b) return NULL;
    b->release = release;
    b->next = s->blocks;
    s->blocks = b;
    return b->data;
}

static void *own_array(pb_store *s, size_t count, size_t size) {
    if (count && count > SIZE_MAX / size) return NULL;
    return own(s, count * size, NULL);
}

pb_store *pb_store_new(const pb_config *config) {
    pb_store *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->config = config ? *config : pb_default_config;
    s->stack = malloc(((size_t)s->config.stack_slots + 1) * sizeof *s->stack);
    s->frames = malloc(((size_t)s->config.call_depth + 1) * sizeof *s->frames);
    if (!s->stack || !s->frames) {
        pb_store_free(s);
        return NULL;
    }
    return s;
}

void pb_store_free(pb_store *s) {
    if (!s) return;
    block *b = s->blocks;
    while (b) {
        block *next = b->next;
        if (b->release) b->release(b->data);
        free(b);
        b = next;
    }
    free(s->stack);
    free(s->frames);
    free(s);
}

static int same_values(uint32_t na, const uint8_t *a, uint32_t nb, const uint8_t *b) {
    return na == nb && (na == 0 || memcmp(a, b, na) == 0);
}

static int same_type(const pb_functype *a, const pb_functype *b) {
    return a == b || (same_values(a->nparams, a->params, b->nparams, b->params) &&
                      same_values(a->nresults, a->results, b->nresults, b->results));
}

pb_func *pb_host_func(pb_store *s, const pb_functype *type, pb_hostfn fn, void *context) {
    size_t n = (size_t)type->nparams + type->nresults;
    uint8_t *values = own_array(s, n, 1);
    pb_functype *copy = own(s, sizeof *copy, NULL);
    pb_func *f = own(s, sizeof *f, NULL);
    if (!values || !copy || !f) return NULL;
    if (type->nparams) memcpy(values, type->params, type->nparams);
    if (type->nresults) memcpy(values + type->nparams, type->results, type->nresults);
    *copy = (pb_functype){type->nparams, type->nresults, values, values + type->nparams};
    f->type = copy;
    f->host = fn;
    f->context = context;
    return f;
}

static void release_table(void *p) { free(((pb_table *)p)->elements); }
static void release_memory(void *p) { free(((pb_memory *)p)->data); }

pb_table *pb_table_new(pb_store *s, pb_limits l) {
    if (l.min > s->config.max_elements) return NULL;
    pb_table *t = own(s, sizeof *t, release_table);
    if (!t) return NULL;
    t->elements = calloc(l.min ? l.min : 1, sizeof *t->elements);
    if (!t->elements) return NULL;
    t->size = l.min;
    t->max = l.max;
    t->has_max = l.has_max;
    return t;
}

pb_memory *pb_memory_new(pb_store *s, pb_limits l) {
    if (l.min > s->config.max_pages) return NULL;
    pb_memory *mem = own(s, sizeof *mem, release_memory);
    if (!mem) return NULL;
    mem->data = calloc(l.min ? l.min : 1, PAGE_SIZE);
    if (!mem->data) return NULL;
    mem->pages = l.min;
    mem->max = l.max;
    mem->has_max = l.has_max;
    return mem;
}

/* Returns the old size in pages, or UINT32_MAX when the memory cannot grow. */
static uint32_t grow_memory(const pb_store *s, pb_memory *mem, uint32_t delta) {
    uint32_t old = mem->pages;
    uint32_t limit = s->config.max_pages < 65536 ? s->config.max_pages : 65536;
    if (mem->has_max && mem->max < limit) limit = mem->max;
    if (delta == 0) return old;
    if (old > limit || delta > limit - old) return UINT32_MAX;
    uint64_t bytes = (uint64_t)(old + delta) * PAGE_SIZE;
    if (bytes > SIZE_MAX) return UINT32_MAX;
    uint8_t *data = realloc(mem->data, (size_t)bytes);
    if (!data) return UINT32_MAX;
    memset(data + (size_t)old * PAGE_SIZE, 0, (size_t)delta * PAGE_SIZE);
    mem->data = data;
    mem->pages = old + delta;
    return old;
}

pb_global_cell *pb_global_new(pb_store *s, pb_globaltype type, uint64_t value) {
    pb_global_cell *g = own(s, sizeof *g, NULL);
    if (!g) return NULL;
    g->type = type;
    g->value = value;
    return g;
}

const pb_functype *pb_func_type(const pb_func *f) { return f->type; }
uint64_t pb_global_value(const pb_global_cell *g) { return g->value; }
pb_globaltype pb_global_type(const pb_global_cell *g) { return g->type; }

/* ---- numeric helpers ---- */

static float as_f32(uint64_t slot) {
    uint32_t bits = (uint32_t)slot;
    float f;
    memcpy(&f, &bits, sizeof f);
    return f;
}

static double as_f64(uint64_t slot) {
    double d;
    memcpy(&d, &slot, sizeof d);
    return d;
}

static uint64_t from_f32(float f) {
    uint32_t bits;
    memcpy(&bits, &f, sizeof bits);
    return bits;
}

static uint64_t from_f64(double d) {
    uint64_t bits;
    memcpy(&bits, &d, sizeof bits);
    return bits;
}

/* min and max differ from C's: a NaN operand gives a NaN, and -0 is below +0.
 * Adding the operands quiets a signaling NaN as the specification requires. */
static float f32_min(float a, float b) {
    if (isnan(a) || isnan(b)) return a + b;
    if (a == b) return as_f32(from_f32(a) | from_f32(b));
    return a < b ? a : b;
}

static float f32_max(float a, float b) {
    if (isnan(a) || isnan(b)) return a + b;
    if (a == b) return as_f32(from_f32(a) & from_f32(b));
    return a > b ? a : b;
}

static double f64_min(double a, double b) {
    if (isnan(a) || isnan(b)) return a + b;
    if (a == b) return as_f64(from_f64(a) | from_f64(b));
    return a < b ? a : b;
}

static double f64_max(double a, double b) {
    if (isnan(a) || isnan(b)) return a + b;
    if (a == b) return as_f64(from_f64(a) & from_f64(b));
    return a > b ? a : b;
}

/* The C library may hand a signaling NaN back unchanged. */
#define ROUNDING(name, type, fn) \
    static type name(type a) { return isnan(a) ? a + a : fn(a); }
ROUNDING(f32_ceil, float, ceilf)
ROUNDING(f32_floor, float, floorf)
ROUNDING(f32_trunc, float, truncf)
ROUNDING(f32_nearest, float, rintf) /* the rounding mode is never changed */
ROUNDING(f32_sqrt, float, sqrtf)
ROUNDING(f64_ceil, double, ceil)
ROUNDING(f64_floor, double, floor)
ROUNDING(f64_trunc, double, trunc)
ROUNDING(f64_nearest, double, rint)
ROUNDING(f64_sqrt, double, sqrt)

static uint32_t rotl32(uint32_t v, uint32_t n) { return v << (n & 31) | v >> (-n & 31); }
static uint32_t rotr32(uint32_t v, uint32_t n) { return v >> (n & 31) | v << (-n & 31); }
static uint64_t rotl64(uint64_t v, uint64_t n) { return v << (n & 63) | v >> (-n & 63); }
static uint64_t rotr64(uint64_t v, uint64_t n) { return v >> (n & 63) | v << (-n & 63); }

/* ---- interpreter ---- */

/* Runs f, whose arguments are already at the bottom of the stack, and leaves
 * its results there. Returns NULL or a trap message. */
static const char *execute(pb_store *s, pb_func *f) {
    uint64_t *const stack = s->stack;
    uint64_t *const stack_end = stack + s->config.stack_slots;
    uint64_t *sp = stack + f->type->nparams;
    uint64_t fuel = s->config.fuel ? s->config.fuel : UINT64_MAX;
    uint32_t depth = 0; /* suspended callers */

    /* The running function. */
    pb_func *fn = NULL;
    const pb_instr *code = NULL, *ip = NULL;
    uint64_t *locals = NULL, *base = NULL;
    pb_instance *inst = NULL;

    pb_func *callee = f;

#define TRAP(msg) return (msg)
#define BURN() \
    do { \
        if (fuel-- == 0) TRAP("out of fuel"); \
    } while (0)
#define LOAD_FRAME() \
    do { \
        inst = fn->instance; \
        code = fn->code->body.code; \
        base = locals + fn->type->nparams + fn->code->nlocals; \
    } while (0)

enter: { /* call callee, whose arguments are on top of the stack */
        BURN();
        const pb_functype *t = callee->type;
        uint64_t *args = sp - t->nparams;
        if (callee->host) {
            size_t need = t->nparams > t->nresults ? t->nparams : t->nresults;
            if (need > (size_t)(stack_end - args)) TRAP("call stack exhausted");
            const char *message = callee->host(callee->context, args);
            if (message) TRAP(message);
            sp = args + t->nresults;
            if (!fn) goto finished;
        } else {
            uint64_t need = (uint64_t)callee->code->nlocals + callee->info->max_height;
            if (need > (uint64_t)(stack_end - sp)) TRAP("call stack exhausted");
            if (fn) {
                if (depth == s->config.call_depth) TRAP("call stack exhausted");
                s->frames[depth++] = (activation){fn, ip, locals};
            }
            memset(sp, 0, (size_t)callee->code->nlocals * sizeof *sp);
            fn = callee;
            locals = args;
            LOAD_FRAME();
            ip = code;
            sp = base;
        }
    }

    for (;;) {
        const pb_instr *in = ip++;
        const pb_jump *jump;

#define TOP sp[-1]
#define I32(slot) ((uint32_t)(slot))
#define S32(slot) ((int32_t)(uint32_t)(slot))
#define S64(slot) ((int64_t)(slot))
/* Binary operators replace the two operands, a below b, with one result. */
#define BINARY(expr_) \
    do { \
        uint64_t b = *--sp, a = TOP; \
        TOP = (expr_); \
    } while (0)
#define UNARY(expr_) \
    do { \
        uint64_t a = TOP; \
        TOP = (expr_); \
    } while (0)
#define JUMP_AT (&fn->info->jumps[fn->info->jump_at[in - code]])

        switch (in->op) {
        case 0x00: TRAP("unreachable");
        case 0x01: case 0x02: case 0x03: break;
        case 0x04: /* if */
            if (!I32(*--sp))
                ip = code + (in->u.block.other ? in->u.block.other : in->u.block.end) + 1;
            break;
        case 0x05: ip = code + JUMP_AT->target; break; /* else */
        case 0x0b: /* end */
            if (ip != code + fn->code->body.len) break;
            goto leave;
        case 0x0c: jump = JUMP_AT; goto branch;
        case 0x0d:
            if (!I32(*--sp)) break;
            jump = JUMP_AT;
            goto branch;
        case 0x0e: {
            uint32_t i = I32(*--sp);
            if (i > in->u.table.count) i = in->u.table.count;
            jump = JUMP_AT + i;
            goto branch;
        }
        case 0x0f: goto leave;
        case 0x10:
            callee = inst->funcs[in->u.index];
            goto enter;
        case 0x11: {
            uint32_t i = I32(*--sp);
            if (i >= inst->table->size) TRAP("undefined element");
            callee = inst->table->elements[i];
            if (!callee) TRAP("uninitialized element");
            if (!same_type(callee->type, &inst->m->types[in->u.index]))
                TRAP("indirect call type mismatch");
            goto enter;
        }
        case 0x1a: sp--; break;
        case 0x1b: {
            uint32_t cond = I32(*--sp);
            sp--;
            if (!cond) TOP = sp[0];
            break;
        }
        case 0x20: *sp++ = locals[in->u.index]; break;
        case 0x21: locals[in->u.index] = *--sp; break;
        case 0x22: locals[in->u.index] = TOP; break;
        case 0x23: *sp++ = inst->globals[in->u.index]->value; break;
        case 0x24: inst->globals[in->u.index]->value = *--sp; break;

/* The effective address is a 33 bit sum, so it cannot wrap. */
#define ADDRESS(slot, width) \
    uint64_t ea = (uint64_t)I32(slot) + in->u.mem.offset; \
    if (ea + (width) > (uint64_t)inst->memory->pages * PAGE_SIZE) \
        TRAP("out of bounds memory access")
#define LOAD(ctype, expr_) \
    { \
        ADDRESS(TOP, sizeof(ctype)); \
        ctype v; \
        memcpy(&v, inst->memory->data + ea, sizeof v); \
        TOP = (expr_); \
        break; \
    }
#define STORE(ctype) \
    { \
        ctype v = (ctype)*--sp; \
        uint64_t address = *--sp; \
        ADDRESS(address, sizeof v); \
        memcpy(inst->memory->data + ea, &v, sizeof v); \
        break; \
    }
        case 0x28: case 0x2a: LOAD(uint32_t, v)
        case 0x29: case 0x2b: LOAD(uint64_t, v)
        case 0x2c: LOAD(int8_t, (uint64_t)(uint32_t)(int32_t)v)
        case 0x2d: LOAD(uint8_t, v)
        case 0x2e: LOAD(int16_t, (uint64_t)(uint32_t)(int32_t)v)
        case 0x2f: LOAD(uint16_t, v)
        case 0x30: LOAD(int8_t, (uint64_t)(int64_t)v)
        case 0x31: LOAD(uint8_t, v)
        case 0x32: LOAD(int16_t, (uint64_t)(int64_t)v)
        case 0x33: LOAD(uint16_t, v)
        case 0x34: LOAD(int32_t, (uint64_t)(int64_t)v)
        case 0x35: LOAD(uint32_t, v)
        case 0x36: case 0x38: STORE(uint32_t)
        case 0x37: case 0x39: STORE(uint64_t)
        case 0x3a: case 0x3c: STORE(uint8_t)
        case 0x3b: case 0x3d: STORE(uint16_t)
        case 0x3e: STORE(uint32_t)
        case 0x3f: *sp++ = inst->memory->pages; break;
        case 0x40: TOP = grow_memory(s, inst->memory, I32(TOP)); break;

        case 0x41: *sp++ = in->u.i32; break;
        case 0x42: *sp++ = in->u.i64; break;
        case 0x43: *sp++ = in->u.f32; break;
        case 0x44: *sp++ = in->u.f64; break;

        /* i32 comparisons */
        case 0x45: UNARY(I32(a) == 0); break;
        case 0x46: BINARY(I32(a) == I32(b)); break;
        case 0x47: BINARY(I32(a) != I32(b)); break;
        case 0x48: BINARY(S32(a) < S32(b)); break;
        case 0x49: BINARY(I32(a) < I32(b)); break;
        case 0x4a: BINARY(S32(a) > S32(b)); break;
        case 0x4b: BINARY(I32(a) > I32(b)); break;
        case 0x4c: BINARY(S32(a) <= S32(b)); break;
        case 0x4d: BINARY(I32(a) <= I32(b)); break;
        case 0x4e: BINARY(S32(a) >= S32(b)); break;
        case 0x4f: BINARY(I32(a) >= I32(b)); break;
        /* i64 comparisons */
        case 0x50: UNARY(a == 0); break;
        case 0x51: BINARY(a == b); break;
        case 0x52: BINARY(a != b); break;
        case 0x53: BINARY(S64(a) < S64(b)); break;
        case 0x54: BINARY(a < b); break;
        case 0x55: BINARY(S64(a) > S64(b)); break;
        case 0x56: BINARY(a > b); break;
        case 0x57: BINARY(S64(a) <= S64(b)); break;
        case 0x58: BINARY(a <= b); break;
        case 0x59: BINARY(S64(a) >= S64(b)); break;
        case 0x5a: BINARY(a >= b); break;
        /* float comparisons */
        case 0x5b: BINARY(as_f32(a) == as_f32(b)); break;
        case 0x5c: BINARY(as_f32(a) != as_f32(b)); break;
        case 0x5d: BINARY(as_f32(a) < as_f32(b)); break;
        case 0x5e: BINARY(as_f32(a) > as_f32(b)); break;
        case 0x5f: BINARY(as_f32(a) <= as_f32(b)); break;
        case 0x60: BINARY(as_f32(a) >= as_f32(b)); break;
        case 0x61: BINARY(as_f64(a) == as_f64(b)); break;
        case 0x62: BINARY(as_f64(a) != as_f64(b)); break;
        case 0x63: BINARY(as_f64(a) < as_f64(b)); break;
        case 0x64: BINARY(as_f64(a) > as_f64(b)); break;
        case 0x65: BINARY(as_f64(a) <= as_f64(b)); break;
        case 0x66: BINARY(as_f64(a) >= as_f64(b)); break;

        /* i32 arithmetic */
        case 0x67: UNARY(I32(a) ? (uint32_t)__builtin_clz(I32(a)) : 32); break;
        case 0x68: UNARY(I32(a) ? (uint32_t)__builtin_ctz(I32(a)) : 32); break;
        case 0x69: UNARY((uint32_t)__builtin_popcount(I32(a))); break;
        case 0x6a: BINARY(I32(a + b)); break;
        case 0x6b: BINARY(I32(a - b)); break;
        case 0x6c: BINARY(I32(a * b)); break;
        case 0x6d:
            if (!I32(sp[-1])) TRAP("integer divide by zero");
            if (I32(sp[-2]) == 0x80000000u && S32(sp[-1]) == -1) TRAP("integer overflow");
            BINARY((uint32_t)(S32(a) / S32(b)));
            break;
        case 0x6e:
            if (!I32(sp[-1])) TRAP("integer divide by zero");
            BINARY(I32(a) / I32(b));
            break;
        case 0x6f:
            if (!I32(sp[-1])) TRAP("integer divide by zero");
            BINARY(S32(b) == -1 ? 0 : (uint32_t)(S32(a) % S32(b)));
            break;
        case 0x70:
            if (!I32(sp[-1])) TRAP("integer divide by zero");
            BINARY(I32(a) % I32(b));
            break;
        case 0x71: BINARY(I32(a & b)); break;
        case 0x72: BINARY(I32(a | b)); break;
        case 0x73: BINARY(I32(a ^ b)); break;
        case 0x74: BINARY(I32(I32(a) << (b & 31))); break;
        case 0x75: BINARY((uint32_t)(S32(a) >> (b & 31))); break;
        case 0x76: BINARY(I32(a) >> (b & 31)); break;
        case 0x77: BINARY(rotl32(I32(a), I32(b))); break;
        case 0x78: BINARY(rotr32(I32(a), I32(b))); break;

        /* i64 arithmetic */
        case 0x79: UNARY(a ? (uint64_t)__builtin_clzll(a) : 64); break;
        case 0x7a: UNARY(a ? (uint64_t)__builtin_ctzll(a) : 64); break;
        case 0x7b: UNARY((uint64_t)__builtin_popcountll(a)); break;
        case 0x7c: BINARY(a + b); break;
        case 0x7d: BINARY(a - b); break;
        case 0x7e: BINARY(a * b); break;
        case 0x7f:
            if (!sp[-1]) TRAP("integer divide by zero");
            if (sp[-2] == (uint64_t)1 << 63 && S64(sp[-1]) == -1) TRAP("integer overflow");
            BINARY((uint64_t)(S64(a) / S64(b)));
            break;
        case 0x80:
            if (!sp[-1]) TRAP("integer divide by zero");
            BINARY(a / b);
            break;
        case 0x81:
            if (!sp[-1]) TRAP("integer divide by zero");
            BINARY(S64(b) == -1 ? 0 : (uint64_t)(S64(a) % S64(b)));
            break;
        case 0x82:
            if (!sp[-1]) TRAP("integer divide by zero");
            BINARY(a % b);
            break;
        case 0x83: BINARY(a & b); break;
        case 0x84: BINARY(a | b); break;
        case 0x85: BINARY(a ^ b); break;
        case 0x86: BINARY(a << (b & 63)); break;
        case 0x87: BINARY((uint64_t)(S64(a) >> (b & 63))); break;
        case 0x88: BINARY(a >> (b & 63)); break;
        case 0x89: BINARY(rotl64(a, b)); break;
        case 0x8a: BINARY(rotr64(a, b)); break;

        /* f32 arithmetic; abs, neg and copysign only touch the sign bit */
        case 0x8b: UNARY(I32(a) & 0x7fffffffu); break;
        case 0x8c: UNARY(I32(a) ^ 0x80000000u); break;
        case 0x8d: UNARY(from_f32(f32_ceil(as_f32(a)))); break;
        case 0x8e: UNARY(from_f32(f32_floor(as_f32(a)))); break;
        case 0x8f: UNARY(from_f32(f32_trunc(as_f32(a)))); break;
        case 0x90: UNARY(from_f32(f32_nearest(as_f32(a)))); break;
        case 0x91: UNARY(from_f32(f32_sqrt(as_f32(a)))); break;
        case 0x92: BINARY(from_f32(as_f32(a) + as_f32(b))); break;
        case 0x93: BINARY(from_f32(as_f32(a) - as_f32(b))); break;
        case 0x94: BINARY(from_f32(as_f32(a) * as_f32(b))); break;
        case 0x95: BINARY(from_f32(as_f32(a) / as_f32(b))); break;
        case 0x96: BINARY(from_f32(f32_min(as_f32(a), as_f32(b)))); break;
        case 0x97: BINARY(from_f32(f32_max(as_f32(a), as_f32(b)))); break;
        case 0x98: BINARY((I32(a) & 0x7fffffffu) | (I32(b) & 0x80000000u)); break;

        /* f64 arithmetic */
        case 0x99: UNARY(a & ~((uint64_t)1 << 63)); break;
        case 0x9a: UNARY(a ^ (uint64_t)1 << 63); break;
        case 0x9b: UNARY(from_f64(f64_ceil(as_f64(a)))); break;
        case 0x9c: UNARY(from_f64(f64_floor(as_f64(a)))); break;
        case 0x9d: UNARY(from_f64(f64_trunc(as_f64(a)))); break;
        case 0x9e: UNARY(from_f64(f64_nearest(as_f64(a)))); break;
        case 0x9f: UNARY(from_f64(f64_sqrt(as_f64(a)))); break;
        case 0xa0: BINARY(from_f64(as_f64(a) + as_f64(b))); break;
        case 0xa1: BINARY(from_f64(as_f64(a) - as_f64(b))); break;
        case 0xa2: BINARY(from_f64(as_f64(a) * as_f64(b))); break;
        case 0xa3: BINARY(from_f64(as_f64(a) / as_f64(b))); break;
        case 0xa4: BINARY(from_f64(f64_min(as_f64(a), as_f64(b)))); break;
        case 0xa5: BINARY(from_f64(f64_max(as_f64(a), as_f64(b)))); break;
        case 0xa6: BINARY((a & ~((uint64_t)1 << 63)) | (b & (uint64_t)1 << 63)); break;

        /* conversions */
        case 0xa7: UNARY(I32(a)); break;

/* Truncation traps unless low and high strictly or inclusively bracket the
 * operand. Every f32 is exact as a double, so one set of bounds serves both. */
#define TRUNCATE(read, in_range, result) \
    { \
        double x = (double)read(TOP); \
        if (isnan(x)) TRAP("invalid conversion to integer"); \
        if (!(in_range)) TRAP("integer overflow"); \
        TOP = (result); \
        break; \
    }
#define FITS_S32 (x > -2147483649.0 && x < 2147483648.0)
#define FITS_U32 (x > -1.0 && x < 4294967296.0)
#define FITS_S64 (x >= -9223372036854775808.0 && x < 9223372036854775808.0)
#define FITS_U64 (x > -1.0 && x < 18446744073709551616.0)
        case 0xa8: TRUNCATE(as_f32, FITS_S32, (uint32_t)(int32_t)x)
        case 0xa9: TRUNCATE(as_f32, FITS_U32, (uint32_t)x)
        case 0xaa: TRUNCATE(as_f64, FITS_S32, (uint32_t)(int32_t)x)
        case 0xab: TRUNCATE(as_f64, FITS_U32, (uint32_t)x)
        case 0xac: UNARY((uint64_t)(int64_t)S32(a)); break;
        case 0xad: UNARY(I32(a)); break;
        case 0xae: TRUNCATE(as_f32, FITS_S64, (uint64_t)(int64_t)x)
        case 0xaf: TRUNCATE(as_f32, FITS_U64, (uint64_t)x)
        case 0xb0: TRUNCATE(as_f64, FITS_S64, (uint64_t)(int64_t)x)
        case 0xb1: TRUNCATE(as_f64, FITS_U64, (uint64_t)x)
        /* Integers convert straight to the target width, rounding only once. */
        case 0xb2: UNARY(from_f32((float)S32(a))); break;
        case 0xb3: UNARY(from_f32((float)I32(a))); break;
        case 0xb4: UNARY(from_f32((float)S64(a))); break;
        case 0xb5: UNARY(from_f32((float)a)); break;
        case 0xb6: UNARY(from_f32((float)as_f64(a))); break;
        case 0xb7: UNARY(from_f64((double)S32(a))); break;
        case 0xb8: UNARY(from_f64((double)I32(a))); break;
        case 0xb9: UNARY(from_f64((double)S64(a))); break;
        case 0xba: UNARY(from_f64((double)a)); break;
        case 0xbb: UNARY(from_f64((double)as_f32(a))); break;
        case 0xbc: case 0xbd: case 0xbe: case 0xbf: break; /* same bits */
        default: TRAP("illegal opcode"); /* the decoder admits no others */
        }
        continue;

    branch: {
            uint64_t *to = base + jump->height;
            if (jump->arity) {
                *to = sp[-1];
                sp = to + 1;
            } else {
                sp = to;
            }
            if (code + jump->target <= in) BURN();
            ip = code + jump->target;
            continue;
        }

    leave: {
            uint32_t n = fn->type->nresults;
            if (n) *locals = sp[-1];
            sp = locals + n;
            if (!depth) goto finished;
            activation a = s->frames[--depth];
            fn = a.func;
            ip = a.ip;
            locals = a.locals;
            LOAD_FRAME();
        }
    }

finished:
    return NULL;
}

pb_status pb_invoke(pb_store *s, pb_func *f, const uint64_t *args, uint64_t *results,
                    const char **message) {
    const pb_functype *t = f->type;
    const char *trap = "call stack exhausted";
    if (t->nparams <= s->config.stack_slots) {
        if (t->nparams) memcpy(s->stack, args, (size_t)t->nparams * sizeof *args);
        trap = execute(s, f);
    }
    if (message) *message = trap;
    if (trap) return PB_TRAP;
    if (t->nresults) memcpy(results, s->stack, (size_t)t->nresults * sizeof *results);
    return PB_OK;
}

/* ---- instantiation ---- */

/* The value of a validated initializer expression. */
static uint64_t constant(const pb_instance *in, pb_expr e) {
    const pb_instr *i = &e.code[0];
    switch (i->op) {
    case 0x41: return i->u.i32;
    case 0x42: return i->u.i64;
    case 0x43: return i->u.f32;
    case 0x44: return i->u.f64;
    default: return in->globals[i->u.index]->value; /* global.get */
    }
}

/* Whether an existing table or memory satisfies the limits an import asks for. */
static int fits(uint32_t size, int has_max, uint32_t max, pb_limits want) {
    return size >= want.min && (!want.has_max || (has_max && max <= want.max));
}

static const char *import_value(const pb_module *m, const pb_import *im, const pb_extern *x) {
    const char *bad = "incompatible import type";
    if (x->kind != im->kind) return bad;
    switch (im->kind) {
    case PB_EXT_FUNC:
        return same_type(x->u.func->type, &m->types[im->u.type_index]) ? NULL : bad;
    case PB_EXT_TABLE:
        return fits(x->u.table->size, x->u.table->has_max, x->u.table->max, im->u.limits) ? NULL : bad;
    case PB_EXT_MEMORY:
        return fits(x->u.memory->pages, x->u.memory->has_max, x->u.memory->max, im->u.limits) ? NULL : bad;
    default:
        return x->u.global->type.type == im->u.global.type &&
                       x->u.global->type.is_mutable == im->u.global.is_mutable
                   ? NULL
                   : bad;
    }
}

static void release_instance(void *p) { pb_analysis_free(&((pb_instance *)p)->analysis); }

pb_status pb_instantiate(pb_store *s, const pb_module *m, pb_resolver resolve,
                         void *context, pb_instance **out, const char **message) {
    const char *ignored;
    if (!message) message = &ignored;
    *message = NULL;
    *out = NULL;

#define FAIL(status, msg) \
    do { \
        *message = (msg); \
        return (status); \
    } while (0)
#define NEED(p) \
    do { \
        if (!(p)) FAIL(PB_EXHAUSTED, "out of memory"); \
    } while (0)

    pb_instance *in = own(s, sizeof *in, release_instance);
    NEED(in);
    in->m = m;
    pb_invalid why;
    int checked = pb_analyze(m, &why, &in->analysis);
    if (checked != 0) FAIL(checked == PB_NO_MEMORY ? PB_EXHAUSTED : PB_INVALID, why.message);

    /* Each count is bounded by the input size, so the sums cannot wrap. */
    in->funcs = own_array(s, (size_t)m->nimports + m->nfuncs, sizeof *in->funcs);
    in->globals = own_array(s, (size_t)m->nimports + m->nglobals, sizeof *in->globals);
    NEED(in->funcs);
    NEED(in->globals);

    uint32_t nfuncs = 0, nglobals = 0;
    for (uint32_t i = 0; i < m->nimports; i++) {
        const pb_import *im = &m->imports[i];
        pb_extern x;
        if (!resolve || resolve(context, im->module, im->name, &x) != 0)
            FAIL(PB_UNLINKABLE, "unknown import");
        const char *bad = import_value(m, im, &x);
        if (bad) FAIL(PB_UNLINKABLE, bad);
        switch (im->kind) {
        case PB_EXT_FUNC: in->funcs[nfuncs++] = x.u.func; break;
        case PB_EXT_TABLE: in->table = x.u.table; break;
        case PB_EXT_MEMORY: in->memory = x.u.memory; break;
        default: in->globals[nglobals++] = x.u.global;
        }
    }

    for (uint32_t i = 0; i < m->nfuncs; i++) {
        pb_func *f = own(s, sizeof *f, NULL);
        NEED(f);
        f->type = &m->types[m->funcs[i]];
        f->instance = in;
        f->code = &m->codes[i];
        f->info = &in->analysis.funcs[i];
        in->funcs[nfuncs++] = f;
    }
    if (m->ntables && m->tables[0].min > s->config.max_elements)
        FAIL(PB_EXHAUSTED, "table larger than the store allows");
    if (m->nmemories && m->memories[0].min > s->config.max_pages)
        FAIL(PB_EXHAUSTED, "memory larger than the store allows");
    if (m->ntables) NEED(in->table = pb_table_new(s, m->tables[0]));
    if (m->nmemories) NEED(in->memory = pb_memory_new(s, m->memories[0]));
    for (uint32_t i = 0; i < m->nglobals; i++) {
        pb_global_cell *g = pb_global_new(s, m->globals[i].type, constant(in, m->globals[i].init));
        NEED(g);
        in->globals[nglobals++] = g;
    }

    /* In 1.0 every segment is bounds checked before any of them is written. */
    for (uint32_t i = 0; i < m->nelems; i++) {
        uint64_t offset = (uint32_t)constant(in, m->elems[i].offset);
        if (offset + m->elems[i].count > in->table->size)
            FAIL(PB_UNLINKABLE, "elements segment does not fit");
    }
    for (uint32_t i = 0; i < m->ndata; i++) {
        uint64_t offset = (uint32_t)constant(in, m->data[i].offset);
        if (offset + m->data[i].init.len > (uint64_t)in->memory->pages * PAGE_SIZE)
            FAIL(PB_UNLINKABLE, "data segment does not fit");
    }
    for (uint32_t i = 0; i < m->nelems; i++) {
        uint32_t offset = (uint32_t)constant(in, m->elems[i].offset);
        for (uint32_t j = 0; j < m->elems[i].count; j++)
            in->table->elements[offset + j] = in->funcs[m->elems[i].funcs[j]];
    }
    for (uint32_t i = 0; i < m->ndata; i++) {
        uint32_t offset = (uint32_t)constant(in, m->data[i].offset);
        if (m->data[i].init.len)
            memcpy(in->memory->data + offset, m->data[i].init.ptr, m->data[i].init.len);
    }

    if (m->has_start && pb_invoke(s, in->funcs[m->start], NULL, NULL, message) != PB_OK)
        return PB_TRAP;
    *out = in;
    return PB_OK;
}

int pb_find_export(const pb_instance *in, pb_bytes name, pb_extern *out) {
    for (uint32_t i = 0; i < in->m->nexports; i++) {
        const pb_export *e = &in->m->exports[i];
        if (e->name.len != name.len || (name.len && memcmp(e->name.ptr, name.ptr, name.len) != 0))
            continue;
        out->kind = e->kind;
        switch (e->kind) {
        case PB_EXT_FUNC: out->u.func = in->funcs[e->index]; break;
        case PB_EXT_TABLE: out->u.table = in->table; break;
        case PB_EXT_MEMORY: out->u.memory = in->memory; break;
        default: out->u.global = in->globals[e->index];
        }
        return 0;
    }
    return -1;
}
