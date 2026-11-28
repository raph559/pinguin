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

// Connects to the guest AF_UNIX stream socket bound at guest_path (absolute, no symlinks).
// Returns a host socket fd, or -1 with errno set while nothing listens there.
int md_native_connect_unix(const char *guest_path);

// Logs every guest process and thread, with the syscall each one is in.
void md_native_dump(void);
// Logs what the app's memory is made of: written and compressed pages (what the iOS memory limit counts) of the
// translation cache, of each guest program, and of the rest of the app (where the host can tell).
void md_native_memory_report(void);

// Sends SIGKILL to every guest process. Each md_native_run then returns as its process ends, so a host can end a
// session and start another in the same process.
void md_native_kill_all(void);

// A host function guest code can call; `sig` is described in core/hostcall.h.
typedef struct { const void *fn; const char *sig; } md_native_hostcall;
// Guest code reaches calls[i] with `mov x16, #i; mov x8, #0x4d44; svc #0`. The table must stay valid.
void md_native_set_hostcalls(const md_native_hostcall *calls, size_t count);
