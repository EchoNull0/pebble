/* A line protocol for driving the interpreter from a test runner.
 *
 *   module NAME PATH            load and instantiate; NAME may be -
 *   register NAME AS            make a module's exports importable as AS
 *   invoke NAME FIELD [T:BITS]  call an exported function
 *   get NAME FIELD              read an exported global
 *
 * NAME - is the last module instantiated. AS and FIELD are hexadecimal with an
 * x prefix, since export names may hold any character. T is i32, i64, f32 or
 * f64 and BITS is the value's bit pattern in decimal.
 *
 * Replies: "ok [T:BITS]", "malformed: ...", "invalid: ...", "unlinkable: ...",
 * "trap: ..." or "error: ..." for a command that makes no sense. */
#include "exec.h"
#include "file.h"
#include "script.h"

#include <inttypes.h>
#include <string.h>

#define MAX_NAMES 1024
#define MAX_ARGS 64
#define MAX_LINE 8192

typedef struct loaded {
    struct loaded *next;
    uint8_t *bytes;
    pb_module module;
} loaded;

typedef struct {
    char name[64];  /* script name, may be empty */
    char *as;       /* registered import name, or NULL */
    uint32_t as_len;
    pb_instance *instance;
} entry;

typedef struct {
    pb_store *store;
    loaded *modules;
    entry entries[MAX_NAMES];
    uint32_t nentries;
    pb_instance *last;
    pb_table *table;
    pb_memory *memory;
    pb_global_cell *globals[3];
    struct {
        const char *name;
        pb_func *func;
    } prints[6];
    FILE *out;
} session;

static const char *print_nothing(void *context, uint64_t *slots) {
    (void)context;
    (void)slots;
    return NULL;
}

/* The "spectest" module that the specification's tests import. Its print
 * functions stay silent so that replies are the only output. */
static int spectest_setup(session *s) {
    static const uint8_t i32[] = {PB_I32}, i32f32[] = {PB_I32, PB_F32};
    static const uint8_t f64f64[] = {PB_F64, PB_F64}, f32[] = {PB_F32}, f64[] = {PB_F64};
    const struct {
        const char *name;
        pb_functype type;
    } f[] = {
        {"print", {0, 0, NULL, NULL}},        {"print_i32", {1, 0, i32, NULL}},
        {"print_i32_f32", {2, 0, i32f32, NULL}}, {"print_f64_f64", {2, 0, f64f64, NULL}},
        {"print_f32", {1, 0, f32, NULL}},     {"print_f64", {1, 0, f64, NULL}},
    };
    for (int i = 0; i < 6; i++) {
        s->prints[i].name = f[i].name;
        if (!(s->prints[i].func = pb_host_func(s->store, &f[i].type, print_nothing, NULL))) return -1;
    }
    s->table = pb_table_new(s->store, (pb_limits){10, 20, 1});
    s->memory = pb_memory_new(s->store, (pb_limits){1, 2, 1});
    float a = 666.6f;
    double b = 666.6;
    uint32_t abits;
    uint64_t bbits;
    memcpy(&abits, &a, sizeof abits);
    memcpy(&bbits, &b, sizeof bbits);
    s->globals[0] = pb_global_new(s->store, (pb_globaltype){PB_I32, 0}, 666);
    s->globals[1] = pb_global_new(s->store, (pb_globaltype){PB_F32, 0}, abits);
    s->globals[2] = pb_global_new(s->store, (pb_globaltype){PB_F64, 0}, bbits);
    return s->table && s->memory && s->globals[0] && s->globals[1] && s->globals[2] ? 0 : -1;
}

static int is(pb_bytes b, const char *s) {
    return b.len == strlen(s) && memcmp(b.ptr, s, b.len) == 0;
}

static int spectest(session *s, pb_bytes name, pb_extern *out) {
    for (int i = 0; i < 6; i++)
        if (is(name, s->prints[i].name)) {
            *out = (pb_extern){PB_EXT_FUNC, {.func = s->prints[i].func}};
            return 0;
        }
    static const char *const globals[] = {"global_i32", "global_f32", "global_f64"};
    for (int i = 0; i < 3; i++)
        if (is(name, globals[i])) {
            *out = (pb_extern){PB_EXT_GLOBAL, {.global = s->globals[i]}};
            return 0;
        }
    if (is(name, "table")) *out = (pb_extern){PB_EXT_TABLE, {.table = s->table}};
    else if (is(name, "memory")) *out = (pb_extern){PB_EXT_MEMORY, {.memory = s->memory}};
    else return -1;
    return 0;
}

static int resolve(void *context, pb_bytes module, pb_bytes name, pb_extern *out) {
    session *s = context;
    for (uint32_t i = s->nentries; i > 0; i--) {
        const entry *e = &s->entries[i - 1];
        if (e->as && e->as_len == module.len && memcmp(e->as, module.ptr, module.len) == 0)
            return pb_find_export(e->instance, name, out);
    }
    return is(module, "spectest") ? spectest(s, name, out) : -1;
}

