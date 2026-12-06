---
name: Bug report
about: A crash, a translation bug or a syscall that doesn't behave as on Linux
title: "[bug] "
labels: ["bug"]
assignees: ""
---

## What happened

Which guest program failed, what it did, and what you expected instead.

## Environment

- Host: (e.g. iPhone 16 Pro on iOS 27.2.1, or Ubuntu 24.04 x86_64 running `pinguin-linux` under `qemu-user`)
- Page size: (16 KiB on iOS, or the `PINGUIN_NATIVE_PAGE_SIZE` value on Linux)
- Guest program and root: (e.g. Ubuntu ARM64 `bash`, a custom static-PIE ELF)
- Commit SHA:

## Steps to reproduce

1.

## Logs

Run with `PINGUIN_NATIVE_TRACE=1` or `PINGUIN_NATIVE_LOG_EXITS=1` and paste the output, with any lines that name the faulting library and offset:

```text

```
