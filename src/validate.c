/* Validation, following the algorithm in the spec's appendix: a stack of value
 * types and a stack of control frames, one pass over each body. */
#include "validate.h"

#include <setjmp.h>
#include <stdlib.h>
#include <string.h>

#define MAX_PAGES 65536u
#define ANY 0 /* a value popped from the unreachable part of a stack */

typedef struct {
    uint8_t op;     /* the opcode that opened the frame; 0 for the body */
    uint8_t result; /* value type or PB_VOID */
    uint8_t unreachable;
    uint32_t height; /* value stack height on entry */
    uint32_t start;  /* index of the opening instruction */
} frame;

/* A run of locals, by the index just past its end. */
typedef struct {
    uint64_t end;
    uint8_t type;
} span;

typedef struct {
    const pb_module *m;
    pb_invalid *why;
    jmp_buf fail;

    /* Index spaces: imports first, then definitions. */
    uint32_t *func_types;
    pb_globaltype *global_types;
    uint32_t nfuncs, nglobals, imported_globals, ntables, nmemories;

    /* Per function scratch. */
    const pb_functype *type;
    span *locals;
    uint32_t nlocal_runs;
    uint8_t *values;
    uint32_t nvalues, values_cap;
    frame *frames;
    uint32_t nframes, frames_cap;

    const pb_export **sorted;

    /* Filled in only when the caller asked for an analysis. */
    pb_analysis *analysis;
    const pb_code *code;
    pb_funcinfo *info;
    uint32_t at; /* index of the instruction being checked */
    int no_memory;
} checker;

static _Noreturn void fail(checker *c, const char *message) {
    c->why->message = message;
    longjmp(c->fail, 1);
}

static _Noreturn void exhausted(checker *c) {
    c->no_memory = 1;
    fail(c, "out of memory");
}

static void *array(checker *c, size_t count, size_t size) {
    void *p = calloc(count ? count : 1, size);
    if (!p) exhausted(c);
    return p;
}

static void *grow(checker *c, void *old, uint32_t *cap, size_t size) {
    uint32_t next = *cap ? *cap * 2 : 64;
    if (next <= *cap) exhausted(c);
    void *p = realloc(old, (size_t)next * size);
    if (!p) exhausted(c);
    *cap = next;
    return p;
}

/* ---- value and control stacks ---- */

static frame *top(checker *c) { return &c->frames[c->nframes - 1]; }

static void push(checker *c, uint8_t type) {
    if (c->nvalues == c->values_cap)
        c->values = grow(c, c->values, &c->values_cap, sizeof *c->values);
    c->values[c->nvalues++] = type;
    if (c->info && c->nvalues > c->info->max_height) c->info->max_height = c->nvalues;
}

static uint8_t pop_any(checker *c) {
    frame *f = top(c);
    if (c->nvalues == f->height) {
        if (f->unreachable) return ANY;
        fail(c, "type mismatch");
    }
    return c->values[--c->nvalues];
}

static uint8_t pop(checker *c, uint8_t want) {
    uint8_t got = pop_any(c);
    if (got != want && got != ANY && want != ANY) fail(c, "type mismatch");
    return got == ANY ? want : got;
}

static void push_frame(checker *c, uint8_t op, uint8_t result) {
    if (c->nframes == c->frames_cap)
        c->frames = grow(c, c->frames, &c->frames_cap, sizeof *c->frames);
    c->frames[c->nframes++] = (frame){op, result, 0, c->nvalues, c->at};
}

/* Checks that the current frame left exactly its result on the stack. */
static void close_values(checker *c) {
    frame *f = top(c);
    if (f->result != PB_VOID) pop(c, f->result);
    if (c->nvalues != f->height) fail(c, "type mismatch");
}

static void set_unreachable(checker *c) {
    c->nvalues = top(c)->height;
    top(c)->unreachable = 1;
}

/* The type a branch to the given depth must carry. */
static uint8_t label_type(checker *c, uint32_t depth) {
    if (depth >= c->nframes) fail(c, "unknown label");
    const frame *f = &c->frames[c->nframes - 1 - depth];
    return f->op == 0x03 ? PB_VOID : f->result; /* loops branch to the start */
}

/* ---- branch targets ---- */

