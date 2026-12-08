#pragma once
#include "linux_abi.h"
#include "proc.h"
#include <stdbool.h>

// PINGUIN_IN_ROOT: dirfd is the root of the walk, as with openat2's RESOLVE_IN_ROOT: absolute paths and links start
// there and ".." does not climb above it.
enum { PINGUIN_FOLLOW_LAST = 1, PINGUIN_IN_ROOT = 2 };

// Resolves a guest path against dirfd (PINGUIN_AT_FDCWD or an open directory) into a canonical guest absolute
// path with every symlink expanded, except a final symlink when PINGUIN_FOLLOW_LAST is clear.
int pinguin_vfs_resolve(struct pinguin_proc *p, int dirfd, const char *path, int flags, char out[PINGUIN_PATH_MAX]);

// What the last pinguin_vfs_resolve on this thread learnt with its one host lookup of `abs` (a path without links),
// taken once: true with its status in *st and *err 0, or true with *err ENOENT, so the call that resolved it needs no
// second lookup; false when that resolve walked the path or resolved another.
struct stat;
bool pinguin_vfs_take_lookup(const struct pinguin_proc *p, const char *abs, struct stat *st, int *err);

// The guest changed what is in its directories (a name made, removed or moved) or a file's status: earlier lookups
// are no longer answered from memory. pinguin_vfs_forget_path drops only what was known of one canonical guest path.
void pinguin_vfs_forget(void);
void pinguin_vfs_forget_path(const char *abs);

// Host path relative to the root directory fd for a canonical guest path ("." for "/").
const char *pinguin_vfs_host_rel(const char *guest_abs);

// Synthesized /proc and /dev entries. pinguin_vfs_special returns 1 when it handled guest_abs.
struct pinguin_file;
int pinguin_vfs_open_special(struct pinguin_proc *p, const char *guest_abs, int linux_flags, struct pinguin_file **out);
int pinguin_vfs_readlink_special(struct pinguin_proc *p, const char *guest_abs, char *buf, size_t len, bool *handled);
bool pinguin_vfs_is_special(const char *guest_abs);
// follow: stat what a /proc/<pid>/fd/N link refers to instead of the link.
int pinguin_vfs_stat_special(struct pinguin_proc *p, const char *guest_abs, struct pinguin_linux_stat *st, bool follow, bool *handled);
