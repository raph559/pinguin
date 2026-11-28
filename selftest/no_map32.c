// An x86-64 library preloaded into games. Mono asks for its code memory below 2 GiB (MAP_32BIT), which iOS cannot
// give, and crashes when refused. Mono works with code anywhere, as on macOS, which has no such flag: this drops it.
#define _GNU_SOURCE
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

void *mmap(void *at, size_t length, int protection, int flags, int fd, off_t offset) {
    return (void *)syscall(SYS_mmap, at, length, protection, flags & ~MAP_32BIT, fd, offset);
}

void *mmap64(void *at, size_t length, int protection, int flags, int fd, off64_t offset) {
    return (void *)syscall(SYS_mmap, at, length, protection, flags & ~MAP_32BIT, fd, offset);
}
