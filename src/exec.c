/* The interpreter. Calls between WebAssembly functions use an explicit frame
 * stack, so recursion in the guest never recurses in C. Validation has already
 * established types and index ranges; only the checks the specification makes
 * at run time remain here. */
#include "compile.h"
#include "exec.h"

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
    const pb_compiled *body;
    uint32_t nlocals; /* parameters not included */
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
    pb_compiled *bodies; /* of the defined functions */
    uint32_t nbodies;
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
    const pb_op *ip;
    uint64_t *fp;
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

uint8_t *pb_memory_data(const pb_memory *mem, uint64_t *size) {
    *size = (uint64_t)mem->pages * PAGE_SIZE;
    return mem->data;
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

/* Instructions are dispatched through a table of label addresses, an extension
 * that GCC and Clang share. */
#pragma GCC diagnostic ignored "-Wpedantic"

/* Runs f, whose arguments are already at the bottom of the stack, and leaves
 * its results there. Returns NULL or a trap message. */
static const char *execute(pb_store *s, pb_func *f) {
    static const void *const handlers[OP_COUNT] = {
        [0x45] = &&op_45, [0x46] = &&op_46, [OP_IMM + 0x46] = &&imm_46,
        [OP_BR_CMP + 0x46] = &&br_46, [OP_BR_CMP_IMM + 0x46] = &&bri_46, [0x47] = &&op_47,
        [OP_IMM + 0x47] = &&imm_47, [OP_BR_CMP + 0x47] = &&br_47, [OP_BR_CMP_IMM + 0x47] = &&bri_47,
        [0x48] = &&op_48, [OP_IMM + 0x48] = &&imm_48, [OP_BR_CMP + 0x48] = &&br_48,
        [OP_BR_CMP_IMM + 0x48] = &&bri_48, [0x49] = &&op_49, [OP_IMM + 0x49] = &&imm_49,
        [OP_BR_CMP + 0x49] = &&br_49, [OP_BR_CMP_IMM + 0x49] = &&bri_49, [0x4a] = &&op_4a,
        [OP_IMM + 0x4a] = &&imm_4a, [OP_BR_CMP + 0x4a] = &&br_4a, [OP_BR_CMP_IMM + 0x4a] = &&bri_4a,
        [0x4b] = &&op_4b, [OP_IMM + 0x4b] = &&imm_4b, [OP_BR_CMP + 0x4b] = &&br_4b,
        [OP_BR_CMP_IMM + 0x4b] = &&bri_4b, [0x4c] = &&op_4c, [OP_IMM + 0x4c] = &&imm_4c,
        [OP_BR_CMP + 0x4c] = &&br_4c, [OP_BR_CMP_IMM + 0x4c] = &&bri_4c, [0x4d] = &&op_4d,
        [OP_IMM + 0x4d] = &&imm_4d, [OP_BR_CMP + 0x4d] = &&br_4d, [OP_BR_CMP_IMM + 0x4d] = &&bri_4d,
        [0x4e] = &&op_4e, [OP_IMM + 0x4e] = &&imm_4e, [OP_BR_CMP + 0x4e] = &&br_4e,
        [OP_BR_CMP_IMM + 0x4e] = &&bri_4e, [0x4f] = &&op_4f, [OP_IMM + 0x4f] = &&imm_4f,
        [OP_BR_CMP + 0x4f] = &&br_4f, [OP_BR_CMP_IMM + 0x4f] = &&bri_4f, [0x50] = &&op_50,
        [0x51] = &&op_51, [OP_IMM + 0x51] = &&imm_51, [0x52] = &&op_52, [OP_IMM + 0x52] = &&imm_52,
        [0x53] = &&op_53, [OP_IMM + 0x53] = &&imm_53, [0x54] = &&op_54, [OP_IMM + 0x54] = &&imm_54,
        [0x55] = &&op_55, [OP_IMM + 0x55] = &&imm_55, [0x56] = &&op_56, [OP_IMM + 0x56] = &&imm_56,
        [0x57] = &&op_57, [OP_IMM + 0x57] = &&imm_57, [0x58] = &&op_58, [OP_IMM + 0x58] = &&imm_58,
        [0x59] = &&op_59, [OP_IMM + 0x59] = &&imm_59, [0x5a] = &&op_5a, [OP_IMM + 0x5a] = &&imm_5a,
        [0x5b] = &&op_5b, [0x5c] = &&op_5c, [0x5d] = &&op_5d, [0x5e] = &&op_5e, [0x5f] = &&op_5f,
        [0x60] = &&op_60, [0x61] = &&op_61, [0x62] = &&op_62, [0x63] = &&op_63, [0x64] = &&op_64,
        [0x65] = &&op_65, [0x66] = &&op_66, [0x67] = &&op_67, [0x68] = &&op_68, [0x69] = &&op_69,
        [0x6a] = &&op_6a, [OP_IMM + 0x6a] = &&imm_6a, [0x6b] = &&op_6b, [OP_IMM + 0x6b] = &&imm_6b,
        [0x6c] = &&op_6c, [OP_IMM + 0x6c] = &&imm_6c, [0x6d] = &&op_6d, [0x6e] = &&op_6e,
        [0x6f] = &&op_6f, [0x70] = &&op_70, [0x71] = &&op_71, [OP_IMM + 0x71] = &&imm_71,
        [0x72] = &&op_72, [OP_IMM + 0x72] = &&imm_72, [0x73] = &&op_73, [OP_IMM + 0x73] = &&imm_73,
        [0x74] = &&op_74, [OP_IMM + 0x74] = &&imm_74, [0x75] = &&op_75, [OP_IMM + 0x75] = &&imm_75,
        [0x76] = &&op_76, [OP_IMM + 0x76] = &&imm_76, [0x77] = &&op_77, [0x78] = &&op_78,
        [0x79] = &&op_79, [0x7a] = &&op_7a, [0x7b] = &&op_7b, [0x7c] = &&op_7c,
        [OP_IMM + 0x7c] = &&imm_7c, [0x7d] = &&op_7d, [OP_IMM + 0x7d] = &&imm_7d, [0x7e] = &&op_7e,
        [OP_IMM + 0x7e] = &&imm_7e, [0x7f] = &&op_7f, [0x80] = &&op_80, [0x81] = &&op_81,
        [0x82] = &&op_82, [0x83] = &&op_83, [OP_IMM + 0x83] = &&imm_83, [0x84] = &&op_84,
        [OP_IMM + 0x84] = &&imm_84, [0x85] = &&op_85, [OP_IMM + 0x85] = &&imm_85, [0x86] = &&op_86,
        [OP_IMM + 0x86] = &&imm_86, [0x87] = &&op_87, [OP_IMM + 0x87] = &&imm_87, [0x88] = &&op_88,
        [OP_IMM + 0x88] = &&imm_88, [0x89] = &&op_89, [0x8a] = &&op_8a, [0x8b] = &&op_8b,
        [0x8c] = &&op_8c, [0x8d] = &&op_8d, [0x8e] = &&op_8e, [0x8f] = &&op_8f, [0x90] = &&op_90,
        [0x91] = &&op_91, [0x92] = &&op_92, [0x93] = &&op_93, [0x94] = &&op_94, [0x95] = &&op_95,
        [0x96] = &&op_96, [0x97] = &&op_97, [0x98] = &&op_98, [0x99] = &&op_99, [0x9a] = &&op_9a,
        [0x9b] = &&op_9b, [0x9c] = &&op_9c, [0x9d] = &&op_9d, [0x9e] = &&op_9e, [0x9f] = &&op_9f,
        [0xa0] = &&op_a0, [0xa1] = &&op_a1, [0xa2] = &&op_a2, [0xa3] = &&op_a3, [0xa4] = &&op_a4,
        [0xa5] = &&op_a5, [0xa6] = &&op_a6, [0xa7] = &&op_a7, [0xa8] = &&op_a8, [0xa9] = &&op_a9,
        [0xaa] = &&op_aa, [0xab] = &&op_ab, [0xac] = &&op_ac, [0xae] = &&op_ae, [0xaf] = &&op_af,
        [0xb0] = &&op_b0, [0xb1] = &&op_b1, [0xb2] = &&op_b2, [0xb3] = &&op_b3, [0xb4] = &&op_b4,
        [0xb5] = &&op_b5, [0xb6] = &&op_b6, [0xb7] = &&op_b7, [0xb8] = &&op_b8, [0xb9] = &&op_b9,
        [0xba] = &&op_ba, [0xbb] = &&op_bb, [0x28] = &&op_28, [0x29] = &&op_29, [0x2a] = &&op_2a,
        [0x2b] = &&op_2b, [0x2c] = &&op_2c, [0x2d] = &&op_2d, [0x2e] = &&op_2e, [0x2f] = &&op_2f,
        [0x30] = &&op_30, [0x31] = &&op_31, [0x32] = &&op_32, [0x33] = &&op_33, [0x34] = &&op_34,
        [0x35] = &&op_35, [0x36] = &&op_36, [0x37] = &&op_37, [0x38] = &&op_38, [0x39] = &&op_39,
        [0x3a] = &&op_3a, [0x3b] = &&op_3b, [0x3c] = &&op_3c, [0x3d] = &&op_3d, [0x3e] = &&op_3e,
        [OP_MOVE] = &&move, [OP_CONST] = &&constant_, [OP_JUMP] = &&jump, [OP_JUMP_IF] = &&jump_if,
        [OP_JUMP_UNLESS] = &&jump_unless, [OP_JUMP_TABLE] = &&jump_table,
        [OP_RETURN] = &&return_void, [OP_RETURN_VALUE] = &&return_value, [OP_CALL] = &&call,
        [OP_CALL_INDIRECT] = &&call_indirect, [OP_SELECT] = &&select_,
        [OP_GLOBAL_GET] = &&global_get, [OP_GLOBAL_SET] = &&global_set,
        [OP_MEMORY_SIZE] = &&memory_size, [OP_MEMORY_GROW] = &&memory_grow,
        [OP_UNREACHABLE] = &&unreachable,
        [OP_MEMORY_COPY] = &&memory_copy, [OP_MEMORY_FILL] = &&memory_fill,
        [OP_TRUNC_SAT + 0] = &&sat_0, [OP_TRUNC_SAT + 1] = &&sat_1, [OP_TRUNC_SAT + 2] = &&sat_2,
        [OP_TRUNC_SAT + 3] = &&sat_3, [OP_TRUNC_SAT + 4] = &&sat_4, [OP_TRUNC_SAT + 5] = &&sat_5,
        [OP_TRUNC_SAT + 6] = &&sat_6, [OP_TRUNC_SAT + 7] = &&sat_7,
        [0xc0] = &&op_c0, [0xc1] = &&op_c1, [0xc2] = &&op_c2, [0xc3] = &&op_c3, [0xc4] = &&op_c4,
    };

    uint64_t *const stack = s->stack;
    uint64_t *const stack_end = stack + s->config.stack_slots;
    uint64_t fuel = s->config.fuel ? s->config.fuel : UINT64_MAX;
    uint32_t depth = 0; /* suspended callers */

    /* The running function. */
    pb_func *fn = NULL;
    const pb_op *code = NULL, *ip = NULL, *in = NULL;
    uint64_t *fp = NULL; /* parameters, locals, then operand slots */
    pb_instance *inst = NULL;

    pb_func *callee = f;
    uint64_t *args = stack;

#define TRAP(msg) return (msg)
#define BURN() \
    do { \
        if (fuel-- == 0) TRAP("out of fuel"); \
    } while (0)
#define LOAD_FRAME() \
    do { \
        inst = fn->instance; \
        code = fn->body->code; \
    } while (0)
#define NEXT \
    do { \
        in = ip++; \
        goto *handlers[in->op]; \
    } while (0)
#define JUMP(target) \
    do { \
        ip = code + (target); \
        if (ip <= in) BURN(); \
        NEXT; \
    } while (0)

#define I32(slot) ((uint32_t)(slot))
#define S32(slot) ((int32_t)(uint32_t)(slot))
#define S64(slot) ((int64_t)(slot))
#define IMMEDIATE ((uint64_t)(int64_t)(int32_t)in->b)
#define UNARY(expr_) \
    { \
        uint64_t a = fp[in->a]; \
        fp[in->d] = (expr_); \
        NEXT; \
    }
/* Binary operators read a and b and write d. */
#define OPERATE(second, expr_) \
    { \
        uint64_t a = fp[in->a], b = (second); \
        fp[in->d] = (expr_); \
        NEXT; \
    }
#define BINARY(expr_) OPERATE(fp[in->b], expr_)
#define BINARY_IMM(op, expr_) \
    op_##op: OPERATE(fp[in->b], expr_) \
    imm_##op: OPERATE(IMMEDIATE, expr_)
#define TEST(second, expr_) \
    { \
        uint64_t a = fp[in->a], b = (second); \
        if (expr_) JUMP(in->d); \
        NEXT; \
    }
#define BRANCH_CMP(op, expr_) \
    br_##op: TEST(fp[in->b], expr_) \
    bri_##op: TEST(IMMEDIATE, expr_)
#define GUARDED(expr_, ...) \
    { \
        uint64_t a = fp[in->a], b = fp[in->b]; \
        __VA_ARGS__ \
        fp[in->d] = (expr_); \
        NEXT; \
    }

enter: { /* call callee, whose arguments start at args */
        BURN();
        const pb_functype *t = callee->type;
        if (callee->host) {
            size_t need = t->nparams > t->nresults ? t->nparams : t->nresults;
            if (need > (size_t)(stack_end - args)) TRAP("call stack exhausted");
            const char *message = callee->host(callee->context, args);
            if (message) TRAP(message);
            if (!fn) return NULL;
        } else {
            if (callee->body->frame_slots > (uint64_t)(stack_end - args))
                TRAP("call stack exhausted");
            if (fn) {
                if (depth == s->config.call_depth) TRAP("call stack exhausted");
                s->frames[depth++] = (activation){fn, ip, fp};
            }
            memset(args + t->nparams, 0, (size_t)callee->nlocals * sizeof *args);
            fn = callee;
            fp = args;
            LOAD_FRAME();
            ip = code;
        }
        NEXT;
    }

return_value:
    fp[0] = fp[in->a];
return_void:
    if (!depth) return NULL;
    {
        activation a = s->frames[--depth];
        fn = a.func;
        ip = a.ip;
        fp = a.fp;
        LOAD_FRAME();
    }
    NEXT;

call:
    callee = inst->funcs[in->a];
    args = fp + in->d;
    goto enter;
call_indirect: {
        uint32_t i = I32(fp[in->b]);
        if (i >= inst->table->size) TRAP("undefined element");
        callee = inst->table->elements[i];
        if (!callee) TRAP("uninitialized element");
        if (!same_type(callee->type, &inst->m->types[in->a])) TRAP("indirect call type mismatch");
        args = fp + in->d;
        goto enter;
    }

unreachable:
    TRAP("unreachable");
move:
    fp[in->d] = fp[in->a];
    NEXT;
constant_:
    fp[in->d] = in->a | (uint64_t)in->b << 32;
    NEXT;
jump:
    JUMP(in->d);
jump_if:
    if (I32(fp[in->a])) JUMP(in->d);
    NEXT;
jump_unless:
    if (!I32(fp[in->a])) JUMP(in->d);
    NEXT;
jump_table: {
        uint32_t i = I32(fp[in->a]);
        ip += i < in->b ? i : in->b;
        NEXT;
    }
select_:
    if (!I32(fp[in->a])) fp[in->d] = fp[in->b];
    NEXT;
global_get:
    fp[in->d] = inst->globals[in->a]->value;
    NEXT;
global_set:
    inst->globals[in->a]->value = fp[in->b];
    NEXT;
memory_size:
    fp[in->d] = inst->memory->pages;
    NEXT;
memory_grow:
    fp[in->d] = grow_memory(s, inst->memory, I32(fp[in->a]));
    NEXT;

/* Both ranges are checked before the first byte is written. */
memory_copy: {
        uint64_t to = I32(fp[in->d]), from = I32(fp[in->a]), n = I32(fp[in->b]);
        uint64_t size = (uint64_t)inst->memory->pages * PAGE_SIZE;
        if (to + n > size || from + n > size) TRAP("out of bounds memory access");
        if (n) memmove(inst->memory->data + to, inst->memory->data + from, (size_t)n);
        NEXT;
    }
memory_fill: {
        uint64_t to = I32(fp[in->d]), n = I32(fp[in->b]);
        if (to + n > (uint64_t)inst->memory->pages * PAGE_SIZE) TRAP("out of bounds memory access");
        if (n) memset(inst->memory->data + to, (uint8_t)fp[in->a], (size_t)n);
        NEXT;
    }

/* The effective address is a 33 bit sum, so it cannot wrap. */
#define ADDRESS(width) \
    uint64_t ea = (uint64_t)I32(fp[in->a]) + in->b; \
    if (ea + (width) > (uint64_t)inst->memory->pages * PAGE_SIZE) \
        TRAP("out of bounds memory access")
#define LOAD(ctype, expr_) \
    { \
        ADDRESS(sizeof(ctype)); \
        ctype v; \
        memcpy(&v, inst->memory->data + ea, sizeof v); \
        fp[in->d] = (expr_); \
        NEXT; \
    }
#define STORE(ctype) \
    { \
        ctype v = (ctype)fp[in->d]; \
        ADDRESS(sizeof v); \
        memcpy(inst->memory->data + ea, &v, sizeof v); \
        NEXT; \
    }
    op_28: LOAD(uint32_t, v)
    op_29: LOAD(uint64_t, v)
    op_2a: LOAD(uint32_t, v)
    op_2b: LOAD(uint64_t, v)
    op_2c: LOAD(int8_t, (uint64_t)(uint32_t)(int32_t)v)
    op_2d: LOAD(uint8_t, v)
    op_2e: LOAD(int16_t, (uint64_t)(uint32_t)(int32_t)v)
    op_2f: LOAD(uint16_t, v)
    op_30: LOAD(int8_t, (uint64_t)(int64_t)v)
    op_31: LOAD(uint8_t, v)
    op_32: LOAD(int16_t, (uint64_t)(int64_t)v)
    op_33: LOAD(uint16_t, v)
    op_34: LOAD(int32_t, (uint64_t)(int64_t)v)
    op_35: LOAD(uint32_t, v)
    op_36: STORE(uint32_t)
    op_37: STORE(uint64_t)
    op_38: STORE(uint32_t)
    op_39: STORE(uint64_t)
    op_3a: STORE(uint8_t)
    op_3b: STORE(uint16_t)
    op_3c: STORE(uint8_t)
    op_3d: STORE(uint16_t)
    op_3e: STORE(uint32_t)

/* Truncation traps unless low and high strictly or inclusively bracket the
 * operand. Every f32 is exact as a double, so one set of bounds serves both. */
#define TRUNCATE(read, in_range, result) \
    { \
        double x = (double)read(fp[in->a]); \
        if (isnan(x)) TRAP("invalid conversion to integer"); \
        if (!(in_range)) TRAP("integer overflow"); \
        fp[in->d] = (result); \
        NEXT; \
    }
#define FITS_S32 (x > -2147483649.0 && x < 2147483648.0)
#define FITS_U32 (x > -1.0 && x < 4294967296.0)
#define FITS_S64 (x >= -9223372036854775808.0 && x < 9223372036854775808.0)
#define FITS_U64 (x > -1.0 && x < 18446744073709551616.0)

    /* i32 comparisons */
    op_45: UNARY(I32(a) == 0)
    BINARY_IMM(46, I32(a) == I32(b))
    BRANCH_CMP(46, I32(a) == I32(b))
    BINARY_IMM(47, I32(a) != I32(b))
    BRANCH_CMP(47, I32(a) != I32(b))
    BINARY_IMM(48, S32(a) < S32(b))
    BRANCH_CMP(48, S32(a) < S32(b))
    BINARY_IMM(49, I32(a) < I32(b))
    BRANCH_CMP(49, I32(a) < I32(b))
    BINARY_IMM(4a, S32(a) > S32(b))
    BRANCH_CMP(4a, S32(a) > S32(b))
    BINARY_IMM(4b, I32(a) > I32(b))
    BRANCH_CMP(4b, I32(a) > I32(b))
    BINARY_IMM(4c, S32(a) <= S32(b))
    BRANCH_CMP(4c, S32(a) <= S32(b))
    BINARY_IMM(4d, I32(a) <= I32(b))
    BRANCH_CMP(4d, I32(a) <= I32(b))
    BINARY_IMM(4e, S32(a) >= S32(b))
    BRANCH_CMP(4e, S32(a) >= S32(b))
    BINARY_IMM(4f, I32(a) >= I32(b))
    BRANCH_CMP(4f, I32(a) >= I32(b))

    /* i64 comparisons */
    op_50: UNARY(a == 0)
    BINARY_IMM(51, a == b)
    BINARY_IMM(52, a != b)
    BINARY_IMM(53, S64(a) < S64(b))
    BINARY_IMM(54, a < b)
    BINARY_IMM(55, S64(a) > S64(b))
    BINARY_IMM(56, a > b)
    BINARY_IMM(57, S64(a) <= S64(b))
    BINARY_IMM(58, a <= b)
    BINARY_IMM(59, S64(a) >= S64(b))
    BINARY_IMM(5a, a >= b)

    /* float comparisons */
    op_5b: BINARY(as_f32(a) == as_f32(b))
    op_5c: BINARY(as_f32(a) != as_f32(b))
    op_5d: BINARY(as_f32(a) < as_f32(b))
    op_5e: BINARY(as_f32(a) > as_f32(b))
    op_5f: BINARY(as_f32(a) <= as_f32(b))
    op_60: BINARY(as_f32(a) >= as_f32(b))
    op_61: BINARY(as_f64(a) == as_f64(b))
    op_62: BINARY(as_f64(a) != as_f64(b))
    op_63: BINARY(as_f64(a) < as_f64(b))
    op_64: BINARY(as_f64(a) > as_f64(b))
    op_65: BINARY(as_f64(a) <= as_f64(b))
    op_66: BINARY(as_f64(a) >= as_f64(b))

    /* i32 arithmetic */
    op_67: UNARY(I32(a) ? (uint32_t)__builtin_clz(I32(a)) : 32)
    op_68: UNARY(I32(a) ? (uint32_t)__builtin_ctz(I32(a)) : 32)
    op_69: UNARY((uint32_t)__builtin_popcount(I32(a)))
    BINARY_IMM(6a, I32(a + b))
    BINARY_IMM(6b, I32(a - b))
    BINARY_IMM(6c, I32(a * b))
    op_6d: GUARDED((uint32_t)(S32(a) / S32(b)),
        if (!I32(b))
            TRAP("integer divide by zero");
        if (I32(a) == 0x80000000u && S32(b) == -1)
            TRAP("integer overflow");)
    op_6e: GUARDED(I32(a) / I32(b),
        if (!I32(b))
            TRAP("integer divide by zero");)
    op_6f: GUARDED(S32(b) == -1 ? 0 : (uint32_t)(S32(a) % S32(b)),
        if (!I32(b))
            TRAP("integer divide by zero");)
    op_70: GUARDED(I32(a) % I32(b),
        if (!I32(b))
            TRAP("integer divide by zero");)
    BINARY_IMM(71, I32(a & b))
    BINARY_IMM(72, I32(a | b))
    BINARY_IMM(73, I32(a ^ b))
    BINARY_IMM(74, I32(I32(a) << (b & 31)))
    BINARY_IMM(75, (uint32_t)(S32(a) >> (b & 31)))
    BINARY_IMM(76, I32(a) >> (b & 31))
    op_77: BINARY(rotl32(I32(a), I32(b)))
    op_78: BINARY(rotr32(I32(a), I32(b)))

    /* i64 arithmetic */
    op_79: UNARY(a ? (uint64_t)__builtin_clzll(a) : 64)
    op_7a: UNARY(a ? (uint64_t)__builtin_ctzll(a) : 64)
    op_7b: UNARY((uint64_t)__builtin_popcountll(a))
    BINARY_IMM(7c, a + b)
    BINARY_IMM(7d, a - b)
    BINARY_IMM(7e, a * b)
    op_7f: GUARDED((uint64_t)(S64(a) / S64(b)),
        if (!b)
            TRAP("integer divide by zero");
        if (a == (uint64_t)1 << 63 && S64(b) == -1)
            TRAP("integer overflow");)
    op_80: GUARDED(a / b,
        if (!b)
            TRAP("integer divide by zero");)
    op_81: GUARDED(S64(b) == -1 ? 0 : (uint64_t)(S64(a) % S64(b)),
        if (!b)
            TRAP("integer divide by zero");)
    op_82: GUARDED(a % b,
        if (!b)
            TRAP("integer divide by zero");)
    BINARY_IMM(83, a & b)
    BINARY_IMM(84, a | b)
    BINARY_IMM(85, a ^ b)
    BINARY_IMM(86, a << (b & 63))
    BINARY_IMM(87, (uint64_t)(S64(a) >> (b & 63)))
    BINARY_IMM(88, a >> (b & 63))
    op_89: BINARY(rotl64(a, b))
    op_8a: BINARY(rotr64(a, b))

    /* f32 arithmetic; abs, neg and copysign only touch the sign bit */
    op_8b: UNARY(I32(a) & 0x7fffffffu)
    op_8c: UNARY(I32(a) ^ 0x80000000u)
    op_8d: UNARY(from_f32(f32_ceil(as_f32(a))))
    op_8e: UNARY(from_f32(f32_floor(as_f32(a))))
    op_8f: UNARY(from_f32(f32_trunc(as_f32(a))))
    op_90: UNARY(from_f32(f32_nearest(as_f32(a))))
    op_91: UNARY(from_f32(f32_sqrt(as_f32(a))))
    op_92: BINARY(from_f32(as_f32(a) + as_f32(b)))
    op_93: BINARY(from_f32(as_f32(a) - as_f32(b)))
    op_94: BINARY(from_f32(as_f32(a) * as_f32(b)))
    op_95: BINARY(from_f32(as_f32(a) / as_f32(b)))
    op_96: BINARY(from_f32(f32_min(as_f32(a), as_f32(b))))
    op_97: BINARY(from_f32(f32_max(as_f32(a), as_f32(b))))
    op_98: BINARY((I32(a) & 0x7fffffffu) | (I32(b) & 0x80000000u))

    /* f64 arithmetic */
    op_99: UNARY(a & ~((uint64_t)1 << 63))
    op_9a: UNARY(a ^ (uint64_t)1 << 63)
    op_9b: UNARY(from_f64(f64_ceil(as_f64(a))))
    op_9c: UNARY(from_f64(f64_floor(as_f64(a))))
    op_9d: UNARY(from_f64(f64_trunc(as_f64(a))))
    op_9e: UNARY(from_f64(f64_nearest(as_f64(a))))
    op_9f: UNARY(from_f64(f64_sqrt(as_f64(a))))
    op_a0: BINARY(from_f64(as_f64(a) + as_f64(b)))
    op_a1: BINARY(from_f64(as_f64(a) - as_f64(b)))
    op_a2: BINARY(from_f64(as_f64(a) * as_f64(b)))
    op_a3: BINARY(from_f64(as_f64(a) / as_f64(b)))
    op_a4: BINARY(from_f64(f64_min(as_f64(a), as_f64(b))))
    op_a5: BINARY(from_f64(f64_max(as_f64(a), as_f64(b))))
    op_a6: BINARY((a & ~((uint64_t)1 << 63)) | (b & (uint64_t)1 << 63))

    /* conversions */
    op_a7: UNARY(I32(a))
    op_a8: TRUNCATE(as_f32, FITS_S32, (uint32_t)(int32_t)x)
    op_a9: TRUNCATE(as_f32, FITS_U32, (uint32_t)x)
    op_aa: TRUNCATE(as_f64, FITS_S32, (uint32_t)(int32_t)x)
    op_ab: TRUNCATE(as_f64, FITS_U32, (uint32_t)x)
    op_ac: UNARY((uint64_t)(int64_t)S32(a))
    op_ae: TRUNCATE(as_f32, FITS_S64, (uint64_t)(int64_t)x)
    op_af: TRUNCATE(as_f32, FITS_U64, (uint64_t)x)
    op_b0: TRUNCATE(as_f64, FITS_S64, (uint64_t)(int64_t)x)
    op_b1: TRUNCATE(as_f64, FITS_U64, (uint64_t)x)
    /* Integers convert straight to the target width, rounding only once. */
    op_b2: UNARY(from_f32((float)S32(a)))
    op_b3: UNARY(from_f32((float)I32(a)))
    op_b4: UNARY(from_f32((float)S64(a)))
    op_b5: UNARY(from_f32((float)a))
    op_b6: UNARY(from_f32((float)as_f64(a)))
    op_b7: UNARY(from_f64((double)S32(a)))
    op_b8: UNARY(from_f64((double)I32(a)))
    op_b9: UNARY(from_f64((double)S64(a)))
    op_ba: UNARY(from_f64((double)a))
    op_bb: UNARY(from_f64((double)as_f32(a)))

    op_c0: UNARY((uint64_t)(uint32_t)(int32_t)(int8_t)a)
    op_c1: UNARY((uint64_t)(uint32_t)(int32_t)(int16_t)a)
    op_c2: UNARY((uint64_t)(int64_t)(int8_t)a)
    op_c3: UNARY((uint64_t)(int64_t)(int16_t)a)
    op_c4: UNARY((uint64_t)(int64_t)(int32_t)a)

/* A NaN gives zero, and what lies outside the target type gives its nearest end. */
#define SATURATE(read, low, below, high, above, convert) \
    { \
        double x = (double)read(fp[in->a]); \
        fp[in->d] = isnan(x) ? 0 : (below) ? (low) : (above) ? (high) : (convert); \
        NEXT; \
    }
#define SATURATE_S32(read) \
    SATURATE(read, 0x80000000u, x <= -2147483648.0, 0x7fffffffu, x >= 2147483648.0, \
             (uint32_t)(int32_t)x)
#define SATURATE_U32(read) \
    SATURATE(read, 0, x <= 0.0, UINT32_MAX, x >= 4294967296.0, (uint32_t)x)
#define SATURATE_S64(read) \
    SATURATE(read, (uint64_t)1 << 63, x <= -9223372036854775808.0, (uint64_t)INT64_MAX, \
             x >= 9223372036854775808.0, (uint64_t)(int64_t)x)
#define SATURATE_U64(read) \
    SATURATE(read, 0, x <= 0.0, UINT64_MAX, x >= 18446744073709551616.0, (uint64_t)x)
    sat_0: SATURATE_S32(as_f32)
    sat_1: SATURATE_U32(as_f32)
    sat_2: SATURATE_S32(as_f64)
    sat_3: SATURATE_U32(as_f64)
    sat_4: SATURATE_S64(as_f32)
    sat_5: SATURATE_U64(as_f32)
    sat_6: SATURATE_S64(as_f64)
    sat_7: SATURATE_U64(as_f64)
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

static void release_instance(void *p) {
    pb_instance *in = p;
    for (uint32_t i = 0; i < in->nbodies; i++) free(in->bodies[i].code);
    free(in->bodies);
}

/* Translates every body of an analyzed module into the instance. Returns 0 or
 * PB_NO_MEMORY. */
static int translate(pb_instance *in, const pb_analysis *analysis) {
    const pb_module *m = in->m;
    const pb_functype **types = calloc((size_t)m->nimports + m->nfuncs + 1, sizeof *types);
    in->bodies = calloc((size_t)m->nfuncs + 1, sizeof *in->bodies);
    int status = types && in->bodies ? 0 : PB_NO_MEMORY;
    if (!status) {
        size_t n = 0;
        for (uint32_t i = 0; i < m->nimports; i++)
            if (m->imports[i].kind == PB_EXT_FUNC) types[n++] = &m->types[m->imports[i].u.type_index];
        for (uint32_t i = 0; i < m->nfuncs; i++) types[n++] = &m->types[m->funcs[i]];
        for (uint32_t i = 0; !status && i < m->nfuncs; i++) {
            status = pb_compile(m, types, i, analysis->funcs[i].max_height, &in->bodies[i]);
            in->nbodies = i + 1;
        }
    }
    free(types);
    return status;
}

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
    pb_analysis analysis;
    int checked = pb_analyze(m, &why, &analysis);
    if (checked != 0) FAIL(checked == PB_NO_MEMORY ? PB_EXHAUSTED : PB_INVALID, why.message);
    int translated = translate(in, &analysis);
    pb_analysis_free(&analysis);
    NEED(translated == 0);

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
        f->body = &in->bodies[i];
        f->nlocals = m->codes[i].nlocals;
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
