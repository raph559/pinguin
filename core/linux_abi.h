#pragma once
// Linux AArch64 user ABI definitions, independent of the host's headers.
#include <stdint.h>

struct pinguin_linux_timespec { int64_t tv_sec; int64_t tv_nsec; };

// The guest's user and group: getuid() and getgid() return it, and the app's own files belong to it (stat).
enum { PINGUIN_GUEST_UID = 1000 };

struct pinguin_linux_stat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_rdev;
    uint64_t pad1;
    int64_t st_size;
    int32_t st_blksize;
    int32_t pad2;
    int64_t st_blocks;
    struct pinguin_linux_timespec st_atim, st_mtim, st_ctim;
    uint32_t unused[2];
};
_Static_assert(sizeof(struct pinguin_linux_stat) == 128, "Linux AArch64 struct stat");

struct pinguin_linux_statx_timestamp { int64_t tv_sec; uint32_t tv_nsec; int32_t reserved; };
struct pinguin_linux_statx {
    uint32_t stx_mask, stx_blksize;
    uint64_t stx_attributes;
    uint32_t stx_nlink, stx_uid, stx_gid;
    uint16_t stx_mode, spare0;
    uint64_t stx_ino, stx_size, stx_blocks, stx_attributes_mask;
    struct pinguin_linux_statx_timestamp stx_atime, stx_btime, stx_ctime, stx_mtime;
    uint32_t stx_rdev_major, stx_rdev_minor, stx_dev_major, stx_dev_minor;
    uint64_t spare2[14];
};
_Static_assert(sizeof(struct pinguin_linux_statx) == 256, "Linux struct statx");

enum {
    PINGUIN_O_ACCMODE = 3, PINGUIN_O_CREAT = 0100, PINGUIN_O_EXCL = 0200, PINGUIN_O_NOCTTY = 0400, PINGUIN_O_TRUNC = 01000,
    PINGUIN_O_APPEND = 02000, PINGUIN_O_NONBLOCK = 04000, PINGUIN_O_DSYNC = 010000, PINGUIN_O_DIRECTORY = 040000,
    PINGUIN_O_NOFOLLOW = 0100000, PINGUIN_O_DIRECT = 0200000, PINGUIN_O_LARGEFILE = 0400000, PINGUIN_O_NOATIME = 01000000,
    PINGUIN_O_CLOEXEC = 02000000, PINGUIN_O_SYNC = 04010000, PINGUIN_O_PATH = 010000000, PINGUIN_O_TMPFILE = 020200000,
};

enum { PINGUIN_AT_FDCWD = -100, PINGUIN_AT_SYMLINK_NOFOLLOW = 0x100, PINGUIN_AT_REMOVEDIR = 0x200,
       PINGUIN_AT_SYMLINK_FOLLOW = 0x400, PINGUIN_AT_EMPTY_PATH = 0x1000, PINGUIN_AT_EACCESS = 0x200 };

enum {
    PINGUIN_EPERM = 1, PINGUIN_ENOENT = 2, PINGUIN_ESRCH = 3, PINGUIN_EINTR = 4, PINGUIN_EIO = 5, PINGUIN_ENXIO = 6, PINGUIN_E2BIG = 7,
    PINGUIN_ENOEXEC = 8, PINGUIN_EBADF = 9, PINGUIN_ECHILD = 10, PINGUIN_EAGAIN = 11, PINGUIN_ENOMEM = 12, PINGUIN_EACCES = 13,
    PINGUIN_EFAULT = 14, PINGUIN_EBUSY = 16, PINGUIN_EEXIST = 17, PINGUIN_EXDEV = 18, PINGUIN_ENODEV = 19, PINGUIN_ENOTDIR = 20,
    PINGUIN_EISDIR = 21, PINGUIN_EINVAL = 22, PINGUIN_ENFILE = 23, PINGUIN_EMFILE = 24, PINGUIN_ENOTTY = 25, PINGUIN_EFBIG = 27,
    PINGUIN_ENOSPC = 28, PINGUIN_ESPIPE = 29, PINGUIN_EROFS = 30, PINGUIN_EMLINK = 31, PINGUIN_EPIPE = 32, PINGUIN_ERANGE = 34,
    PINGUIN_EDEADLK = 35, PINGUIN_ENAMETOOLONG = 36, PINGUIN_ENOSYS = 38, PINGUIN_ENOTEMPTY = 39, PINGUIN_ELOOP = 40,
    PINGUIN_EIDRM = 43, PINGUIN_ENODATA = 61, PINGUIN_ETIME = 62, PINGUIN_EOVERFLOW = 75, PINGUIN_EBADFD = 77, PINGUIN_ENOTSOCK = 88, PINGUIN_EOPNOTSUPP = 95,
    PINGUIN_ENOPROTOOPT = 92, PINGUIN_EPROTONOSUPPORT = 93, PINGUIN_EAFNOSUPPORT = 97, PINGUIN_EADDRINUSE = 98, PINGUIN_ECONNRESET = 104, PINGUIN_ENOBUFS = 105, PINGUIN_EISCONN = 106, PINGUIN_ENOTCONN = 107,
    PINGUIN_ETIMEDOUT = 110, PINGUIN_ECONNREFUSED = 111, PINGUIN_EALREADY = 114, PINGUIN_EINPROGRESS = 115,
};

enum {
    PINGUIN_AT_NULL = 0, PINGUIN_AT_PHDR = 3, PINGUIN_AT_PHENT = 4, PINGUIN_AT_PHNUM = 5, PINGUIN_AT_PAGESZ = 6, PINGUIN_AT_BASE = 7,
    PINGUIN_AT_FLAGS = 8, PINGUIN_AT_ENTRY = 9, PINGUIN_AT_UID = 11, PINGUIN_AT_EUID = 12, PINGUIN_AT_GID = 13, PINGUIN_AT_EGID = 14,
    PINGUIN_AT_PLATFORM = 15, PINGUIN_AT_HWCAP = 16, PINGUIN_AT_CLKTCK = 17, PINGUIN_AT_SECURE = 23, PINGUIN_AT_RANDOM = 25,
    PINGUIN_AT_HWCAP2 = 26, PINGUIN_AT_EXECFN = 31, PINGUIN_AT_MINSIGSTKSZ = 51,
};

#define PINGUIN_HWCAP_CPUID (1ull << 11)