static void load(session *s, const char *name, const char *path) {
    loaded *l = calloc(1, sizeof *l);
    size_t size = 0;
    if (l) l->bytes = read_file(path, &size);
    if (!l || !l->bytes) {
        free(l);
        fputs("error: cannot read module\n", s->out);
        return;
    }
    l->next = s->modules;
    s->modules = l;
    pb_error e;
    int decoded = pb_decode(l->bytes, size, &l->module, &e);
    if (decoded != 0) {
        fprintf(s->out, "%s: %s\n", decoded == PB_NO_MEMORY ? "error" : "malformed", e.message);
        return;
    }
    pb_instance *instance;
    const char *message;
    switch (pb_instantiate(s->store, &l->module, resolve, s, &instance, &message)) {
    case PB_INVALID: fprintf(s->out, "invalid: %s\n", message); return;
    case PB_UNLINKABLE: fprintf(s->out, "unlinkable: %s\n", message); return;
    case PB_TRAP: fprintf(s->out, "trap: %s\n", message); return;
    case PB_EXHAUSTED: fprintf(s->out, "error: %s\n", message); return;
    case PB_OK: break;
    }
    if (s->nentries == MAX_NAMES) {
        fputs("error: too many modules\n", s->out);
        return;
    }
    entry *n = &s->entries[s->nentries++];
    snprintf(n->name, sizeof n->name, "%s", strcmp(name, "-") ? name : "");
    n->instance = s->last = instance;
    fputs("ok\n", s->out);
}

static entry *find(session *s, const char *name) {
    for (uint32_t i = s->nentries; i > 0; i--) {
        entry *e = &s->entries[i - 1];
        if (strcmp(name, "-") ? strcmp(e->name, name) == 0 : e->instance == s->last) return e;
    }
    return NULL;
}

static int nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

/* Decodes an x-prefixed hexadecimal word in place. */
static int unhex(char *word, pb_bytes *out) {
    if (*word != 'x') return -1;
    uint8_t *to = (uint8_t *)word;
    uint32_t n = 0;
    for (const char *p = word + 1; *p; p += 2, n++) {
        int hi = nibble(p[0]), lo = hi < 0 ? -1 : nibble(p[1]);
        if (lo < 0) return -1;
        to[n] = (uint8_t)(hi << 4 | lo);
    }
    *out = (pb_bytes){to, n};
    return 0;
}

static const char *type_name(uint8_t t) {
    return t == PB_I32 ? "i32" : t == PB_I64 ? "i64" : t == PB_F32 ? "f32" : "f64";
}

static void invoke(session *s, pb_func *f, char **words, int n) {
    const pb_functype *t = pb_func_type(f);
    uint64_t args[MAX_ARGS], results[1];
    if ((uint32_t)n != t->nparams) {
        fputs("error: wrong number of arguments\n", s->out);
        return;
    }
    for (int i = 0; i < n; i++) {
        const char *colon = strchr(words[i], ':');
        const char *want = type_name(t->params[i]);
        if (!colon || strncmp(words[i], want, 3) != 0) {
            fputs("error: wrong argument type\n", s->out);
            return;
        }
        args[i] = strtoull(colon + 1, NULL, 10);
    }
    const char *message;
    if (pb_invoke(s->store, f, args, results, &message) != PB_OK) {
        fprintf(s->out, "trap: %s\n", message);
        return;
    }
    fputs("ok", s->out);
    if (t->nresults) fprintf(s->out, " %s:%" PRIu64, type_name(t->results[0]), results[0]);
    fputc('\n', s->out);
}

static void command(session *s, char *line) {
    char *words[MAX_ARGS + 3];
    int n = 0;
    for (char *w = strtok(line, " \n"); w && n < MAX_ARGS + 3; w = strtok(NULL, " \n"))
        words[n++] = w;
    if (n == 3 && strcmp(words[0], "module") == 0) {
        load(s, words[1], words[2]);
        return;
    }
    entry *e = n >= 3 ? find(s, words[1]) : NULL;
    pb_bytes field;
    if (!e || unhex(words[2], &field) != 0) {
        fputs("error: bad command or unknown module\n", s->out);
        return;
    }
    if (strcmp(words[0], "register") == 0) {
        free(e->as);
        e->as = malloc(field.len ? field.len : 1);
        if (e->as) memcpy(e->as, field.ptr, field.len);
        e->as_len = field.len;
        fputs(e->as ? "ok\n" : "error: out of memory\n", s->out);
        return;
    }
    pb_extern x;
    if (pb_find_export(e->instance, field, &x) != 0) {
        fputs("error: no such export\n", s->out);
    } else if (strcmp(words[0], "invoke") == 0 && x.kind == PB_EXT_FUNC) {
        invoke(s, x.u.func, words + 3, n - 3);
    } else if (strcmp(words[0], "get") == 0 && x.kind == PB_EXT_GLOBAL) {
        fprintf(s->out, "ok %s:%" PRIu64 "\n", type_name(pb_global_type(x.u.global).type),
                pb_global_value(x.u.global));
    } else {
        fputs("error: unknown command for this export\n", s->out);
    }
}

int pb_script(FILE *in, FILE *out) {
    session *s = calloc(1, sizeof *s);
    if (!s) return 2;
    s->out = out;
    s->store = pb_store_new(NULL);
    int status = s->store && spectest_setup(s) == 0 ? 0 : 2;
    char line[MAX_LINE];
    while (status == 0 && fgets(line, sizeof line, in)) {
        if (!strchr(line, '\n')) {
            status = 2; /* truncated: refuse rather than misread */
            break;
        }
        command(s, line);
        fflush(out);
    }
    pb_store_free(s->store);
    for (uint32_t i = 0; i < s->nentries; i++) free(s->entries[i].as);
    while (s->modules) {
        loaded *next = s->modules->next;
        pb_module_free(&s->modules->module);
        free(s->modules->bytes);
        free(s->modules);
        s->modules = next;
    }
    free(s);
    return status;
}
