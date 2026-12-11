"""x86 programs under FEX, in the phone's conditions: 16 KiB pages and the low 4 GiB aperture (the host keeps that
range empty, as iOS does). The programs are tests/x86 (freestanding, built by the Makefile); FEX and FEXServer come
from tools/fex/build-fex.sh's cache and are copied into the guest root. FEXServer runs as the app runs it, a process
of its own in the session."""
import os
import shutil
import threading
import time
import unittest
from pathlib import Path

from native_helpers import BUILD, ROOT, build
from test_native_x11 import pinguin_linux

FEX = Path(os.environ.get("PINGUIN_FEX", Path.home() / ".cache/pinguin/fex-pinguin-192"))
PHONE = {"PINGUIN_NATIVE_PAGE_SIZE": "16384", "PINGUIN_NATIVE_EMULATE_LOW4G": "1"}


def under_fex(command, until, timeout=240):
    """Runs `command` (a shell command line) beside FEXServer; returns the output once a line holds `until` (or one of
    them, given a tuple)."""
    until = until if isinstance(until, tuple) else (until,)
    session = pinguin_linux([["/tmp/pinguin-fex/FEXServer", "-f", "-p", "20"],
                             ["/bin/sh", "-c", "sleep 3; export LD_LIBRARY_PATH=/tmp/pinguin-fex/usr/lib; " + command]],
                            host_env={**os.environ, **PHONE})
    output = []
    reader = threading.Thread(target=lambda: output.extend(iter(session.stdout.readline, b"")), daemon=True)
    reader.start()
    deadline = time.monotonic() + timeout
    try:
        while time.monotonic() < deadline and not any(u in line for line in output for u in until):
            time.sleep(1)
    finally:
        session.terminate()
        session.wait(timeout=30)
        reader.join(timeout=5)
    return b"".join(output).decode(errors="replace")


@unittest.skipUnless((FEX / "FEX").exists(), "no FEX build in the cache (tools/fex/build-fex.sh)")
class X86Tests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build()
        target = ROOT / "tmp/pinguin-fex"
        shutil.rmtree(target, ignore_errors=True)
        shutil.copytree(FEX, target, symlinks=True)
        for program in (BUILD / "x86").iterdir():
            shutil.copy(program, target / program.name)

    def test_a_32_bit_program_sees_no_address_above_4_gib(self):
        # Its own maps, its smaps and its launch shell's maps (a 64-bit process): Tomb Raider read a line above 4 GiB
        # into a bitset of the pages of 4 GiB and aborted.
        said = under_fex("/tmp/pinguin-fex/FEX /tmp/pinguin-fex/addresses32; true", b"x86_32: ")
        self.assertIn("x86_32: ok", said, said[-3000:])

    def test_a_32_bit_program_maps_a_large_file_shared(self):
        # Chromium maps icudtl.dat as base::MemoryMappedFile does: open, fstat64 for the size, then a read-only shared
        # mmap of all of it. Tomb Raider's CEF could not, in "Tomb Raider/bin", and aborted. Each word holds its offset.
        folder = ROOT / "tmp/pinguin-fex/Tomb Raider/bin"
        folder.mkdir(parents=True, exist_ok=True)
        size = 10457856
        (folder / "icudtl.dat").write_bytes(b"".join(o.to_bytes(4, "little") for o in range(0, size, 4)))
        said = under_fex("/tmp/pinguin-fex/FEX /tmp/pinguin-fex/filemap32 '/tmp/pinguin-fex/Tomb Raider/bin/icudtl.dat';"
                         " true", (b"filemap32: ok", b"filemap32: done", b"filemap32: no"))
        self.assertIn("filemap32: ok", said, said[-3000:])


if __name__ == "__main__":
    unittest.main()
