/* What compilers now emit as single instructions: narrowing casts, casts from
 * floating point that cannot trap, and copies and fills of whole objects. */
#include <stdint.h>
#include <string.h>

typedef struct {
    int8_t small[100];
    int16_t medium[100];
    double wide[50];
} block;

static block blocks[8];

static uint32_t mix(uint32_t h, uint64_t v) {
    h = (h ^ (uint32_t)v) * 16777619u;
    return (h ^ (uint32_t)(v >> 32)) * 16777619u;
}

uint32_t run(uint32_t seed) {
    uint32_t h = 2166136261u, x = seed + 12345;
    volatile double scale = 1e17;
    memset(blocks, (int)seed, sizeof blocks);
    for (int i = 0; i < 20000; i++) {
        x = x * 1664525u + 1013904223u;
        block *b = &blocks[x >> 29];
        b->small[x % 100] = (int8_t)(x >> 7);
        b->medium[(x >> 3) % 100] = (int16_t)(x >> 5);
        double d = (double)(int32_t)x * ((x & 8) ? scale : 3.5);
        if ((x & 255) == 0) d = d / 0.0 - d / 0.0; /* a NaN */
        float f = (float)d;
        b->wide[x % 50] = d;
        h = mix(h, (uint64_t)__builtin_wasm_trunc_saturate_s_i32_f64(d));
        h = mix(h, __builtin_wasm_trunc_saturate_u_i32_f32(f));
        h = mix(h, (uint64_t)__builtin_wasm_trunc_saturate_s_i64_f32(f));
        h = mix(h, __builtin_wasm_trunc_saturate_u_i64_f64(d));
        h = mix(h, (uint64_t)(int64_t)b->small[(x >> 9) % 100]);
        h = mix(h, (uint64_t)(int32_t)b->medium[(x >> 11) % 100]);
        h = mix(h, (uint64_t)(int32_t)(int8_t)(x >> 3));
        h = mix(h, (uint64_t)(int64_t)(int16_t)(x >> 9));
        h = mix(h, (uint64_t)(int64_t)(int32_t)(h ^ x));
        if ((x & 63) == 1) blocks[(x >> 8) & 7] = *b; /* memory.copy */
        if ((x & 1023) == 2) memset(b->small, (int)(x >> 20), x % 100);
    }
    const unsigned char *p = (const unsigned char *)blocks;
    for (size_t i = 0; i < sizeof blocks; i++) h = mix(h, p[i]);
    return h;
}
