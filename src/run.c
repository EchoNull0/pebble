/* "pebble run": instantiate one module without imports and call an export.
 * "pebble wasi": run a program against the WASI functions of wasi.c. */
#include "exec.h"
#include "file.h"
#include "run.h"
#include "wasi.h"

#include <errno.h>
#include <inttypes.h>
#include <string.h>

static const char *type_name(uint8_t t) {
    return t == PB_I32 ? "i32" : t == PB_I64 ? "i64" : t == PB_F32 ? "f32" : "f64";
}

/* Integers may be given signed or unsigned, in decimal or 0x hexadecimal. */
static int parse_value(const char *text, uint8_t type, uint64_t *out) {
    char *end;
    errno = 0;
    if (!*text) return -1;
    if (type == PB_F32) {
        float f = strtof(text, &end);
        uint32_t bits;
        memcpy(&bits, &f, sizeof bits);
        *out = bits;
    } else if (type == PB_F64) {
        double d = strtod(text, &end);
        memcpy(out, &d, sizeof *out);
    } else if (*text == '-') {
        long long v = strtoll(text, &end, 0);
        if (errno || (type == PB_I32 && v < INT32_MIN)) return -1;
        *out = type == PB_I32 ? (uint32_t)v : (uint64_t)v;
    } else {
        unsigned long long v = strtoull(text, &end, 0);
        if (errno || (type == PB_I32 && v > UINT32_MAX)) return -1;
        *out = v;
    }
    return *end ? -1 : 0;
}

static void print_value(uint8_t type, uint64_t v) {
    printf("%s: ", type_name(type));
    if (type == PB_I32) {
        printf("%" PRIu32 "\n", (uint32_t)v);
    } else if (type == PB_I64) {
        printf("%" PRIu64 "\n", v);
    } else if (type == PB_F32) {
        uint32_t bits = (uint32_t)v;
        float f;
        memcpy(&f, &bits, sizeof f);
        printf("%.9g\n", (double)f);
    } else {
        double d;
        memcpy(&d, &v, sizeof d);
        printf("%.17g\n", d);
    }
}

static int call(pb_store *s, pb_instance *in, const char *name, int nargs, char **args) {
    pb_extern x;
    pb_bytes wanted = {(const uint8_t *)name, (uint32_t)strlen(name)};
    if (pb_find_export(in, wanted, &x) != 0 || x.kind != PB_EXT_FUNC) {
        fprintf(stderr, "no exported function named %s\n", name);
        return 2;
    }
    const pb_functype *t = pb_func_type(x.u.func);
    if ((uint32_t)nargs != t->nparams) {
        fprintf(stderr, "%s takes %" PRIu32 " arguments\n", name, t->nparams);
        return 2;
    }
    uint64_t *values = calloc(nargs ? (size_t)nargs : 1, sizeof *values);
    if (!values) {
        fprintf(stderr, "out of memory\n");
        return 2;
    }
    for (int i = 0; i < nargs; i++) {
        if (parse_value(args[i], t->params[i], &values[i]) != 0) {
            fprintf(stderr, "not an %s: %s\n", type_name(t->params[i]), args[i]);
            free(values);
            return 2;
        }
    }
    uint64_t result = 0; /* 1.0 functions have at most one */
    const char *message;
    pb_status status = pb_invoke(s, x.u.func, values, &result, &message);
    free(values);
    if (status != PB_OK) {
        fprintf(stderr, "trap: %s\n", message);
        return 1;
    }
    if (t->nresults) print_value(t->results[0], result);
    return 0;
}

int pb_run(const char *path, const char *name, int nargs, char **args) {
    size_t size;
    uint8_t *bytes = read_file(path, &size);
    if (!bytes) {
        fprintf(stderr, "cannot read %s\n", path);
        return 2;
    }
    pb_module m;
    pb_error e;
    if (pb_decode(bytes, size, &m, &e) != 0) {
        fprintf(stderr, "cannot decode %s: %s\n", path, e.message);
        free(bytes);
        return 2;
    }
    int status = 2;
    pb_store *s = pb_store_new(NULL);
    if (!s) {
        fprintf(stderr, "out of memory\n");
    } else {
        pb_instance *in;
        const char *message;
        pb_status made = pb_instantiate(s, &m, NULL, NULL, &in, &message);
        if (made == PB_OK)
            status = call(s, in, name, nargs, args);
        else
            fprintf(stderr, "cannot instantiate %s: %s\n", path, message);
        if (made == PB_TRAP) status = 1;
    }
    pb_store_free(s);
    pb_module_free(&m);
    free(bytes);
    return status;
}

typedef struct {
    pb_wasi *wasi;
    pb_bytes missing_module, missing_name; /* the first import not provided */
} linker;

static int resolve_wasi(void *context, pb_bytes module, pb_bytes name, pb_extern *out) {
    linker *l = context;
    if (pb_wasi_resolve(l->wasi, module, name, out) == 0) return 0;
    l->missing_module = module;
    l->missing_name = name;
    return -1;
}

int pb_run_wasi(const char *path, int argc, const char *const *argv, int envc,
                const char *const *env) {
    size_t size;
    uint8_t *bytes = read_file(path, &size);
    if (!bytes) {
        fprintf(stderr, "cannot read %s\n", path);
        return 2;
    }
    pb_module m;
    pb_error e;
    if (pb_decode(bytes, size, &m, &e) != 0) {
        fprintf(stderr, "cannot decode %s: %s\n", path, e.message);
        free(bytes);
        return 2;
    }
    int status = 2;
    pb_store *s = pb_store_new(NULL);
    pb_wasi_config config = {argc, argv, envc, env, {0, 1, 2}};
    linker l = {s ? pb_wasi_new(s, &config) : NULL, {0}, {0}};
    if (!l.wasi) {
        fprintf(stderr, "out of memory\n");
    } else {
        pb_instance *in;
        const char *message;
        uint32_t code = 0;
        pb_status result = pb_instantiate(s, &m, resolve_wasi, &l, &in, &message);
        if (result == PB_OK) result = pb_wasi_start(l.wasi, in, &code, &message);
        if (result == PB_OK) {
            status = code > 255 ? 255 : (int)code;
        } else if (result == PB_TRAP) {
            fprintf(stderr, "trap: %s\n", message);
            status = 134;
        } else if (l.missing_name.ptr) {
            fprintf(stderr, "cannot instantiate %s: %s %.*s.%.*s\n", path, message,
                    (int)l.missing_module.len, (const char *)l.missing_module.ptr,
                    (int)l.missing_name.len, (const char *)l.missing_name.ptr);
        } else {
            fprintf(stderr, "cannot run %s: %s\n", path, message);
        }
    }
    pb_wasi_free(l.wasi);
    pb_store_free(s);
    pb_module_free(&m);
    free(bytes);
    return status;
}
