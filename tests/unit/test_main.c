#include "pinguin_test.h"
#include <string.h>

enum { MAX_TESTS = 512 };
static struct { const char *name; pinguin_test_fn fn; } tests[MAX_TESTS];
static int count;

void pinguin_test_register(const char *name, pinguin_test_fn fn) {
    if (count < MAX_TESTS) {
        tests[count].name = name;
        tests[count].fn = fn;
        count++;
    }
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    int failures = 0, run = 0;
    for (int i = 0; i < count; i++) {
        if (argc > 1 && !strstr(tests[i].name, argv[1])) continue;
        int failed = 0;
        tests[i].fn(&failed);
        run++;
        printf("%s %s\n", failed ? "FAIL" : "ok  ", tests[i].name);
        failures += failed;
    }
    printf("%d run, %d failed\n", run, failures);
    return failures ? 1 : 0;
}
