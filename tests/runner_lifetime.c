#include "pinguin.h"
#include <dirent.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>

static int open_fds(void) {
    DIR *dir = opendir("/proc/self/fd");
    if (!dir) return -1;
    int count = 0;
    while (readdir(dir)) count++;
    closedir(dir);
    return count;
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    const char *args[] = {"/hello", NULL}, *env[] = {NULL};
    pinguin_native_config cfg = {.root = argv[1], .argv = args, .envp = env, .stdio = {0, 1, 2}, .log_fd = 2};
    stack_t original = {0}, after = {0};
    original.ss_size = 128 * 1024;
    original.ss_sp = malloc(original.ss_size);
    if (!original.ss_sp || sigaltstack(&original, NULL)) return 3;
    if (pinguin_native_run(&cfg) != (7 << 8)) return 4;
    int before = open_fds();
    for (int i = 0; i < 12; i++) {
        args[0] = "/missing";
        if (pinguin_native_run(&cfg) != (127 << 8)) return 5;
        args[0] = "/hello";
        if (pinguin_native_run(&cfg) != (7 << 8)) return 6;
    }
    int final = open_fds();
    if (sigaltstack(NULL, &after)) return 7;
    fprintf(stderr, "host fds %d -> %d, original alternate signal stack %s\n", before, final,
            after.ss_sp == original.ss_sp ? "restored" : "replaced");
    return before < 0 || before != final || after.ss_sp != original.ss_sp || after.ss_size != original.ss_size;
}
