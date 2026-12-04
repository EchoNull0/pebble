/* Instantiation and execution of WebAssembly 1.0 modules.
 *
 * A store owns every instance, function, table, memory and global made through
 * it, and frees them all at once: a shared table can keep referring to the
 * functions of an instance whose instantiation trapped part way.
 *
 * Values are passed as uint64_t slots. i32 and f32 occupy the low 32 bits with
 * the rest zero; floats are their raw bits. */
#ifndef PEBBLE_EXEC_H
#define PEBBLE_EXEC_H

#include "module.h"

typedef struct pb_store pb_store;
typedef struct pb_instance pb_instance;
typedef struct pb_func pb_func;
typedef struct pb_table pb_table;
typedef struct pb_memory pb_memory;
typedef struct pb_global_cell pb_global_cell;

typedef struct {
    uint8_t kind; /* PB_EXT_* */
    union {
        pb_func *func;
        pb_table *table;
        pb_memory *memory;
        pb_global_cell *global;
    } u;
} pb_extern;

/* A function provided by the embedder. slots holds the arguments on entry and
 * must hold the results on return. Returns NULL, or a trap message. It must not
 * call back into the same store. */
typedef const char *(*pb_hostfn)(void *context, uint64_t *slots);

/* Finds the value for an import. Returns 0 when found. */
typedef int (*pb_resolver)(void *context, pb_bytes module, pb_bytes name, pb_extern *out);

typedef struct {
    uint32_t stack_slots; /* parameters, locals and operands of all frames */
    uint32_t call_depth;
    uint32_t max_pages;    /* largest memory, in 64 KiB pages */
    uint32_t max_elements; /* largest table */
    uint64_t fuel; /* calls plus backward branches allowed per invocation, 0 = no limit */
} pb_config;

extern const pb_config pb_default_config;

/* PB_EXHAUSTED: out of memory, or the module asks for more than the store's
 * limits allow. */
typedef enum { PB_OK, PB_INVALID, PB_UNLINKABLE, PB_TRAP, PB_EXHAUSTED } pb_status;

pb_store *pb_store_new(const pb_config *config); /* NULL: defaults, or out of memory */
void pb_store_free(pb_store *s);

/* These return NULL when out of memory or over the store's limits. The function
 * type is copied. */
pb_func *pb_host_func(pb_store *s, const pb_functype *type, pb_hostfn fn, void *context);
pb_table *pb_table_new(pb_store *s, pb_limits limits);
pb_memory *pb_memory_new(pb_store *s, pb_limits limits);
pb_global_cell *pb_global_new(pb_store *s, pb_globaltype type, uint64_t value);

/* Validates, links and initializes a decoded module, then runs its start
 * function. The module and its input buffer must outlive the store. On PB_TRAP
 * the segments have already been written, but no instance is returned. */
pb_status pb_instantiate(pb_store *s, const pb_module *m, pb_resolver resolve,
                         void *context, pb_instance **out, const char **message);

/* Returns 0 when the instance exports the name. */
int pb_find_export(const pb_instance *in, pb_bytes name, pb_extern *out);

/* The bytes of a memory and their number. Growing the memory moves them. */
uint8_t *pb_memory_data(const pb_memory *mem, uint64_t *size);

const pb_functype *pb_func_type(const pb_func *f);
uint64_t pb_global_value(const pb_global_cell *g);
pb_globaltype pb_global_type(const pb_global_cell *g);

/* Calls a function. args holds one slot per parameter and results receives one
 * per result. Returns PB_OK or PB_TRAP. */
pb_status pb_invoke(pb_store *s, pb_func *f, const uint64_t *args, uint64_t *results,
                    const char **message);

#endif
