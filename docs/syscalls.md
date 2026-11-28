# Linux AArch64 Syscall Reference

Pinguin implements **180 Linux AArch64 syscalls** (using the generic `asm-generic/unistd.h` syscall numbering), plus the custom `0x4d44` hostcall trap (`core/hostcall.h`). Unimplemented syscalls return `-ENOSYS` and are logged when `MD_NATIVE_TRACE` is enabled.

## Summary by Subsystem

| Subsystem | Source File | Count |
| --- | --- | ---: |
| Filesystem and I/O | `core/sys_fs.c` | 52 |
| Miscellaneous, Identity, Time, Scheduling | `core/sys_misc.c` | 49 |
| Networking and Sockets | `core/sys_net.c` | 18 |
| Virtual Memory | `core/sys_mm.c` | 12 |
| Polling, Epoll, Eventfd, Inotify | `core/sys_poll.c` | 9 |
| Processes and Exec | `core/sys_proc.c` | 9 |
| SysV IPC | `core/sys_ipc.c` | 8 |
| Signals | `core/sys_signal.c` | 7 |
| POSIX and Interval Timers | `core/sys_timer.c` | 7 |
| Threads and Futex | `core/sys_thread.c` | 5 |
| Timerfd and File Handles | `core/sys_timerfd.c` | 4 |
| **Total** | | **180** |

---

## Filesystem and I/O (`core/sys_fs.c`)

| NR | Name | Notes |
| ---: | --- | --- |
| 17 | `getcwd` | |
| 23 | `dup` | |
| 24 | `dup3` | |
| 25 | `fcntl` | Includes `F_DUPFD*`, `F_GETFL`/`SETFL`, `F_GETFD`/`SETFD`, advisory locks |
| 29 | `ioctl` | Includes terminal size, `FIONBIO`, `FIONREAD`, socket ioctls |
| 32 | `flock` | |
| 33 | `mknodat` | |
| 34 | `mkdirat` | |
| 35 | `unlinkat` | |
| 36 | `symlinkat` | |
| 37 | `linkat` | |
| 38 | `renameat` | |
| 43 | `statfs` | |
| 44 | `fstatfs` | |
| 45 | `truncate` | |
| 46 | `ftruncate` | |
| 47 | `fallocate` | |
| 48 | `faccessat` | |
| 49 | `chdir` | |
| 50 | `fchdir` | |
| 52 | `fchmod` | |
| 53 | `fchmodat` | |
| 54 | `fchownat` | |
| 55 | `fchown` | |
| 56 | `openat` | Resolves guest root, `/proc`, and `/dev` |
| 57 | `close` | |
| 59 | `pipe2` | In-process ring-buffer pipes (`core/pipe.c`) |
| 61 | `getdents64` | Handles host directories and synthesized `/proc` directories |
| 62 | `lseek` | |
| 63 | `read` | |
| 64 | `write` | |
| 65 | `readv` | |
| 66 | `writev` | |
| 67 | `pread64` | |
| 68 | `pwrite64` | |
| 71 | `sendfile` | |
| 72 | `pselect6` | |
| 73 | `ppoll` | |
| 78 | `readlinkat` | Supports `/proc/<pid>/{exe,cwd,root,fd/*}` |
| 79 | `newfstatat` | Translates host `stat` to Linux AArch64 `struct stat` |
| 80 | `fstat` | |
| 81 | `sync` | |
| 82 | `fsync` | |
| 83 | `fdatasync` | Handled by `sys_fsync` |
| 88 | `utimensat` | |
| 166 | `umask` | |
| 223 | `fadvise64` | |
| 276 | `renameat2` | |
| 279 | `memfd_create` | Backed by unlinked temporary file for cross-platform Darwin support |
| 285 | `copy_file_range` | |
| 291 | `statx` | |
| 439 | `faccessat2` | |

## Virtual Memory (`core/sys_mm.c`)

