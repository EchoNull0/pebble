/* Binary format decoder. Checks well-formedness only; typing and index ranges
 * are the validator's job. */
#include "module.h"

#include <setjmp.h>
#include <stdlib.h>
#include <string.h>

struct pb_chunk {
    pb_chunk *next;
    max_align_t data[];
};

/* Scratch buffers for the expression being decoded. They live in the decoder
 * so that a failure part way through can still release them. */
typedef struct {
    pb_instr *code;
    uint32_t len, cap;
    uint32_t *open; /* indices of unclosed block/loop/if */
    uint32_t depth, open_cap;
} scratch;

typedef struct {
    const uint8_t *base, *p, *end;
    pb_module *m;
    pb_error *err;
    scratch s;
    jmp_buf fail;
    int no_memory;
} decoder;

static _Noreturn void fail(decoder *d, const char *message) {
    d->err->message = message;
    d->err->offset = (size_t)(d->p - d->base);
    longjmp(d->fail, 1);
}

static _Noreturn void exhausted(decoder *d) {
    d->no_memory = 1;
    fail(d, "out of memory");
}

static void *alloc(decoder *d, size_t count, size_t size) {
    if (count == 0) return NULL;
    if (count > (SIZE_MAX - sizeof(pb_chunk)) / size) exhausted(d);
    pb_chunk *c = calloc(1, sizeof(pb_chunk) + count * size);
    if (!c) exhausted(d);
    c->next = d->m->chunks;
    d->m->chunks = c;
    return c->data;
}

static size_t remaining(const decoder *d) { return (size_t)(d->end - d->p); }

static uint8_t byte(decoder *d) {
    if (d->p == d->end) fail(d, "unexpected end of section or function");
    return *d->p++;
}

static const uint8_t *take(decoder *d, size_t n) {
    if (n > remaining(d)) fail(d, "length out of bounds");
    const uint8_t *r = d->p;
    d->p += n;
    return r;
}

static uint64_t uleb(decoder *d, unsigned bits) {
    uint64_t result = 0;
    for (unsigned shift = 0;; shift += 7) {
        uint8_t b = byte(d);
        if (shift + 7 >= bits) { /* last byte this width allows */
            if (b & 0x80) fail(d, "integer representation too long");
            if (b >> (bits - shift)) fail(d, "integer too large");
        }
        result |= (uint64_t)(b & 0x7f) << shift;
        if (!(b & 0x80)) return result;
    }
}

static uint64_t sleb(decoder *d, unsigned bits) {
    uint64_t result = 0;
    for (unsigned shift = 0;; shift += 7) {
        uint8_t b = byte(d);
        if (shift + 7 >= bits) {
            if (b & 0x80) fail(d, "integer representation too long");
            /* The sign bit and every unused bit above it must agree. */
            unsigned used = bits - shift;
            uint8_t mask = (uint8_t)(0x7f & (0xff << (used - 1)));
            if ((b & mask) != 0 && (b & mask) != mask) fail(d, "integer too large");
        }
        result |= (uint64_t)(b & 0x7f) << shift;
        if (!(b & 0x80)) {
            if ((b & 0x40) && shift + 7 < 64) result |= ~(uint64_t)0 << (shift + 7);
            return result;
        }
    }
}

static uint32_t u32(decoder *d) { return (uint32_t)uleb(d, 32); }

/* Length of a vector whose elements take at least one byte each, which bounds
 * allocations by the input size. */
static uint32_t veclen(decoder *d) {
    uint32_t n = u32(d);
    if (n > remaining(d)) fail(d, "length out of bounds");
    return n;
}

static int valid_utf8(const uint8_t *s, uint32_t n) {
    uint32_t i = 0;
    while (i < n) {
        uint8_t c = s[i++];
        if (c < 0x80) continue;
        unsigned extra;
        uint32_t cp, min;
        if ((c & 0xe0) == 0xc0) extra = 1, cp = c & 0x1f, min = 0x80;
        else if ((c & 0xf0) == 0xe0) extra = 2, cp = c & 0x0f, min = 0x800;
        else if ((c & 0xf8) == 0xf0) extra = 3, cp = c & 0x07, min = 0x10000;
        else return 0;
        if (extra > n - i) return 0;
        while (extra--) {
            uint8_t t = s[i++];
            if ((t & 0xc0) != 0x80) return 0;
            cp = cp << 6 | (t & 0x3f);
        }
        if (cp < min || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) return 0;
    }
    return 1;
}

