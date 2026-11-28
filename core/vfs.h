#pragma once
#include "linux_abi.h"
#include "proc.h"
#include <stdbool.h>

// MD_IN_ROOT: dirfd is the root of the walk, as with openat2's RESOLVE_IN_ROOT: absolute paths and links start
// there and ".." does not climb above it.
enum { MD_FOLLOW_LAST = 1, MD_IN_ROOT = 2 };

// Resolves a guest path against dirfd (MD_AT_FDCWD or an open directory) into a canonical guest absolute
// path with every symlink expanded, except a final symlink when MD_FOLLOW_LAST is clear.
int md_vfs_resolve(struct md_proc *p, int dirfd, const char *path, int flags, char out[MD_PATH_MAX]);

// Host path relative to the root directory fd for a canonical guest path ("." for "/").
const char *md_vfs_host_rel(const char *guest_abs);

// Synthesized /proc and /dev entries. md_vfs_special returns 1 when it handled guest_abs.
struct md_file;
int md_vfs_open_special(struct md_proc *p, const char *guest_abs, int linux_flags, struct md_file **out);
int md_vfs_readlink_special(struct md_proc *p, const char *guest_abs, char *buf, size_t len, bool *handled);
bool md_vfs_is_special(const char *guest_abs);
// follow: stat what a /proc/<pid>/fd/N link refers to instead of the link.
int md_vfs_stat_special(struct md_proc *p, const char *guest_abs, struct md_linux_stat *st, bool follow, bool *handled);
