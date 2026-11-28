#pragma once
#include <stddef.h>

typedef struct {
    const char *root;               // host directory holding the guest root filesystem
    const char *const *argv;        // guest argv; argv[0] is the guest path to run
    const char *const *envp;
    const char *cwd;                // guest working directory, "/" when NULL
    int stdio[3];                   // host fds for guest fds 0, 1 and 2
    int log_fd;                     // host fd for "MD NATIVE" diagnostics
    size_t jit_bytes;               // translation cache size; 0 selects 256 MiB
    int x18_raw;                    // leave guest x18 in the host register (probe of the host's behaviour)
} md_native_config;

// Runs the guest program and every process it starts; returns the first process's wait status.
int md_native_run(const md_native_config *cfg);

// Host path where a guest Unix socket bound at guest_path (canonical, no symlinks) can be reached.
void md_native_socket_path(const char *root, const char *guest_path, char out[104]);