static pb_bytes name(decoder *d) {
    pb_bytes r;
    r.len = u32(d);
    r.ptr = take(d, r.len);
    if (!valid_utf8(r.ptr, r.len)) fail(d, "invalid UTF-8 encoding");
    return r;
}

static int is_valtype(uint8_t t) { return t >= PB_F64 && t <= PB_I32; }

static uint8_t valtype(decoder *d) {
    uint8_t t = byte(d);
    if (!is_valtype(t)) fail(d, "invalid value type");
    return t;
}

static pb_limits limits(decoder *d) {
    pb_limits l = {0};
    l.has_max = (int)uleb(d, 1);
    l.min = u32(d);
    if (l.has_max) l.max = u32(d);
    return l;
}

static pb_limits tabletype(decoder *d) {
    if (byte(d) != 0x70) fail(d, "invalid element type");
    return limits(d);
}

static pb_globaltype globaltype(decoder *d) {
    pb_globaltype g;
    g.type = valtype(d);
    g.is_mutable = byte(d);
    if (g.is_mutable > 1) fail(d, "invalid mutability");
    return g;
}

/* Grows a scratch array so that it holds at least one more element. */
static void *grow(decoder *d, void *array, uint32_t *cap, size_t size) {
    uint32_t next = *cap ? *cap * 2 : 64;
    if (next <= *cap) exhausted(d);
    void *r = realloc(array, (size_t)next * size);
    if (!r) exhausted(d);
    *cap = next;
    return r;
}

static uint64_t little_endian(decoder *d, unsigned n) {
    const uint8_t *b = take(d, n);
    uint64_t r = 0;
    while (n--) r = r << 8 | b[n];
    return r;
}

static void zero_flag(decoder *d) {
    if (byte(d) != 0) fail(d, "zero flag expected");
}

/* Reads instructions up to and including the end that closes the expression.
 * Nesting is tracked on a heap stack, so deep input cannot exhaust the C stack. */
static pb_expr expression(decoder *d) {
    scratch *s = &d->s;
    s->len = s->depth = 0;
    for (;;) {
        if (d->p == d->end) fail(d, "unexpected end of section or function");
        pb_instr in;
        memset(&in, 0, sizeof in);
        in.op = byte(d);
        uint32_t at = s->len;
        int done = 0;
        switch (in.op) {
        case 0x02: case 0x03: case 0x04: /* block, loop, if */
            in.u.block.type = byte(d);
            if (in.u.block.type != PB_VOID && !is_valtype(in.u.block.type))
                fail(d, "invalid value type");
            if (s->depth == s->open_cap)
                s->open = grow(d, s->open, &s->open_cap, sizeof *s->open);
            s->open[s->depth++] = at;
            break;
        case 0x05: { /* else */
            if (s->depth == 0) fail(d, "END opcode expected");
            pb_instr *o = &s->code[s->open[s->depth - 1]];
            if (o->op != 0x04 || o->u.block.other) fail(d, "END opcode expected");
            o->u.block.other = at;
            break;
        }
        case 0x0b: /* end */
            if (s->depth == 0) done = 1;
            else s->code[s->open[--s->depth]].u.block.end = at;
            break;
        case 0x0c: case 0x0d: case 0x10:
        case 0x20: case 0x21: case 0x22: case 0x23: case 0x24:
            in.u.index = u32(d);
            break;
        case 0x0e: { /* br_table */
            uint32_t n = veclen(d);
            uint32_t *labels = alloc(d, (size_t)n + 1, sizeof *labels);
            for (uint32_t i = 0; i <= n; i++) labels[i] = u32(d);
            in.u.table.labels = labels;
            in.u.table.count = n;
            break;
        }
        case 0x11: /* call_indirect */
            in.u.index = u32(d);
            /* A reserved zero in 1.0, since read as a table index, which
             * LLVM writes five bytes long. Only table 0 exists here. */
            if (u32(d) != 0) fail(d, "zero flag expected");
            break;
        case 0x3f: case 0x40: /* memory.size, memory.grow */
            zero_flag(d);
            break;
        case 0x41: in.u.i32 = (uint32_t)sleb(d, 32); break;
        case 0x42: in.u.i64 = sleb(d, 64); break;
        case 0x43: in.u.f32 = (uint32_t)little_endian(d, 4); break;
        case 0x44: in.u.f64 = little_endian(d, 8); break;
        case 0x00: case 0x01: case 0x0f: case 0x1a: case 0x1b:
        case 0xc0: case 0xc1: case 0xc2: case 0xc3: case 0xc4: /* sign extension */
            break;
        case PB_PREFIX:
            in.u.index = u32(d);
            if (in.u.index == PB_MEMORY_COPY) {
                zero_flag(d);
                zero_flag(d);
            } else if (in.u.index == PB_MEMORY_FILL) {
                zero_flag(d);
            } else if (in.u.index > 7) {
                fail(d, "illegal opcode");
            }
            break;
        default:
            if (in.op >= 0x28 && in.op <= 0x3e) {
                in.u.mem.align = u32(d);
                in.u.mem.offset = u32(d);
            } else if (in.op < 0x45 || in.op > 0xbf) {
                fail(d, "illegal opcode");
            }
        }
        if (s->len == s->cap) s->code = grow(d, s->code, &s->cap, sizeof *s->code);
        s->code[s->len++] = in;
        if (done) break;
    }
    pb_instr *code = alloc(d, s->len, sizeof *code);
    memcpy(code, s->code, (size_t)s->len * sizeof *code);
    return (pb_expr){code, s->len};
}

