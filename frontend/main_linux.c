// mdlinux --root DIR [--env K=V]... [--cwd DIR] -- PROGRAM ARGS...
#include "mdnative.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    const char *root = NULL, *cwd = NULL;
    const char *env[256];
    int envc = 0, i = 1;
    for (; i < argc; i++) {
        if (!strcmp(argv[i], "--root") && i + 1 < argc) root = argv[++i];
        else if (!strcmp(argv[i], "--cwd") && i + 1 < argc) cwd = argv[++i];
        else if (!strcmp(argv[i], "--env") && i + 1 < argc && envc < 250) env[envc++] = argv[++i];
        else if (!strcmp(argv[i], "--")) { i++; break; }
        else break;
    }
    if (!root || i >= argc) {
        fprintf(stderr, "usage: mdlinux --root DIR [--env K=V]... [--cwd DIR] -- PROGRAM ARGS...\n");
        return 2;
    }
    static const char *const defaults[] = {"PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
                                           "HOME=/home/deck", "USER=deck", "LANG=C.UTF-8", "TERM=dumb"};
    for (size_t k = 0; k < sizeof(defaults) / sizeof(defaults[0]); k++) {
        size_t key = strchr(defaults[k], '=') - defaults[k];
        int seen = 0;
        for (int j = 0; j < envc; j++) seen |= !strncmp(env[j], defaults[k], key + 1);
        if (!seen) env[envc++] = defaults[k];
    }
    env[envc] = NULL;
    md_native_config cfg = {
        .root = root, .argv = (const char *const *)&argv[i], .envp = env, .cwd = cwd,
        .stdio = {0, 1, 2}, .log_fd = 2, .jit_bytes = 0, .x18_raw = getenv("MD_NATIVE_X18") && !strcmp(getenv("MD_NATIVE_X18"), "raw"),
    };
    int status = md_native_run(&cfg);
    if (status & 0x7f) return 128 + (status & 0x7f);
    return (status >> 8) & 0xff;
}
