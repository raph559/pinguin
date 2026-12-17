#include "pinguin_test.h"
#include "host.h"
#include "region_alias.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

PINGUIN_TEST(gpu_mapping_aliases_require_the_same_object_offset_and_length) {
    struct pinguin_shared_range ranges[] = {
        {1, 0, 64, 48}, {2, 0, 64, 48}, {1, 0, 32, 32}, {1, 32, 64, 48},
        {1, 0, 64, 64}, {0, 0, 64, 64}, {1, 0, 64, 16}, {0, 0, 64, 64},
        {0x100000001ull, 0, 64, 48}, {2, 0, 64, 48},
    };
    PINGUIN_EXPECT_EQ(pinguin_repeated_bytes(NULL, 0), 0);
    PINGUIN_EXPECT_EQ(pinguin_repeated_bytes(ranges, sizeof(ranges) / sizeof(*ranges)), 48 + 16 + 48);
}

PINGUIN_TEST(jit_executes) {
    pinguin_jit_region region;
    PINGUIN_EXPECT_EQ(pinguin_host_jit_reserve(1 << 20, &region), 0);
    PINGUIN_EXPECT_EQ((uintptr_t)region.rw % pinguin_host_page_size(), 0);
    PINGUIN_EXPECT_EQ((uintptr_t)region.rx % pinguin_host_page_size(), 0);
    static const uint32_t code[] = {0x52800540, 0xd65f03c0};
    memcpy(region.rw, code, sizeof(code));
    pinguin_host_jit_flush(region.rx, sizeof(code));
    int (*fn)(void) = (int (*)(void))region.rx;
    PINGUIN_EXPECT_EQ(fn(), 42);
}

PINGUIN_TEST(errno_identity_linux) {
    PINGUIN_EXPECT_EQ(pinguin_host_errno_to_linux(ENOENT), 2);
    PINGUIN_EXPECT_EQ(pinguin_host_errno_to_linux(EAGAIN), 11);
}

static _Atomic uint32_t wait_word;
static _Atomic int woke;

static void *waiter(void *unused) {
    struct timespec timeout = {2, 0};
    pinguin_host_wait(&wait_word, 0, &timeout);
    atomic_store(&woke, atomic_load(&wait_word) == 1);
    return NULL;
}

PINGUIN_TEST(wait_wake) {
    pthread_t thread;
    atomic_store(&wait_word, 0);
    atomic_store(&woke, 0);
    pthread_create(&thread, NULL, waiter, NULL);
    struct timespec pause = {0, 50 * 1000 * 1000};
    nanosleep(&pause, NULL);
    atomic_store(&wait_word, 1);
    pinguin_host_wake(&wait_word, 1);
    pthread_join(thread, NULL);
    PINGUIN_EXPECT(atomic_load(&woke));
}

PINGUIN_TEST(page_size_power_of_two) {
    size_t page = pinguin_host_page_size();
    PINGUIN_EXPECT(page >= 4096 && (page & (page - 1)) == 0);
}

PINGUIN_TEST(hwcap_clears_cpuid) {
    PINGUIN_EXPECT_EQ(pinguin_host_hwcap() & (1u << 11), 0);
}

