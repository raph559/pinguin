---
name: Syscall or /proc request
about: A Linux AArch64 syscall, ioctl or /proc entry that Pinguin doesn't implement
title: "[syscall] "
labels: ["enhancement"]
assignees: ""
---

## What's missing

- Syscall number and name, or `/proc` path: (e.g. `293 rseq`)
- Program that needs it:
- The failure, such as an `ENOSYS` or the `unimplemented syscall` line from the log:

```text

```

## Linux behavior to match

Flags and edge cases the program depends on, and anything on Darwin that gets in the way.