static void add_jump(checker *c, pb_jump j) {
    pb_funcinfo *f = c->info;
    if (f->njumps == f->jumps_cap)
        f->jumps = grow(c, f->jumps, &f->jumps_cap, sizeof *f->jumps);
    f->jumps[f->njumps++] = j;
}

/* Records the branch to a depth that label_type has already accepted. */
static void record_branch(checker *c, uint32_t depth) {
    if (!c->info) return;
    const frame *f = &c->frames[c->nframes - 1 - depth];
    pb_jump j = {0, f->height, f->op != 0x03 && f->result != PB_VOID};
    if (f->op == 0) j.target = c->code->body.len - 1; /* the final end returns */
    else if (f->op == 0x03) j.target = f->start + 1;
    else j.target = c->code->body.code[f->start].u.block.end + 1;
    add_jump(c, j);
}

static void first_jump(checker *c) {
    if (c->info) c->info->jump_at[c->at] = c->info->njumps;
}

/* ---- instructions ---- */

static void unary(checker *c, uint8_t in, uint8_t out) {
    pop(c, in);
    push(c, out);
}

static void binary(checker *c, uint8_t in, uint8_t out) {
    pop(c, in);
    pop(c, in);
    push(c, out);
}

static void numeric(checker *c, uint8_t op) {
    const uint8_t i = PB_I32, l = PB_I64, f = PB_F32, d = PB_F64;
    if (op == 0x45) unary(c, i, i);
    else if (op <= 0x4f) binary(c, i, i);
    else if (op == 0x50) unary(c, l, i);
    else if (op <= 0x5a) binary(c, l, i);
    else if (op <= 0x60) binary(c, f, i);
    else if (op <= 0x66) binary(c, d, i);
    else if (op <= 0x69) unary(c, i, i);
    else if (op <= 0x78) binary(c, i, i);
    else if (op <= 0x7b) unary(c, l, l);
    else if (op <= 0x8a) binary(c, l, l);
    else if (op <= 0x91) unary(c, f, f);
    else if (op <= 0x98) binary(c, f, f);
    else if (op <= 0x9f) unary(c, d, d);
    else if (op <= 0xa6) binary(c, d, d);
    else {
        /* Conversions, 0xa7 to 0xbf, as {operand, result}. */
        const uint8_t t[][2] = {
            {l, i}, {f, i}, {f, i}, {d, i}, {d, i}, {i, l}, {i, l}, {f, l}, {f, l},
            {d, l}, {d, l}, {i, f}, {i, f}, {l, f}, {l, f}, {d, f}, {i, d}, {i, d},
            {l, d}, {l, d}, {f, d}, {f, i}, {d, l}, {i, f}, {l, d},
        };
        _Static_assert(sizeof t / sizeof t[0] == 0xbf - 0xa7 + 1, "conversion table");
        unary(c, t[op - 0xa7][0], t[op - 0xa7][1]);
    }
}

static void memory_access(checker *c, const pb_instr *in) {
    /* log2 of the access width and the value type, for 0x28 to 0x3e. */
    static const uint8_t t[][2] = {
        {2, PB_I32}, {3, PB_I64}, {2, PB_F32}, {3, PB_F64}, /* loads */
        {0, PB_I32}, {0, PB_I32}, {1, PB_I32}, {1, PB_I32},
        {0, PB_I64}, {0, PB_I64}, {1, PB_I64}, {1, PB_I64}, {2, PB_I64}, {2, PB_I64},
        {2, PB_I32}, {3, PB_I64}, {2, PB_F32}, {3, PB_F64}, /* stores */
        {0, PB_I32}, {1, PB_I32}, {0, PB_I64}, {1, PB_I64}, {2, PB_I64},
    };
    _Static_assert(sizeof t / sizeof t[0] == 0x3e - 0x28 + 1, "memory table");
    if (c->nmemories == 0) fail(c, "unknown memory");
    const uint8_t *e = t[in->op - 0x28];
    if (in->u.mem.align > e[0]) fail(c, "alignment must not be larger than natural");
    if (in->op >= 0x36) { /* store */
        pop(c, e[1]);
        pop(c, PB_I32);
    } else {
        unary(c, PB_I32, e[1]);
    }
}

