# Security Policy

## Scope and threat model

Pinguin is a userspace compatibility layer, not a security sandbox.

Guest Linux code runs directly inside the host process address space using executable JIT memory. A malicious guest binary can read or corrupt host process memory, invoke registered hostcalls, or exploit the underlying OS within the host app's sandbox permissions. Do not run untrusted Linux binaries under Pinguin expecting process isolation from the embedding application.

Because Pinguin is built for iOS sideloading with JIT attached, its security boundary is the iOS app sandbox itself, not the boundary between guest and host code.

## Supported versions

Security fixes go to the `main` branch. Only the latest release (1.0.0) is supported.

## Reporting a vulnerability

If you find a security issue in Pinguin's host-facing interfaces (for example, path traversal outside the configured guest root in `core/vfs.c` when an embedder relies on root confinement, or memory corruption in `gl/host_gl.c` / `core/hostcall.c`), please report it privately rather than opening a public issue:

- Use GitHub's private vulnerability reporting feature on `raph559/pinguin` (Security tab -> Report a vulnerability), or
- Contact the repository maintainer directly via GitHub.

Include a clear description of the issue, reproduction steps (ideally a small guest test case or `mdlinux` invocation), and any affected host platform details.
