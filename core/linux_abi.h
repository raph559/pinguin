#pragma once
// Linux AArch64 user ABI definitions, independent of the host's headers.
#include <stdint.h>

struct md_linux_timespec { int64_t tv_sec; int64_t tv_nsec; };

struct md_linux_stat {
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
    struct md_linux_timespec st_atim, st_mtim, st_ctim;
    uint32_t unused[2];
};
_Static_assert(sizeof(struct md_linux_stat) == 128, "Linux AArch64 struct stat");

struct md_linux_statx_timestamp { int64_t tv_sec; uint32_t tv_nsec; int32_t reserved; };
struct md_linux_statx {
    uint32_t stx_mask, stx_blksize;
    uint64_t stx_attributes;
    uint32_t stx_nlink, stx_uid, stx_gid;
    uint16_t stx_mode, spare0;
    uint64_t stx_ino, stx_size, stx_blocks, stx_attributes_mask;
    struct md_linux_statx_timestamp stx_atime, stx_btime, stx_ctime, stx_mtime;
    uint32_t stx_rdev_major, stx_rdev_minor, stx_dev_major, stx_dev_minor;
    uint64_t spare2[14];
};
_Static_assert(sizeof(struct md_linux_statx) == 256, "Linux struct statx");

enum {
    MD_O_ACCMODE = 3, MD_O_CREAT = 0100, MD_O_EXCL = 0200, MD_O_NOCTTY = 0400, MD_O_TRUNC = 01000,
    MD_O_APPEND = 02000, MD_O_NONBLOCK = 04000, MD_O_DSYNC = 010000, MD_O_DIRECTORY = 040000,
    MD_O_NOFOLLOW = 0100000, MD_O_DIRECT = 0200000, MD_O_LARGEFILE = 0400000, MD_O_NOATIME = 01000000,
    MD_O_CLOEXEC = 02000000, MD_O_SYNC = 04010000, MD_O_PATH = 010000000, MD_O_TMPFILE = 020200000,
};

enum { MD_AT_FDCWD = -100, MD_AT_SYMLINK_NOFOLLOW = 0x100, MD_AT_REMOVEDIR = 0x200,
       MD_AT_SYMLINK_FOLLOW = 0x400, MD_AT_EMPTY_PATH = 0x1000, MD_AT_EACCESS = 0x200 };

enum {
    MD_EPERM = 1, MD_ENOENT = 2, MD_ESRCH = 3, MD_EINTR = 4, MD_EIO = 5, MD_ENXIO = 6, MD_E2BIG = 7,
    MD_ENOEXEC = 8, MD_EBADF = 9, MD_ECHILD = 10, MD_EAGAIN = 11, MD_ENOMEM = 12, MD_EACCES = 13,
    MD_EFAULT = 14, MD_EBUSY = 16, MD_EEXIST = 17, MD_EXDEV = 18, MD_ENODEV = 19, MD_ENOTDIR = 20,
    MD_EISDIR = 21, MD_EINVAL = 22, MD_ENFILE = 23, MD_EMFILE = 24, MD_ENOTTY = 25, MD_EFBIG = 27,
    MD_ENOSPC = 28, MD_ESPIPE = 29, MD_EROFS = 30, MD_EMLINK = 31, MD_EPIPE = 32, MD_ERANGE = 34,
    MD_EDEADLK = 35, MD_ENAMETOOLONG = 36, MD_ENOSYS = 38, MD_ENOTEMPTY = 39, MD_ELOOP = 40,
    MD_EIDRM = 43, MD_ENODATA = 61, MD_ETIME = 62, MD_EOVERFLOW = 75, MD_EBADFD = 77, MD_ENOTSOCK = 88, MD_EOPNOTSUPP = 95,
    MD_ENOPROTOOPT = 92, MD_EPROTONOSUPPORT = 93, MD_EAFNOSUPPORT = 97, MD_EADDRINUSE = 98, MD_ECONNRESET = 104, MD_ENOBUFS = 105, MD_EISCONN = 106, MD_ENOTCONN = 107,
    MD_ETIMEDOUT = 110, MD_ECONNREFUSED = 111, MD_EALREADY = 114, MD_EINPROGRESS = 115,
};

enum {
    MD_AT_NULL = 0, MD_AT_PHDR = 3, MD_AT_PHENT = 4, MD_AT_PHNUM = 5, MD_AT_PAGESZ = 6, MD_AT_BASE = 7,
    MD_AT_FLAGS = 8, MD_AT_ENTRY = 9, MD_AT_UID = 11, MD_AT_EUID = 12, MD_AT_GID = 13, MD_AT_EGID = 14,
    MD_AT_PLATFORM = 15, MD_AT_HWCAP = 16, MD_AT_CLKTCK = 17, MD_AT_SECURE = 23, MD_AT_RANDOM = 25,
    MD_AT_HWCAP2 = 26, MD_AT_EXECFN = 31, MD_AT_MINSIGSTKSZ = 51,
};

#define MD_HWCAP_CPUID (1ull << 11)