static void type_section(decoder *d) {
    uint32_t n = veclen(d);
    pb_functype *v = alloc(d, n, sizeof *v);
    for (uint32_t i = 0; i < n; i++) {
        if (byte(d) != 0x60) fail(d, "invalid function type");
        v[i].nparams = veclen(d);
        uint8_t *params = alloc(d, v[i].nparams, 1);
        for (uint32_t j = 0; j < v[i].nparams; j++) params[j] = valtype(d);
        v[i].nresults = veclen(d);
        uint8_t *results = alloc(d, v[i].nresults, 1);
        for (uint32_t j = 0; j < v[i].nresults; j++) results[j] = valtype(d);
        v[i].params = params;
        v[i].results = results;
    }
    d->m->types = v;
    d->m->ntypes = n;
}

static void import_section(decoder *d) {
    uint32_t n = veclen(d);
    pb_import *v = alloc(d, n, sizeof *v);
    for (uint32_t i = 0; i < n; i++) {
        v[i].module = name(d);
        v[i].name = name(d);
        v[i].kind = byte(d);
        switch (v[i].kind) {
        case PB_EXT_FUNC: v[i].u.type_index = u32(d); break;
        case PB_EXT_TABLE: v[i].u.limits = tabletype(d); break;
        case PB_EXT_MEMORY: v[i].u.limits = limits(d); break;
        case PB_EXT_GLOBAL: v[i].u.global = globaltype(d); break;
        default: fail(d, "invalid import kind");
        }
    }
    d->m->imports = v;
    d->m->nimports = n;
}

static void function_section(decoder *d) {
    uint32_t n = veclen(d);
    uint32_t *v = alloc(d, n, sizeof *v);
    for (uint32_t i = 0; i < n; i++) v[i] = u32(d);
    d->m->funcs = v;
    d->m->nfuncs = n;
}

static void table_section(decoder *d) {
    uint32_t n = veclen(d);
    pb_limits *v = alloc(d, n, sizeof *v);
    for (uint32_t i = 0; i < n; i++) v[i] = tabletype(d);
    d->m->tables = v;
    d->m->ntables = n;
}

static void memory_section(decoder *d) {
    uint32_t n = veclen(d);
    pb_limits *v = alloc(d, n, sizeof *v);
    for (uint32_t i = 0; i < n; i++) v[i] = limits(d);
    d->m->memories = v;
    d->m->nmemories = n;
}

static void global_section(decoder *d) {
    uint32_t n = veclen(d);
    pb_global *v = alloc(d, n, sizeof *v);
    for (uint32_t i = 0; i < n; i++) {
        v[i].type = globaltype(d);
        v[i].init = expression(d);
    }
    d->m->globals = v;
    d->m->nglobals = n;
}

static void export_section(decoder *d) {
    uint32_t n = veclen(d);
    pb_export *v = alloc(d, n, sizeof *v);
    for (uint32_t i = 0; i < n; i++) {
        v[i].name = name(d);
        v[i].kind = byte(d);
        if (v[i].kind > PB_EXT_GLOBAL) fail(d, "invalid export kind");
        v[i].index = u32(d);
    }
    d->m->exports = v;
    d->m->nexports = n;
}

