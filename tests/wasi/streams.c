/* Arguments, environment, the standard streams and the exit code. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern char **environ;

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) printf("arg %d [%s]\n", i, argv[i]);
    int variables = 0;
    while (environ[variables]) variables++;
    const char *greeting = getenv("GREETING");
    printf("%d variables, GREETING=%s\n", variables, greeting ? greeting : "(unset)");

    unsigned lines = 0, bytes = 0, sum = 0;
    char line[64];
    while (fgets(line, sizeof line, stdin)) {
        size_t n = strlen(line);
        bytes += (unsigned)n;
        if (n && line[n - 1] == '\n') lines++;
        for (size_t i = 0; i < n; i++) sum = sum * 31 + (unsigned char)line[i];
    }
    printf("read %u bytes, %u lines, checksum %08x\n", bytes, lines, sum);
    fprintf(stderr, "to standard error: %d\n", argc);

    /* More than the C library buffers at once. */
    static char block[100000];
    for (size_t i = 0; i < sizeof block; i++) block[i] = (char)('a' + i % 26);
    block[sizeof block - 1] = '\n';
    fwrite(block, 1, sizeof block, stdout);

    errno = 0;
    FILE *f = fopen("missing.txt", "r");
    printf("fopen %s\n", f ? "worked" : "failed");
    return argc > 1 ? (int)strlen(argv[1]) : 0;
}
