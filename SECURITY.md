# Security

Pinguin is not a sandbox. Guest Linux code runs inside the host app's process, from JIT memory, so a malicious guest binary can read or corrupt the app's memory, call any registered hostcall, and do anything the app's own iOS sandbox allows. The security boundary is the iOS app sandbox, not the line between guest and host code. Don't count on Pinguin to keep a Linux binary you don't trust away from the app that embeds it.

## Supported versions

Only the latest release, 1.0.0, is supported. Fixes go to `main`.

## Reporting a vulnerability

Report it privately through GitHub's private vulnerability reporting on `raph559/pinguin` (Security tab, then Report a vulnerability), not in a public issue.

Bugs in the interfaces Pinguin exposes to the host are in scope, for example:

- a path that gets out of the configured guest root in `core/vfs.c`, when the embedding app relies on the root to confine the guest
- memory corruption in `gl/host_gl.c` or `core/hostcall.c`

Say what goes wrong, how to reproduce it (a small guest test case or an `pinguin-linux` command is best) and which host platform you saw it on.