| NR | Name | Notes |
| ---: | --- | --- |
| 214 | `brk` | |
| 215 | `munmap` | Invalidates translated blocks on unmapped pages |
| 216 | `mremap` | |
| 222 | `mmap` | Supports 4 KiB guest mapping granularity on 16 KiB hosts |
| 226 | `mprotect` | Never grants host `PROT_EXEC`; tracks guest `PROT_EXEC` and codewatch |
| 227 | `msync` | |
| 228 | `mlock` | No-op returning 0 |
| 229 | `munlock` | Handled by `sys_mlock` |
| 230 | `mlockall` | Handled by `sys_mlock` |
| 231 | `munlockall` | Handled by `sys_mlock` |
| 232 | `mincore` | |
| 233 | `madvise` | |

## Processes and Exec (`core/sys_proc.c`)

| NR | Name | Notes |
| ---: | --- | --- |
| 95 | `waitid` | |
| 129 | `kill` | Delivers signals within Pinguin's in-process process table |
| 154 | `setpgid` | |
| 155 | `getpgid` | |
| 156 | `getsid` | |
| 157 | `setsid` | |
| 221 | `execve` | Loads AArch64 ELF and shebang (`#!`) scripts |
| 260 | `wait4` | |
| 281 | `execveat` | |

## Threads and Futex (`core/sys_thread.c`)

| NR | Name | Notes |
| ---: | --- | --- |
| 98 | `futex` | `WAIT`, `WAKE`, `WAIT_BITSET`, `WAKE_BITSET`, `REQUEUE`, `CMP_REQUEUE` |
| 130 | `tkill` | |
| 131 | `tgkill` | |
| 220 | `clone` | Supports both thread creation (`CLONE_THREAD`) and `fork`/`vfork` |
| 435 | `clone3` | |

## Signals (`core/sys_signal.c`)

| NR | Name | Notes |
| ---: | --- | --- |
| 132 | `sigaltstack` | |
| 133 | `rt_sigsuspend` | |
| 134 | `rt_sigaction` | |
| 135 | `rt_sigprocmask` | |
| 136 | `rt_sigpending` | |
| 137 | `rt_sigtimedwait` | |
| 139 | `rt_sigreturn` | Restores `md_ctx` from guest signal frame |

## Networking and Sockets (`core/sys_net.c`)

| NR | Name | Notes |
| ---: | --- | --- |
| 198 | `socket` | `AF_UNIX`, `AF_INET`, `AF_INET6`; emulates `SOCK_SEQPACKET` over datagrams on Darwin |
| 199 | `socketpair` | |
| 200 | `bind` | Keeps guest `AF_UNIX` paths isolated inside the layer |
| 201 | `listen` | |
| 202 | `accept` | |
| 203 | `connect` | |
| 204 | `getsockname` | |
| 205 | `getpeername` | |
| 206 | `sendto` | |
| 207 | `recvfrom` | |
| 208 | `setsockopt` | Translates Linux socket options to host values |
| 209 | `getsockopt` | |
| 210 | `shutdown` | |
| 211 | `sendmsg` | Includes `SCM_RIGHTS` fd passing across in-process sockets |
| 212 | `recvmsg` | Includes `SCM_RIGHTS` fd receiving with preserved access mode |
| 242 | `accept4` | |
| 243 | `recvmmsg` | |
| 269 | `sendmmsg` | |

## Polling, Epoll, Eventfd, and Inotify (`core/sys_poll.c`)

| NR | Name | Notes |
| ---: | --- | --- |
| 19 | `eventfd2` | |
| 20 | `epoll_create1` | Emulated over host `poll` across mixed host and virtual fds |
| 21 | `epoll_ctl` | |
| 22 | `epoll_pwait` | |
| 26 | `inotify_init1` | Minimal stub for software that opens an inotify fd without requiring events |
| 27 | `inotify_add_watch` | Stub |
| 28 | `inotify_rm_watch` | Stub |
| 436 | `close_range` | |
| 441 | `epoll_pwait2` | |

## SysV IPC (`core/sys_ipc.c`)

| NR | Name | Notes |
| ---: | --- | --- |
| 190 | `semget` | In-process SysV semaphore set |
| 191 | `semctl` | |
| 192 | `semtimedop` | |
| 193 | `semop` | |
| 194 | `shmget` | In-process SysV shared memory (including `IPC_RMID` deferred removal) |
| 195 | `shmctl` | |
| 196 | `shmat` | |
| 197 | `shmdt` | |

