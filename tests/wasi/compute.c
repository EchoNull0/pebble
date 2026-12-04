/* An ordinary program: the allocator, formatted output of every kind of number,
 * sorting and string functions. */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int by_word(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

int main(int argc, char **argv) {
    uint64_t state = argc > 1 ? strtoull(argv[1], NULL, 10) : 1;
    enum { N = 5000 };
    char **words = malloc(N * sizeof *words);
    if (!words) return 100;
    for (int i = 0; i < N; i++) {
        char text[12];
        int length = 1 + (int)(state % 10);
        for (int k = 0; k < length; k++) {
            state = state * 6364136223846793005u + 1442695040888963407u;
            text[k] = (char)('a' + (state >> 59) % 26);
        }
        text[length] = 0;
        words[i] = strdup(text);
        if (!words[i]) return 100;
    }
    qsort(words, N, sizeof *words, by_word);
    for (int i = 0; i < N; i += 250) printf("%-12s|\n", words[i]);
    double x = 0;
    for (int i = 1; i <= 20000; i++) x += sin(i) / sqrt(i);
    printf("%.17g %g %e %a\n", x, exp(x), pow(2.5, x), x);
    printf("%llu %lld %08x\n", (unsigned long long)state, (long long)state, (unsigned)state);
    long double wide = (long double)x / 3;
    printf("%.20Lg\n", wide);
    float parsed = strtof("3.14159e-7", NULL);
    printf("%.9g\n", (double)parsed);
    for (int i = 0; i < N; i++) free(words[i]);
    free(words);
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    clock_gettime(CLOCK_MONOTONIC, &b);
    printf("monotonic %s, after 2020 %s\n",
           b.tv_sec > a.tv_sec || (b.tv_sec == a.tv_sec && b.tv_nsec >= a.tv_nsec) ? "yes" : "no",
           time(NULL) > 1577836800 ? "yes" : "no");
    unsigned char r[64] = {0};
    arc4random_buf(r, sizeof r);
    int nonzero = 0;
    for (int i = 0; i < 64; i++) nonzero += r[i] != 0;
    printf("random %s\n", nonzero > 40 ? "yes" : "no");
    return 0;
}