static uint8_t local_type(checker *c, uint32_t index) {
    if (index < c->type->nparams) return c->type->params[index];
    uint64_t i = index - c->type->nparams;
    uint32_t lo = 0, hi = c->nlocal_runs;
    while (lo < hi) { /* first run that ends after i */
        uint32_t mid = lo + (hi - lo) / 2;
        if (c->locals[mid].end > i) hi = mid;
        else lo = mid + 1;
    }
    if (lo == c->nlocal_runs) fail(c, "unknown local");
    return c->locals[lo].type;
}

static const pb_globaltype *global(checker *c, uint32_t index) {
    if (index >= c->nglobals) fail(c, "unknown global");
    return &c->global_types[index];
}

static void call(checker *c, const pb_functype *t) {
    for (uint32_t i = t->nparams; i > 0; i--) {
        /* Once an unreachable stack is empty every further pop succeeds.
         * Stopping there keeps validation linear for long parameter lists. */
        if (top(c)->unreachable && c->nvalues == top(c)->height) break;
        pop(c, t->params[i - 1]);
    }
    if (t->nresults) push(c, t->results[0]);
}

static void instruction(checker *c, const pb_instr *in) {
    switch (in->op) {
    case 0x00: set_unreachable(c); break;
    case 0x01: break;
    case 0x02: case 0x03: push_frame(c, in->op, in->u.block.type); break;
    case 0x04:
        pop(c, PB_I32);
        /* Without an else branch an if cannot produce a value. */
        if (in->u.block.type != PB_VOID && !in->u.block.other) fail(c, "type mismatch");
        push_frame(c, in->op, in->u.block.type);
        break;
    case 0x05: /* else: the decoder guarantees an open if */
        close_values(c);
        top(c)->unreachable = 0;
        if (c->info) { /* reached from the then branch: skip past the end */
            first_jump(c);
            add_jump(c, (pb_jump){c->code->body.code[top(c)->start].u.block.end + 1, 0, 0});
        }
        break;
    case 0x0b: {
        close_values(c);
        uint8_t result = top(c)->result;
        c->nframes--;
        if (c->nframes && result != PB_VOID) push(c, result);
        break;
    }
    case 0x0c: {
        uint8_t t = label_type(c, in->u.index);
        first_jump(c);
        record_branch(c, in->u.index);
        if (t != PB_VOID) pop(c, t);
        set_unreachable(c);
        break;
    }
    case 0x0d: {
        pop(c, PB_I32);
        uint8_t t = label_type(c, in->u.index);
        first_jump(c);
        record_branch(c, in->u.index);
        if (t != PB_VOID) {
            pop(c, t);
            push(c, t);
        }
        break;
    }
    case 0x0e: {
        pop(c, PB_I32);
        uint8_t t = label_type(c, in->u.table.labels[in->u.table.count]);
        for (uint32_t i = 0; i < in->u.table.count; i++)
            if (label_type(c, in->u.table.labels[i]) != t) fail(c, "type mismatch");
        first_jump(c);
        for (uint32_t i = 0; i <= in->u.table.count; i++)
            record_branch(c, in->u.table.labels[i]);
        if (t != PB_VOID) pop(c, t);
        set_unreachable(c);
        break;
    }
    case 0x0f:
        if (c->type->nresults) pop(c, c->type->results[0]);
        set_unreachable(c);
        break;
    case 0x10:
        if (in->u.index >= c->nfuncs) fail(c, "unknown function");
        call(c, &c->m->types[c->func_types[in->u.index]]);
        break;
    case 0x11:
        if (c->ntables == 0) fail(c, "unknown table");
        if (in->u.index >= c->m->ntypes) fail(c, "unknown type");
        pop(c, PB_I32);
        call(c, &c->m->types[in->u.index]);
        break;
    case 0x1a: pop_any(c); break;
    case 0x1b: {
        pop(c, PB_I32);
        uint8_t a = pop_any(c);
        push(c, pop(c, a));
        break;
    }
    case 0x20: push(c, local_type(c, in->u.index)); break;
    case 0x21: pop(c, local_type(c, in->u.index)); break;
    case 0x22: {
        uint8_t t = local_type(c, in->u.index);
        unary(c, t, t);
        break;
    }
    case 0x23: push(c, global(c, in->u.index)->type); break;
    case 0x24: {
        const pb_globaltype *g = global(c, in->u.index);
        if (!g->is_mutable) fail(c, "global is immutable");
        pop(c, g->type);
        break;
    }
    case 0x3f: case 0x40:
        if (c->nmemories == 0) fail(c, "unknown memory");
        if (in->op == 0x40) pop(c, PB_I32);
        push(c, PB_I32);
        break;
    case 0x41: push(c, PB_I32); break;
    case 0x42: push(c, PB_I64); break;
    case 0x43: push(c, PB_F32); break;
    case 0x44: push(c, PB_F64); break;
    default: /* the decoder admits no other opcodes */
        if (in->op <= 0x3e) memory_access(c, in);
        else numeric(c, in->op);
    }
}