## POSIX Timers, Interval Timers, and Timerfd (`core/sys_timer.c`, `core/sys_timerfd.c`)

| NR | Name | Source |
| ---: | --- | --- |
| 85 | `timerfd_create` | `sys_timerfd.c` |
| 86 | `timerfd_settime` | `sys_timerfd.c` |
| 87 | `timerfd_gettime` | `sys_timerfd.c` |
| 102 | `getitimer` | `sys_timer.c` |
| 103 | `setitimer` | `sys_timer.c` |
| 107 | `timer_create` | `sys_timer.c` |
| 108 | `timer_gettime` | `sys_timer.c` |
| 109 | `timer_getoverrun` | `sys_timer.c` |
| 110 | `timer_settime` | `sys_timer.c` |
| 111 | `timer_delete` | `sys_timer.c` |
| 264 | `name_to_handle_at` | `sys_timerfd.c` (returns `-EOPNOTSUPP`) |

## Miscellaneous, Identity, Time, and Scheduling (`core/sys_misc.c`)

| NR | Name | Notes |
| ---: | --- | --- |
| 93 | `exit` | Terminates current guest thread |
| 94 | `exit_group` | Terminates guest process |
| 96 | `set_tid_address` | |
| 99 | `set_robust_list` | Stores head/length per thread |
| 100 | `get_robust_list` | Returns stored head/length |
| 101 | `nanosleep` | |
| 113 | `clock_gettime` | |
| 114 | `clock_getres` | |
| 115 | `clock_nanosleep` | |
| 119 | `sched_setscheduler` | |
| 120 | `sched_getscheduler` | |
| 121 | `sched_getparam` | |
| 122 | `sched_setaffinity` | |
| 123 | `sched_getaffinity` | |
| 124 | `sched_yield` | |
| 140 | `setpriority` | |
| 141 | `getpriority` | |
| 143-147, 149, 151-152, 159 | `setregid`, `setgid`, `setreuid`, `setuid`, `setresuid`, `setresgid`, `setfsuid`, `setfsgid`, `setgroups` | Accepted no-ops (guest runs as uid/gid 1000) |
| 148, 150 | `getresuid`, `getresgid` | Returns `1000 / 1000 / 1000` |
| 153 | `times` | |
| 158 | `getgroups` | |
| 160 | `uname` | Reports `Linux 6.6.0-pinguin aarch64` |
| 163 | `getrlimit` | |
| 164 | `setrlimit` | |
| 165 | `getrusage` | |
| 167 | `prctl` | |
| 168 | `getcpu` | |
| 169 | `gettimeofday` | |
| 172 | `getpid` | |
| 173 | `getppid` | |
| 174-177 | `getuid`, `geteuid`, `getgid`, `getegid` | Returns `1000` |
| 178 | `gettid` | |
| 179 | `sysinfo` | |
| 261 | `prlimit64` | |
| 278 | `getrandom` | Backed by host `/dev/urandom` |
| 283 | `membarrier` | |
| 293 | `rseq` | Returns `-ENOSYS` |

## Synthesized `/proc` and `/dev` Entries (`core/vfs.c`)

- **Devices:** `/dev/null`, `/dev/zero`, `/dev/urandom`, `/dev/random`, `/dev/tty`, `/dev/stdin`, `/dev/stdout`, `/dev/stderr`, `/dev/fd/<n>`.
- **Process nodes:** `/proc/self`, `/proc/thread-self`, `/proc/<pid>/{exe,cwd,root,fd,fd/<n>,task,maps,stat,status,cmdline,environ,limits,mountinfo}`.
- **System nodes:** `/proc/cpuinfo`, `/proc/meminfo`, `/proc/uptime`, `/proc/loadavg`, `/proc/mounts`, `/proc/filesystems`, `/proc/sys/kernel/osrelease`, `/proc/sys/kernel/pid_max`, `/proc/sys/vm/overcommit_memory`.
