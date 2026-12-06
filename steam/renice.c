// Minimal renice(1) for guest environments without util-linux renice.
// Supports: renice [-n] <priority> [-p|-g] <id>...
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>

int main(int argc, char **argv) {
    int i = 1;
    if (i < argc && !strcmp(argv[i], "-n")) i++;
    if (i >= argc) return 1;
    char *end = NULL;
    long prio = strtol(argv[i++], &end, 10);
    if (!end || *end) return 1;
    int which = PRIO_PROCESS;
    int rc = 0;
    for (; i < argc; i++) {
        if (!strcmp(argv[i], "-p")) { which = PRIO_PROCESS; continue; }
        if (!strcmp(argv[i], "-g")) { which = PRIO_PGRP; continue; }
        long who = strtol(argv[i], &end, 10);
        if (!end || *end || who < 0) { rc = 1; continue; }
        if (setpriority(which, (id_t)who, (int)prio) != 0) rc = 1;
    }
    return rc;
}