static void function(checker *c, uint32_t index) {
    const pb_code *code = &c->m->codes[index];
    c->type = &c->m->types[c->m->funcs[index]];

    free(c->locals);
    c->locals = NULL;
    c->locals = array(c, code->nruns, sizeof *c->locals);
    c->nlocal_runs = code->nruns;
    uint64_t end = 0;
    for (uint32_t i = 0; i < code->nruns; i++) {
        end += code->runs[i].count;
        c->locals[i] = (span){end, code->runs[i].type};
    }

    c->code = code;
    if (c->analysis) {
        c->info = &c->analysis->funcs[index];
        c->info->jump_at = array(c, code->body.len, sizeof *c->info->jump_at);
    }

    c->nvalues = c->nframes = c->at = 0;
    push_frame(c, 0, c->type->nresults ? c->type->results[0] : PB_VOID);
    c->why->in_code = 1;
    c->why->func = index;
    for (uint32_t i = 0; i < code->body.len; i++) {
        c->why->instr = c->at = i;
        instruction(c, &code->body.code[i]);
    }
    c->why->in_code = 0;
}

/* ---- module level ---- */

/* An initializer: constants and reads of imported immutable globals, leaving
 * exactly one value of the wanted type. */
static void constant(checker *c, pb_expr e, uint8_t want) {
    uint32_t count = 0;
    uint8_t got = ANY;
    for (uint32_t i = 0; i + 1 < e.len; i++, count++) {
        const pb_instr *in = &e.code[i];
        switch (in->op) {
        case 0x41: got = PB_I32; break;
        case 0x42: got = PB_I64; break;
        case 0x43: got = PB_F32; break;
        case 0x44: got = PB_F64; break;
        case 0x23:
            if (in->u.index >= c->imported_globals) fail(c, "unknown global");
            if (c->global_types[in->u.index].is_mutable) fail(c, "constant expression required");
            got = c->global_types[in->u.index].type;
            break;
        default: fail(c, "constant expression required");
        }
    }
    if (count != 1 || got != want) fail(c, "type mismatch");
}

static void check_limits(checker *c, pb_limits l) {
    if (l.has_max && l.min > l.max) fail(c, "size minimum must not be greater than maximum");
}

static void check_memory(checker *c, pb_limits l) {
    if (l.min > MAX_PAGES || (l.has_max && l.max > MAX_PAGES))
        fail(c, "memory size must be at most 65536 pages (4GiB)");
    check_limits(c, l);
}

static int by_name(const void *a, const void *b) {
    const pb_export *x = *(const pb_export *const *)a, *y = *(const pb_export *const *)b;
    if (x->name.len != y->name.len) return x->name.len < y->name.len ? -1 : 1;
    return x->name.len ? memcmp(x->name.ptr, y->name.ptr, x->name.len) : 0;
}

static void exports(checker *c) {
    const pb_module *m = c->m;
    c->sorted = array(c, m->nexports, sizeof *c->sorted);
    for (uint32_t i = 0; i < m->nexports; i++) {
        const pb_export *e = &m->exports[i];
        c->sorted[i] = e;
        switch (e->kind) {
        case PB_EXT_FUNC:
            if (e->index >= c->nfuncs) fail(c, "unknown function");
            break;
        case PB_EXT_TABLE:
            if (e->index >= c->ntables) fail(c, "unknown table");
            break;
        case PB_EXT_MEMORY:
            if (e->index >= c->nmemories) fail(c, "unknown memory");
            break;
        default: global(c, e->index);
        }
    }
    qsort(c->sorted, m->nexports, sizeof *c->sorted, by_name);
    for (uint32_t i = 1; i < m->nexports; i++)
        if (by_name(&c->sorted[i - 1], &c->sorted[i]) == 0) fail(c, "duplicate export name");
}