static void element_section(decoder *d) {
    uint32_t n = veclen(d);
    pb_elem *v = alloc(d, n, sizeof *v);
    for (uint32_t i = 0; i < n; i++) {
        v[i].table = u32(d);
        v[i].offset = expression(d);
        v[i].count = veclen(d);
        uint32_t *funcs = alloc(d, v[i].count, sizeof *funcs);
        for (uint32_t j = 0; j < v[i].count; j++) funcs[j] = u32(d);
        v[i].funcs = funcs;
    }
    d->m->elems = v;
    d->m->nelems = n;
}

static void function_body(decoder *d, pb_code *c) {
    uint32_t size = u32(d);
    if (size > remaining(d)) fail(d, "length out of bounds");
    const uint8_t *section_end = d->end;
    d->end = d->p + size;

    c->nruns = veclen(d);
    pb_localrun *runs = alloc(d, c->nruns, sizeof *runs);
    uint64_t total = 0;
    for (uint32_t i = 0; i < c->nruns; i++) {
        runs[i].count = u32(d);
        total += runs[i].count;
        if (total > UINT32_MAX) fail(d, "too many locals");
        runs[i].type = valtype(d);
    }
    c->runs = runs;
    c->nlocals = (uint32_t)total;
    c->body = expression(d);
    if (d->p != d->end) fail(d, "section size mismatch");
    d->end = section_end;
}

static void code_section(decoder *d) {
    uint32_t n = veclen(d);
    if (n != d->m->nfuncs) fail(d, "function and code section have inconsistent lengths");
    pb_code *v = alloc(d, n, sizeof *v);
    for (uint32_t i = 0; i < n; i++) function_body(d, &v[i]);
    d->m->codes = v;
    d->m->ncodes = n;
}

static void data_section(decoder *d) {
    uint32_t n = veclen(d);
    pb_data *v = alloc(d, n, sizeof *v);
    for (uint32_t i = 0; i < n; i++) {
        v[i].memory = u32(d);
        v[i].offset = expression(d);
        v[i].init.len = u32(d);
        v[i].init.ptr = take(d, v[i].init.len);
    }
    d->m->data = v;
    d->m->ndata = n;
}

static void module(decoder *d) {
    if (remaining(d) < 4) fail(d, "unexpected end");
    if (memcmp(take(d, 4), "\0asm", 4) != 0) fail(d, "magic header not detected");
    if (remaining(d) < 4) fail(d, "unexpected end");
    if (memcmp(take(d, 4), "\1\0\0\0", 4) != 0) fail(d, "unknown binary version");

    const uint8_t *file_end = d->end;
    uint8_t last = 0;
    while (d->p != file_end) {
        uint8_t id = byte(d);
        if (id > 11) fail(d, "invalid section id");
        uint32_t size = u32(d);
        if (size > remaining(d)) fail(d, "length out of bounds");
        d->end = d->p + size;
        if (id == 0) { /* custom: only the name has to be well formed */
            name(d);
            d->p = d->end;
        } else {
            /* Known sections appear at most once, in id order. */
            if (id <= last) fail(d, "junk after last section");
            last = id;
            switch (id) {
            case 1: type_section(d); break;
            case 2: import_section(d); break;
            case 3: function_section(d); break;
            case 4: table_section(d); break;
            case 5: memory_section(d); break;
            case 6: global_section(d); break;
            case 7: export_section(d); break;
            case 8:
                d->m->start = u32(d);
                d->m->has_start = 1;
                break;
            case 9: element_section(d); break;
            case 10: code_section(d); break;
            case 11: data_section(d); break;
            }
        }
        if (d->p != d->end) fail(d, "section size mismatch");
        d->end = file_end;
    }
    if (d->m->nfuncs != d->m->ncodes)
        fail(d, "function and code section have inconsistent lengths");
}

/* Kept apart from pb_decode so that no local changes between setjmp and
 * longjmp. */
static int run(decoder *d) {
    if (setjmp(d->fail)) return d->no_memory ? PB_NO_MEMORY : -1;
    module(d);
    return 0;
}

int pb_decode(const uint8_t *bytes, size_t size, pb_module *out, pb_error *err) {
    memset(out, 0, sizeof *out);
    decoder d = {.base = bytes, .p = bytes, .end = bytes + size, .m = out, .err = err};
    int status = run(&d);
    free(d.s.code);
    free(d.s.open);
    if (status) pb_module_free(out);
    return status;
}

void pb_module_free(pb_module *m) {
    pb_chunk *c = m->chunks;
    while (c) {
        pb_chunk *next = c->next;
        free(c);
        c = next;
    }
    memset(m, 0, sizeof *m);
}
