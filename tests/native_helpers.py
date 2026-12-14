"""Runs guest programs through pinguin-linux under qemu-user for the native layer's integration tests."""

import functools
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

NATIVE = Path(__file__).resolve().parents[1]
BUILD = NATIVE / "build/linux"
ROOT = Path(os.environ.get("PINGUIN_ROOT", Path.home() / ".cache/pinguin/root"))
SYSROOT = Path(os.environ.get("PINGUIN_SYSROOT", Path.home() / ".cache/pinguin/sysroot"))
QEMU = os.environ.get("PINGUIN_QEMU", str(SYSROOT / "usr/bin/qemu-aarch64-static"))


def build():
    subprocess.run(["make", "-s", "-C", str(NATIVE), "all"], check=True)


# Long tests that guard no bug of their own the others miss (more rounds of what a shorter test checks): run before a
# release (tests/matrix.py --release), skipped otherwise.
release_only = unittest.skipUnless(os.environ.get("PINGUIN_TESTS_RELEASE"), "kept for releases: tests/matrix.py --release")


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
    command = [QEMU, "-L", str(SYSROOT / "usr/aarch64-linux-gnu"), str(BUILD / "pinguin-linux"), "--root", str(root),
               *options]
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
