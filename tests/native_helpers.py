"""Runs guest programs through pinguin-linux for the native layer's integration tests: under qemu-user on the PC,
directly on an AArch64 host."""

import functools
import os
from pathlib import Path
import platform
import shutil
import subprocess
import tempfile

NATIVE = Path(__file__).resolve().parents[1]
BUILD = NATIVE / "build/linux"
ROOT = Path(os.environ.get("PINGUIN_ROOT", Path.home() / ".cache/pinguin/root"))
SYSROOT = Path(os.environ.get("PINGUIN_SYSROOT", Path.home() / ".cache/pinguin/sysroot"))
# An empty PINGUIN_QEMU runs the host's AArch64 programs directly, as an AArch64 host does by default.
QEMU = os.environ.get("PINGUIN_QEMU",
                      "" if platform.machine() == "aarch64" else str(SYSROOT / "usr/bin/qemu-aarch64-static"))


def host_command(libs=None):
    """The start of a command line running one of the host's AArch64 programs. `libs`, a root such as the guest's,
    gives the program its loader and libraries, for host libraries that need their whole distribution (Mesa): qemu's
    -L, or that root's own loader on an AArch64 host. Without it, the sysroot's under qemu, the host's own otherwise."""
    if QEMU:
        return [QEMU, "-L", str(libs or SYSROOT / "usr/aarch64-linux-gnu")]
    if libs is None:
        return []
    lib = Path(libs) / "usr/lib/aarch64-linux-gnu"
    return [str(lib / "ld-linux-aarch64.so.1"), "--library-path", str(lib)]


def build():
    subprocess.run(["make", "-s", "-C", str(NATIVE), "all"], check=True)


# Before a release (tests/matrix.py --release): the long repeats of tests whose bug the phone cannot have run in full.
RELEASE = bool(os.environ.get("PINGUIN_TESTS_RELEASE"))


@functools.cache
def rfb_library():
    """The app's RFB client (ios/Engine/RFB.c) built for this machine, in a folder of this process's: suites that run
    side by side (tests/matrix.py) would otherwise write the same file while another loads it."""
    library = Path(tempfile.mkdtemp(prefix="pinguin-rfb-")) / "librfb-host.so"
    subprocess.run(["cc", "-O2", "-shared", "-fPIC", "-pthread", str(NATIVE / "ios/Engine/RFB.c"), "-o", str(library)],
                   check=True)
    return library


def run_guest(argv, root=ROOT, env=(), stdin=b"", timeout=120, cwd=None, host_env=None, options=()):
    """Returns the CompletedProcess of `argv` run inside the guest root."""
    command = [*host_command(), str(BUILD / "pinguin-linux"), "--root", str(root), *options]
    for item in env:
        command += ["--env", item]
    if cwd:
        command += ["--cwd", cwd]
    command += ["--", *argv]
    full_env = {**os.environ, **(host_env or {})}
    return subprocess.run(command, input=stdin, capture_output=True, timeout=timeout, env=full_env)


def bash(script, **kwargs):
    return run_guest(["/usr/bin/bash", "-c", script], **kwargs)


class TempRoot:
    """A small guest root holding copies of selected files from the full root."""

    def __init__(self):
        self.path = Path(tempfile.mkdtemp(prefix="pinguin-root-"))

    def copy_from_root(self, guest_path):
        source = ROOT / guest_path.lstrip("/")
        target = self.path / guest_path.lstrip("/")
        target.parent.mkdir(parents=True, exist_ok=True)
        if source.is_symlink():
            target.symlink_to(os.readlink(source))
        elif source.is_dir():
            shutil.copytree(source, target, symlinks=True, dirs_exist_ok=True)
        else:
            shutil.copy2(source, target)
        return target

    def cleanup(self):
        shutil.rmtree(self.path, ignore_errors=True)