// What the host holds above 2^47 on an arm64 kernel built for 48-bit addresses, from its map as such a process has it
// (the binary at 0xaaaa..., its first mappings near the top, the stack, the vDSO): the gaps, stopping 16 MiB below the
// stack so it can grow. A mapping below the range or across its start only moves where the gaps begin.
PINGUIN_TEST(the_space_above_47_bits_is_held_in_its_gaps) {
    const char *maps = "7fff00000000-800000010000 rw-p 00000000 00:00 0 \n"
                       "aaaaaaaa0000-aaaaaaab0000 r-xp 00000000 00:01 7 /opt/pinguin-linux\n"
                       "aaaaaaac0000-aaaaaaad0000 rw-p 00010000 00:01 7 /opt/pinguin-linux\n"
                       "ffff00000000-ffff00010000 rw-p 00000000 00:00 0 \n"
                       "fffff0000000-fffff0021000 rw-p 00000000 00:00 0                          [stack]\n"
                       "fffff0030000-fffff0031000 r-xp 00000000 00:00 0                          [vdso]\n";
    uint64_t ranges[8][2];
    size_t n = pinguin_host_free_ranges(maps, 1ull << 47, 1ull << 48, 16u << 20, ranges, 8);
    const uint64_t want[][2] = {{0x800000010000, 0xaaaaaaaa0000}, {0xaaaaaaab0000, 0xaaaaaaac0000},
                                {0xaaaaaaad0000, 0xffff00000000}, {0xffff00010000, 0xffffef000000},
                                {0xfffff0021000, 0xfffff0030000}, {0xfffff0031000, 0x1000000000000}};
    PINGUIN_EXPECT_EQ(n, 6);
    for (size_t i = 0; i < n && i < 6; i++) {
        PINGUIN_EXPECT_EQ(ranges[i][0], want[i][0]);
        PINGUIN_EXPECT_EQ(ranges[i][1], want[i][1]);
    }
    PINGUIN_EXPECT_EQ(pinguin_host_free_ranges(maps, 1ull << 47, 1ull << 48, 16u << 20, ranges, 2), 2);
    PINGUIN_EXPECT_EQ(pinguin_host_free_ranges("", 1ull << 47, 1ull << 48, 0, ranges, 8), 1);
    PINGUIN_EXPECT_EQ(ranges[0][1] - ranges[0][0], 1ull << 47);
}

// The runner's own files belong to the guest user whatever the host calls it; other owners stay as they are.
PINGUIN_TEST(own_files_belong_to_the_guest_user) {
    struct stat own = {.st_uid = getuid(), .st_gid = getgid()}, other = {.st_uid = getuid() + 1, .st_gid = getgid() + 1};
    struct pinguin_linux_stat out;
    pinguin_host_stat_to_linux(&own, &out);
    PINGUIN_EXPECT_EQ(out.st_uid, PINGUIN_GUEST_UID);
    PINGUIN_EXPECT_EQ(out.st_gid, PINGUIN_GUEST_UID);
    pinguin_host_stat_to_linux(&other, &out);
    PINGUIN_EXPECT_EQ(out.st_uid, getuid() + 1);
    PINGUIN_EXPECT_EQ(out.st_gid, getgid() + 1);
    struct pinguin_linux_statx x;
    pinguin_host_stat_to_statx(&own, &x);
    PINGUIN_EXPECT_EQ(x.stx_uid, PINGUIN_GUEST_UID);
}

// The path resolver's one-lookup check: a path is accepted only when none of its components is a symbolic link.
PINGUIN_TEST(lookup_without_links_refuses_any_link) {
    char dir[] = "/tmp/pinguin-lookup-XXXXXX";
    PINGUIN_EXPECT_EQ(mkdtemp(dir) != NULL, 1);
    int fd = open(dir, O_RDONLY | O_DIRECTORY);
    PINGUIN_EXPECT_EQ(mkdirat(fd, "real", 0700), 0);
    PINGUIN_EXPECT_EQ(close(openat(fd, "real/file", O_CREAT | O_WRONLY, 0600)), 0);
    PINGUIN_EXPECT_EQ(symlinkat("real", fd, "link"), 0);
    struct stat found, real;
    PINGUIN_EXPECT_EQ(pinguin_host_lookup_without_links(fd, "real/file", &found), 0);
    PINGUIN_EXPECT_EQ(fstatat(fd, "real/file", &real, 0), 0);
    PINGUIN_EXPECT_EQ(found.st_ino == real.st_ino && S_ISREG(found.st_mode), 1);  // the file's status, kept for stat
    errno = 0;
    PINGUIN_EXPECT_EQ(pinguin_host_lookup_without_links(fd, "link/file", NULL), -1);
    PINGUIN_EXPECT_EQ(errno, ELOOP);
    errno = 0;
    PINGUIN_EXPECT_EQ(pinguin_host_lookup_without_links(fd, "real/missing", NULL), -1);
    PINGUIN_EXPECT_EQ(errno, ENOENT);
    unlinkat(fd, "link", 0);
    unlinkat(fd, "real/file", 0);
    unlinkat(fd, "real", AT_REMOVEDIR);
    close(fd);
    rmdir(dir);
}
