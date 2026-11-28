---
name: Bug report
about: Report a crash, translation bug, or syscall mismatch in Pinguin
title: "[bug] "
labels: ["bug"]
assignees: ""
---

## Summary

Describe the guest binary or behavior that failed and what you expected to happen.

## Environment

- **Host:** (e.g. iPhone 16 Pro on iOS 27.2.1, or Ubuntu 24.04 x86_64 via `mdlinux` + `qemu-user`)
- **Host page size:** (16 KiB on iOS, or `MD_NATIVE_PAGE_SIZE` value on Linux)
- **Guest binary / rootfs:** (e.g. Ubuntu ARM64 `bash`, custom static-PIE ELF)
- **Commit SHA:**

## Reproduction steps

1.
2.
3.

## Logs

Attach output with `MD_NATIVE_TRACE=1` or `MD_NATIVE_LOG_EXITS=1` (and any faulting library/offset lines):

```text

```
