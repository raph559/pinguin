// An x86-64 library preloaded into games. Mono asks for its code memory below 2 GiB (MAP_32BIT), which iOS cannot
// give. Its Linux build needs that only so that calls between pieces of its code fit a 32-bit displacement: with the
// memory far apart it stops on an assertion. So each such request is placed within 512 MiB of the library asking.
#define _GNU_SOURCE
#include <stddef.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

static void *map(void *at, size_t length, int protection, int flags, int fd, off_t offset) {
    return (void *)syscall(SYS_mmap, at, length, protection, flags, fd, offset);
}

static void *near(uintptr_t caller, size_t length, int protection, int flags, int fd, off_t offset) {
    for (int step = 1; step <= 15; step++)
        for (int side = -1; side <= 1; side += 2) {
            uintptr_t hint = (caller + (uintptr_t)(intptr_t)(side * step) * (32u << 20)) & ~(uintptr_t)0xffff;
            void *at = map((void *)hint, length, protection, flags, fd, offset);
            if (at == MAP_FAILED) return at;
            intptr_t away = (intptr_t)((uintptr_t)at - caller);
            if (away > -(512 << 20) && away < (512 << 20)) return at;
            syscall(SYS_munmap, at, length);
        }
    return map(NULL, length, protection, flags, fd, offset);
}

static void *placed(void *caller, void *at, size_t length, int protection, int flags, int fd, off_t offset) {
    if (flags & MAP_32BIT) return near((uintptr_t)caller, length, protection, flags & ~MAP_32BIT, fd, offset);
    return map(at, length, protection, flags, fd, offset);
}

void *mmap(void *at, size_t length, int protection, int flags, int fd, off_t offset) {
    return placed(__builtin_return_address(0), at, length, protection, flags, fd, offset);
}

void *mmap64(void *at, size_t length, int protection, int flags, int fd, off64_t offset) {
    return placed(__builtin_return_address(0), at, length, protection, flags, fd, offset);
}
