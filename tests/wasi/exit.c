/* The ways a program ends: by returning, exit from deep inside, abort. Output
 * written before exit must still appear. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void leaving(void) { puts("atexit ran"); }

static void deeper(int n, const char *how) {
    if (n) {
        deeper(n - 1, how);
        puts("not reached");
    }
    if (!strcmp(how, "exit")) exit(42);
    if (!strcmp(how, "quick")) _Exit(7);
    if (!strcmp(how, "abort")) abort();
}

int main(int argc, char **argv) {
    atexit(leaving);
    puts("started");
    fflush(stdout);
    if (argc > 1 && strcmp(argv[1], "return")) deeper(50, argv[1]);
    return 0;
}