static void module(checker *c) {
    const pb_module *m = c->m;
    for (uint32_t i = 0; i < m->ntypes; i++)
        if (m->types[i].nresults > 1) fail(c, "invalid result arity");

    /* Each count is bounded by the input size, so the sums cannot wrap. */
    c->func_types = array(c, (size_t)m->nimports + m->nfuncs, sizeof *c->func_types);
    c->global_types = array(c, (size_t)m->nimports + m->nglobals, sizeof *c->global_types);

    for (uint32_t i = 0; i < m->nimports; i++) {
        const pb_import *im = &m->imports[i];
        switch (im->kind) {
        case PB_EXT_FUNC:
            if (im->u.type_index >= m->ntypes) fail(c, "unknown type");
            c->func_types[c->nfuncs++] = im->u.type_index;
            break;
        case PB_EXT_TABLE:
            check_limits(c, im->u.limits);
            c->ntables++;
            break;
        case PB_EXT_MEMORY:
            check_memory(c, im->u.limits);
            c->nmemories++;
            break;
        default: c->global_types[c->nglobals++] = im->u.global;
        }
    }
    c->imported_globals = c->nglobals;

    for (uint32_t i = 0; i < m->nfuncs; i++) {
        if (m->funcs[i] >= m->ntypes) fail(c, "unknown type");
        c->func_types[c->nfuncs++] = m->funcs[i];
    }
    for (uint32_t i = 0; i < m->ntables; i++) check_limits(c, m->tables[i]);
    c->ntables += m->ntables;
    if (c->ntables > 1) fail(c, "multiple tables");
    for (uint32_t i = 0; i < m->nmemories; i++) check_memory(c, m->memories[i]);
    c->nmemories += m->nmemories;
    if (c->nmemories > 1) fail(c, "multiple memories");

    for (uint32_t i = 0; i < m->nglobals; i++) {
        constant(c, m->globals[i].init, m->globals[i].type.type);
        c->global_types[c->nglobals++] = m->globals[i].type;
    }

    exports(c);

    if (m->has_start) {
        if (m->start >= c->nfuncs) fail(c, "unknown function");
        const pb_functype *t = &m->types[c->func_types[m->start]];
        if (t->nparams || t->nresults) fail(c, "start function");
    }
    for (uint32_t i = 0; i < m->nelems; i++) {
        const pb_elem *e = &m->elems[i];
        if (e->table >= c->ntables) fail(c, "unknown table");
        constant(c, e->offset, PB_I32);
        for (uint32_t j = 0; j < e->count; j++)
            if (e->funcs[j] >= c->nfuncs) fail(c, "unknown function");
    }
    for (uint32_t i = 0; i < m->ndata; i++) {
        if (m->data[i].memory >= c->nmemories) fail(c, "unknown memory");
        constant(c, m->data[i].offset, PB_I32);
    }
    if (c->analysis) {
        c->analysis->funcs = array(c, m->ncodes, sizeof *c->analysis->funcs);
        c->analysis->nfuncs = m->ncodes;
    }
    for (uint32_t i = 0; i < m->ncodes; i++) function(c, i);
}

static int run(checker *c) {
    if (setjmp(c->fail)) return c->no_memory ? PB_NO_MEMORY : -1;
    module(c);
    return 0;
}

int pb_validate(const pb_module *m, pb_invalid *why) {
    return pb_analyze(m, why, NULL);
}

void pb_analysis_free(pb_analysis *a) {
    for (uint32_t i = 0; i < a->nfuncs; i++) {
        free(a->funcs[i].jump_at);
        free(a->funcs[i].jumps);
    }
    free(a->funcs);
    memset(a, 0, sizeof *a);
}

int pb_analyze(const pb_module *m, pb_invalid *why, pb_analysis *out) {
    memset(why, 0, sizeof *why);
    if (out) memset(out, 0, sizeof *out);
    checker c = {.m = m, .why = why, .analysis = out};
    int status = run(&c);
    free(c.func_types);
    free(c.global_types);
    free(c.locals);
    free(c.values);
    free(c.frames);
    free(c.sorted);
    if (status && out) pb_analysis_free(out);
    return status;
}
