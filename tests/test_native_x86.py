"""x86 programs under FEX, in the phone's conditions: 16 KiB pages and the low 4 GiB aperture (the host keeps that
range empty, as iOS does). The Makefile builds the freestanding tests/x86 probes. The NSS probe links to the
cached runtime's libc. FEX and FEXServer come from tools/fex/build-fex.sh's cache and are copied into the guest
root. FEXServer runs as the app runs it, a process of its own in the session."""
import gzip
import os
import re
import shutil
import subprocess
import tarfile
import tempfile
import threading
import time
import unittest
from pathlib import Path

from native_helpers import BUILD, NATIVE, RELEASE, ROOT, SYSROOT, build
from test_native_x11 import pinguin_linux

FEX = Path(os.environ.get("PINGUIN_FEX", Path.home() / ".cache/pinguin/fex-pinguin-192"))
PHONE = {"PINGUIN_NATIVE_PAGE_SIZE": "16384", "PINGUIN_NATIVE_EMULATE_LOW4G": "1"}
CACHE = Path.home() / ".cache/pinguin"
STEAMRT = CACHE / "downloads/slr4/assembled/usr/lib/i386-linux-gnu"
SCOUT = CACHE / "steamroot/home/deck/.local/share/Steam/ubuntu12_32/steam-runtime.tar.xz"
# Tomb Raider's FMOD Ex (libfmodex.so, i386), which the repository cannot hold: the FMOD test runs when this names it.
FMODEX = Path(os.environ.get("PINGUIN_FMODEX", "/nonexistent"))
# Tomb Raider's install without its share/data archives (its folder holding TombRaider.sh), for the launcher test.
TOMBRAIDER = Path(os.environ.get("PINGUIN_TOMBRAIDER", "/nonexistent"))


def root32(names):
    """FEX's i386 root in the test root (FEX_ROOTFS=/tmp/pinguin-fex/root32) with these libraries of the Steam runtime."""
    libs = ROOT / "tmp/pinguin-fex/root32/lib/i386-linux-gnu"
    libs.mkdir(parents=True, exist_ok=True)
    for name in ("ld-linux.so.2", "libc.so.6", *names):
        shutil.copy(STEAMRT / name, libs / name)
    loader = libs.parent / "ld-linux.so.2"
    if not loader.is_symlink():
        loader.symlink_to("i386-linux-gnu/ld-linux.so.2")


def x87_libraries(target):
    """selftest/x87lib32.c built as libx87double32.so (no 80-bit value moved: computes in double), libx87exact32.so (one
    80-bit load) and libx87sparse32.so (x87 under 5% of it), as Tomb Raider's FMOD Ex is: not position-independent (the
    loader writes into their text) and not executable, as Steam leaves the libraries a game bundles."""
    linker = os.environ.get("PINGUIN_LD", SYSROOT / "usr/lib/llvm-18/bin/ld.lld")
    for name, defines in (("libx87double32.so", []), ("libx87exact32.so", ["-DEIGHTY_BITS"]),
                          ("libx87sparse32.so", ["-DSPARSE_X87"])):
        subprocess.run(["clang", "--target=i386-linux-gnu", f"--ld-path={linker}", "-nostdlib", "-shared", "-fno-pic",
                        "-Wl,-z,notext", "-O1", "-Wall", "-Wextra", "-Werror", *defines, "-o", target / name,
                        NATIVE / "selftest/x87lib32.c"], check=True)
        (target / name).chmod(0o644)


def build32(source, output, libraries=("libc.so.6",)):
    """Builds an i386 program of selftest/ against the Steam runtime's libraries, without i386 headers."""
    linker = os.environ.get("PINGUIN_LD", SYSROOT / "usr/lib/llvm-18/bin/ld.lld")
    subprocess.run(["clang", "--target=i386-linux-gnu", f"--ld-path={linker}", "-nostdlib", "-no-pie", "-fno-pic", "-O1",
                    "-Wall", "-Wextra", "-Werror", "-Wl,--dynamic-linker=/lib/ld-linux.so.2", "-o", output,
                    NATIVE / "selftest" / source, *(STEAMRT / name for name in libraries)], check=True)


def under_fex(command, until, timeout=240, env=(), host_env=None):
    """Runs `command` (a shell command line) beside FEXServer; returns the output once a line holds `until` (or one of
    them, given a tuple)."""
    until = until if isinstance(until, tuple) else (until,)
    session = pinguin_linux([["/tmp/pinguin-fex/FEXServer", "-f", "-p", "20"],
                             ["/bin/sh", "-c", "sleep 3; export LD_LIBRARY_PATH=/tmp/pinguin-fex/usr/lib; " + command]],
                            env=env, host_env={**os.environ, **PHONE, **(host_env or {})})
    output = []
    reader = threading.Thread(target=lambda: output.extend(iter(session.stdout.readline, b"")), daemon=True)
    reader.start()
    deadline = time.monotonic() + timeout
    try:
        while session.poll() is None and time.monotonic() < deadline and not any(u in line for line in output for u in until):
            time.sleep(1)
    finally:
        session.terminate()
        session.wait(timeout=30)
        reader.join(timeout=5)
        session.stdout.close()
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

    def test_a_forked_renderer_reads_its_parents_reply(self):
        said = under_fex("/tmp/pinguin-fex/FEX /tmp/pinguin-fex/forkreply32; echo forkreply32-exit=$?",
                         b"forkreply32-exit=", timeout=60)
        self.assertIn("forkreply32: ok", said, said[-3000:])
        self.assertIn("forkreply32-exit=0", said, said[-3000:])

    def test_renderer_epoll_thread_releases_its_parent(self):
        said = under_fex("/tmp/pinguin-fex/FEX /tmp/pinguin-fex/reply32; echo reply32-exit=$?",
                         b"reply32-exit=", timeout=60, env=["FEX_MAXINST=100", "FEX_DISABLEL2CACHE=1"],
                         host_env={"PINGUIN_NATIVE_FEX_JIT": "native", "PINGUIN_NATIVE_FEX_JIT_MB": "272"})
        self.assertIn("reply turn, parked threads 1", said, said[-3000:])
        self.assertIn("reply32: ok", said, said[-3000:])
        self.assertIn("reply32-exit=0", said, said[-3000:])

    def test_sibling_fork_with_native_fex_code_pages(self):
        # A misaligned end of the code pool made the simulated 16 KiB snapshot
        # read past the mapping, even at the very first fork.
        said = under_fex("/tmp/pinguin-fex/FEX /tmp/pinguin-fex/forkreply32; echo native-exit=$?",
                         b"native-exit=", timeout=60, env=["FEX_MAXINST=100", "FEX_DISABLEL2CACHE=1"],
                         host_env={"PINGUIN_NATIVE_FEX_JIT": "native", "PINGUIN_NATIVE_FEX_JIT_MB": "272"})
        self.assertIn("before replying", said, said[-3000:])
        self.assertIn("forkreply32: ok", said, said[-3000:])
        self.assertIn("native-exit=0", said, said[-3000:])

    def test_i386_launcher_maps_and_unmaps_during_a_reply_turn(self):
        # FEX places the new 32-bit mapping below 4 GiB with MAP_FIXED_NOREPLACE probes: none may land on the region
        # the child still holds there, which is free again once the child is gone. Native FEX code, as on the phone.
        said = under_fex("/tmp/pinguin-fex/FEX /tmp/pinguin-fex/turnmm32; echo turnmm-exit=$?",
                         b"turnmm-exit=", timeout=60,
                         host_env={"PINGUIN_NATIVE_FEX_JIT": "native", "PINGUIN_NATIVE_FEX_JIT_MB": "272"})
        self.assertIn("turnmm32: ok", said, said[-3000:])
        self.assertIn("turnmm-exit=0", said, said[-3000:])
        self.assertNotIn("waits for child before", said, said[-3000:])

    def test_i386_unaligned_atomics_are_repaired(self):
        # Locked operations across a 16-byte boundary, a cache line and a page, which arm64 atomics refuse with an
        # alignment fault: FEX must repair each one, on the main thread, a second thread and a fork child that runs
        # after its parent's reply, with its code run natively as on the phone and translated by the layer.
        for jit in ("native", "translated"):
            host_env = {"PINGUIN_NATIVE_FEX_JIT": "native", "PINGUIN_NATIVE_FEX_JIT_MB": "272"} if jit == "native" else {}
            said = under_fex("/tmp/pinguin-fex/FEX /tmp/pinguin-fex/unaligned32; echo unaligned-exit=$?",
                             b"unaligned-exit=", timeout=90, host_env=host_env)
            with self.subTest(jit=jit):
                self.assertIn("unaligned32: fork ok", said, said[-3000:])
                self.assertIn("unaligned-exit=0", said, said[-3000:])
                self.assertNotIn("not repaired", said, said[-3000:])

    def test_signal_frames_stay_on_the_alternate_stack(self):
        # A crash handler faulting on every delivery: FEX must stop at the bottom of the alternate stack and end the
        # process with SIGSEGV, as Linux x86 does, not write on below it (Human Fall Flat's Mono handler overwrote the
        # app's memory so). Native FEX code as on the phone, where the frames reached the host's memory.
        said = under_fex("/tmp/pinguin-fex/FEX /tmp/pinguin-fex/altstack64; echo altstack-exit=$?",
                         b"altstack-exit=", timeout=60,
                         host_env={"PINGUIN_NATIVE_FEX_JIT": "native", "PINGUIN_NATIVE_FEX_JIT_MB": "272"})
        self.assertIn("altstack64: ok", said, said[-3000:])
        self.assertIn("does not fit on the guest's alternate signal stack", said, said[-3000:])
        self.assertIn("altstack-exit=0", said, said[-3000:])

    def test_a_32_bit_program_plays_through_alsa(self):
        # A 32-bit alsa-lib asks the card with its own layouts (the kernel's pcm_compat.c), which FEX passes on as they
        # are: Garry's Mod had no sound once SYNC_PTR in its i386 size was refused.
        said = under_fex("/tmp/pinguin-fex/FEX /tmp/pinguin-fex/alsa32; echo alsa32-exit=$?", b"alsa32-exit=", timeout=60)
        self.assertIn("alsa32: ok", said, said[-3000:])
        self.assertIn("alsa32-exit=0", said, said[-3000:])

    def test_a_32_bit_alsa_writer_driven_by_poll_keeps_up(self):
        # As Tomb Raider's streams are set (48 kHz, period 1024, buffer 4096): a period written each time poll() says
        # the card has room for one, for 10 s. The card plays in real time and never runs dry: what the writer needs
        # from the card (POLLOUT when a period is free, the 32-bit positions) is there. The card's clock is what is
        # measured, against the monotonic clock, not the speed of the machine running the test.
        said = under_fex("/tmp/pinguin-fex/FEX /tmp/pinguin-fex/alsa32 play; echo alsa32-exit=$?", b"alsa32-exit=",
                         timeout=90)
        self.assertRegex(said, r"alsa32: played \d+ frames in \d+ ms \(\d+ in real time\), 0 times dry", said[-3000:])
        self.assertIn("alsa32-exit=0", said, said[-3000:])

    def test_a_32_bit_program_uses_the_controller(self):
        # A 32-bit SDL reads 16-byte input events (a 32-bit timeval) and uploads 44-byte force feedback effects, and FEX
        # passes its reads, writes and ioctls on as they are: Tomb Raider and Garry's Mod read the 24-byte events as
        # garbage and had no control at all. The host presses A and moves the left stick (PINGUIN_TEST_DEVICES).
        with tempfile.TemporaryDirectory(prefix="pinguin-evdev-") as tmp:
            said = under_fex("/tmp/pinguin-fex/FEX /tmp/pinguin-fex/evdev32; echo evdev-exit=$?", b"evdev-exit=",
                             timeout=120, host_env={"PINGUIN_TEST_DEVICES": str(Path(tmp) / "audio.raw")})
        self.assertNotIn("FAIL", said, said[-3000:])
        self.assertIn("evdev32: ok", said, said[-3000:])
        self.assertIn("evdev-exit=0", said, said[-3000:])
        self.assertRegex(said, r"\(\S+\) uploads force feedback: type 0x50, strong 40000 weak 20000, 200 ms", said[-3000:])
        self.assertIn("rumble strong 40000 weak 20000", said, said[-3000:])

    def test_an_x87_mixer_keeps_its_exact_result(self):
        # An audio mixer as FMOD Ex runs on 32-bit x86 (fld, fmul, fadd, fstp per sample, 80-bit precision): Tomb
        # Raider's mixer thread took a whole core. The checksum of its mix must not change whatever FEX does to compute
        # x87 faster; the share of a core it took is printed for comparison, not checked (this machine's speed).
        said = under_fex("/tmp/pinguin-fex/FEX /tmp/pinguin-fex/x87mix32; echo mix-exit=$?", b"mix-exit=", timeout=300,
                         host_env={"PINGUIN_NATIVE_FEX_JIT": "native", "PINGUIN_NATIVE_FEX_JIT_MB": "272"})
        line = next((l for l in said.splitlines() if l.startswith("x87mix32: ")), "")
        print("\n" + line)
        self.assertRegex(line, r"x87mix32: 32 voices, \d+ ms of audio in \d+ ms \(\d+% of a core\), sum 0x6a2ec056$",
                         said[-3000:])
        self.assertIn("mix-exit=0", said, said[-3000:])

    def test_x87_stores_round_as_softfloat_does(self):
        # fst and fstp to m32 and m64 of 250560 80-bit values in each rounding mode: both signs, zeros, denormals,
        # pseudo-denormals, unnormals, infinities, NaNs, the range edges and every mantissa pattern the rounding reads.
        # FEX rounds the common ones in its dispatcher. The stored bits must hash as SoftFloat-3e stores them (computed
        # on the host from FEX's copy), the status words as the softfloat-only build left them, and the flags set
        # before each store must survive it. Both with FEX's code run as it is and translated by the layer.
        for host_env in ({"PINGUIN_NATIVE_FEX_JIT": "native", "PINGUIN_NATIVE_FEX_JIT_MB": "272"}, {}):
            said = under_fex("/tmp/pinguin-fex/FEX /tmp/pinguin-fex/x87store32; echo store-exit=$?", b"store-exit=",
                             timeout=300, host_env=host_env)
            line = next((l for l in said.splitlines() if l.startswith("x87store32: ")), "")
            print("\n" + line)
            self.assertRegex(line, r"x87store32: 250560 values in \d+ ms, stored 0x0409e95f, status 0xca191c95, "
                                   r"flags kept 1002240 of 1002240$", said[-3000:])
            self.assertIn("store-exit=0", said, said[-3000:])

    def test_x87_arithmetic_rounds_as_softfloat_does(self):
        # fadd, fsub, fsubr, fmul and faddp of 51432 pairs under the twelve precision and rounding controls: every
        # exponent difference to 140 with the halfway and sticky cases of each, cancellations, carries, zeros, denormals,
        # unnormals, infinities, NaNs and both ends of the range. FEX computes the common ones in its dispatcher. The
        # 80-bit results must hash as SoftFloat-3e gives them (computed on the host from FEX's copy), the status words
        # as the softfloat-only build left them, and the flags must survive. FEX's code run as it is and translated.
        for host_env in ({"PINGUIN_NATIVE_FEX_JIT": "native", "PINGUIN_NATIVE_FEX_JIT_MB": "272"}, {}):
            said = under_fex("/tmp/pinguin-fex/FEX /tmp/pinguin-fex/x87arith32; echo arith-exit=$?", b"arith-exit=",
                             timeout=300, host_env=host_env)
            line = next((l for l in said.splitlines() if l.startswith("x87arith32: ")), "")
            print("\n" + line)
            self.assertRegex(line, r"x87arith32: 51432 pairs in \d+ ms, results 0x69f69f89, status 0x09fa0405, "
                                   r"flags kept 617184 of 617184$", said[-3000:])
            self.assertIn("arith-exit=0", said, said[-3000:])

    def test_x87_comparisons_match_softfloat(self):
        # fcom, fucom, fcomi, fucomi, ftst and fcompp of 39,204 special pairs and 6,000 neighbours: zeros, denormals,
        # pseudo-denormals, unnormals, equals, values one ulp apart, infinities and NaNs. A mixer compares each sample
        # before it clips it, and comparisons were most of what Tomb Raider's FMOD Ex still sent to softfloat. FEX
        # compares all but NaNs in its dispatcher; the condition codes, the invalid flags and the EFLAGS of fcomi must
        # hash as the softfloat-only build (b6f6aef25) left them. FEX's code run as it is and translated.
        for host_env in ({"PINGUIN_NATIVE_FEX_JIT": "native", "PINGUIN_NATIVE_FEX_JIT_MB": "272"}, {}):
            said = under_fex("/tmp/pinguin-fex/FEX /tmp/pinguin-fex/x87cmp32; echo cmp-exit=$?", b"cmp-exit=",
                             timeout=300, host_env=host_env)
            line = next((l for l in said.splitlines() if l.startswith("x87cmp32: ")), "")
            print("\n" + line)
            self.assertRegex(line, r"x87cmp32: 45204 pairs in \d+ ms, status 0x4ffe38f5, flags 0xf67f801d$",
                             said[-3000:])
            self.assertIn("cmp-exit=0", said, said[-3000:])

    def test_x87_integer_stores_match_softfloat(self):
        # fist and fistp to m16, fistp to m32 and fisttp to m16, under the four rounding controls, of integers and
        # half-integers near zero and the ends of the 16-bit range, mixer samples, tiny values, zeros, denormals,
        # unnormals, infinities and NaNs. A mixer stores each 16-bit sample with fistp. FEX converts the common ones in
        # its dispatcher; the integers and the invalid flags must hash as the softfloat-only build (b6f6aef25) gave
        # them. FEX's code run as it is and translated.
        for host_env in ({"PINGUIN_NATIVE_FEX_JIT": "native", "PINGUIN_NATIVE_FEX_JIT_MB": "272"}, {}):
            said = under_fex("/tmp/pinguin-fex/FEX /tmp/pinguin-fex/x87fist32; echo fist-exit=$?", b"fist-exit=",
                             timeout=300, host_env=host_env)
            line = next((l for l in said.splitlines() if l.startswith("x87fist32: ")), "")
            print("\n" + line)
            self.assertRegex(line, r"x87fist32: 44208 values in \d+ ms, stored 0x1e952f37, status 0xf6dd2c95$",
                             said[-3000:])
            self.assertIn("fist-exit=0", said, said[-3000:])

    def test_a_signal_in_x87_code_gets_the_registers_it_interrupted(self):
        # SIGALRM every millisecond while an x87 loop mixes audio: each handler checks the stack pointer and the three
        # registers the loop advances in its context. FEX runs most of that loop in its dispatcher's x87 code, where a
        # signal is delivered from the CPU state in memory; with nothing written there, every context was wrong. A
        # signal that lands while the registers are being written there can still find some old, as during the softfloat
        # call before: about one in a thousand, here under 1 in 100. Run as the phone runs FEX's code. (Translated by the
        # layer, about as many find old registers, with softfloat as well.)
        said = under_fex("/tmp/pinguin-fex/FEX /tmp/pinguin-fex/x87signal32; echo signal-exit=$?", b"signal-exit=",
                         timeout=300, host_env={"PINGUIN_NATIVE_FEX_JIT": "native", "PINGUIN_NATIVE_FEX_JIT_MB": "272"})
        lines = [l for l in said.splitlines() if l.startswith(("x87signal32: ", "first wrong: "))]
        print("\n" + "\n".join(lines))
        match = re.fullmatch(r"x87signal32: \d+ signals, (\d+) in the loop, (\d+) wrong, sum 0xf33c901a",
                             lines[0] if lines else "")
        self.assertTrue(match, said[-3000:])
        self.assertGreater(int(match[1]), 100, lines)
        self.assertLess(int(match[2]) * 100, int(match[1]), lines)
        self.assertIn("signal-exit=0", said, said[-3000:])

    def test_x87_and_sse_arithmetic_and_extended_precision(self):
        # Compare answers, never use wall-clock time as a pass criterion.
        said = under_fex("/tmp/pinguin-fex/FEX /tmp/pinguin-fex/x87math32; echo math-exit=$?",
                         b"math-exit=", timeout=60, env=["FEX_X87REDUCEDPRECISION=0"])
        self.assertIn("extended precision", said, said[-3000:])
        self.assertIn("x87math32: ok", said, said[-3000:])
        self.assertIn("math-exit=0", said, said[-3000:])

    def test_shared_surfaces_stay_live_across_a_renderer_reply(self):
        said = under_fex("/tmp/pinguin-fex/FEX /tmp/pinguin-fex/surface32; echo surface32-exit=$?",
                         b"surface32-exit=", timeout=90, env=["FEX_MAXINST=100", "FEX_DISABLEL2CACHE=1"],
                         host_env={"PINGUIN_NATIVE_FEX_JIT": "native", "PINGUIN_NATIVE_FEX_JIT_MB": "272",
                                   "PINGUIN_NATIVE_IPC_TRACE": "1"})
        self.assertIn("run for a reply", said, said[-3000:])
        self.assertIn("surface32: ok", said, said[-3000:])
        self.assertIn("surface32-exit=0", said, said[-3000:])
        for size in (930 * 640 * 4, 2360 * 1640 * 4):
            for prot in (1, 3):
                self.assertIn(f"bytes {size} prot {prot} mapped result 0", said, said[-3000:])

    def test_i386_sysv_images_share_live_pages_until_last_detach(self):
        said = under_fex("/tmp/pinguin-fex/FEX /tmp/pinguin-fex/sysv32; echo sysv32-exit=$?",
                         b"sysv32-exit=", timeout=60,
                         host_env={"PINGUIN_NATIVE_PAGE_SIZE": os.environ.get("PINGUIN_NATIVE_PAGE_SIZE", "4096"),
                                   "PINGUIN_NATIVE_FEX_JIT": "native", "PINGUIN_NATIVE_FEX_JIT_MB": "272"})
        self.assertIn("sysv32: ok", said, said[-3000:])
        self.assertIn("sysv32-exit=0", said, said[-3000:])

    @unittest.skipUnless((STEAMRT / "libc.so.6").is_file(), "no cached Steam runtime")
    def test_i386_threads_survive_fex_jit_guard_pages(self):
        # Each thread FEX starts gets a JIT buffer ending in a 16 KiB guard. On 4 KiB host pages such a buffer is only
        # 4 KiB-aligned, and the guard covered up to 12 KiB of the next mapping: about one session in two crashed on a
        # --- region (tools/fex/guard4k.patch). The layout is the session's, so each run has a session of its own. The
        # matrix's pc mode runs this at 4 KiB, its phone mode at 16 KiB, where the bug cannot happen: four sessions of
        # each kind before a release, one otherwise.
        root32(())
        build32("x86threadrounds32.c", ROOT / "tmp/pinguin-fex/x86threadrounds32")
        host_env = {"PINGUIN_NATIVE_PAGE_SIZE": os.environ.get("PINGUIN_NATIVE_PAGE_SIZE", "4096"),
                    "PINGUIN_NATIVE_FEX_JIT": "native", "PINGUIN_NATIVE_FEX_JIT_MB": "272"}
        for mode in ("nofork", "wait"):
            for run in range(4 if RELEASE else 1):
                said = under_fex(f"/tmp/pinguin-fex/FEX /tmp/pinguin-fex/x86threadrounds32 {mode}; echo rounds-exit=$?",
                                 b"rounds-exit=", timeout=90, env=["FEX_ROOTFS=/tmp/pinguin-fex/root32"], host_env=host_env)
                with self.subTest(mode=mode, run=run):
                    self.assertIn("x86threadrounds32: ok", said, said[-3000:])
                    self.assertIn("rounds-exit=0", said, said[-3000:])

    def test_a_32_bit_program_frees_a_large_block_in_one_call(self):
        # glibc frees a large block with one munmap of its mapping, and FEX's 32-bit allocator made that one host munmap
        # for each 4 KiB page: Tomb Raider spent 2.2 s of every 10 s in 475,000 of them. On the PC, freeing 256 pages
        # took 31 times as long as freeing one; with one call (FEX d1b630eb5), twice as long.
        said = under_fex("/tmp/pinguin-fex/FEX /tmp/pinguin-fex/munmap32; echo munmap-exit=$?", b"munmap-exit=", timeout=120)
        line = next((l for l in said.splitlines() if l.startswith("munmap32: 256 pages")), "")
        print("\n" + line)
        self.assertNotIn("FAIL", said, said[-3000:])
        self.assertIn("munmap32: ok", said, said[-3000:])
        times = re.search(r"(\d+) times as long", line)
        self.assertTrue(times, said[-3000:])
        self.assertLess(int(times[1]), 16, line)

    @unittest.skipUnless((STEAMRT / "libc.so.6").is_file() and FMODEX.is_file(), "no Steam runtime or no PINGUIN_FMODEX")
    def test_fmod_ex_mixes_as_in_tomb_raider(self):
        # Tomb Raider's FMOD Ex mixer (x87 code only) took a whole core on the phone, all of it in FEX's x87 helpers.
        # fmodmix32 mixes 48 voices, 32 of them in 3D, through reverb, low-pass and echo into a WAV file, with no sound
        # device. The mix's checksum must not change whatever FEX does to compute x87 faster; the share of a core it
        # took is printed for comparison, not checked (this machine's speed): 88% at 80 bits, 66% in double on the PC.
        root32(("libdl.so.2", "libpthread.so.0", "libm.so.6", "libstdc++.so.6", "libgcc_s.so.1", "librt.so.1"))
        target = ROOT / "tmp/pinguin-fex"
        # Not executable, as Steam leaves the libraries a game bundles: FEX found no file behind such code on build 320.
        shutil.copyfile(FMODEX, target / "libfmodex.so")
        (target / "libfmodex.so").chmod(0o644)
        build32("fmodmix32.c", target / "fmodmix32")
        # With FEX computing it in double (X87ReducedPrecisionLibraries: libfmodex.so moves no 80-bit value) and without.
        for rule in ("1", "0"):
            said = under_fex("/tmp/pinguin-fex/FEX /tmp/pinguin-fex/fmodmix32 /tmp/pinguin-fex/libfmodex.so "
                             "/tmp/fmodmix32.wav 4; echo fmod-exit=$?", b"fmod-exit=", timeout=900,
                             env=["FEX_ROOTFS=/tmp/pinguin-fex/root32", "FEX_SILENTLOG=0", "FEX_OUTPUTLOG=stderr",
                                  "FEX_X87REDUCEDPRECISIONLIBRARIES=" + rule],
                             host_env={"PINGUIN_NATIVE_FEX_JIT": "native", "PINGUIN_NATIVE_FEX_JIT_MB": "272"})
            line = next((l for l in said.splitlines() if " ms of audio in " in l), "")
            print("\n" + ("in double: " if rule == "1" else "at 80 bits: ") + line)
            # The mix ends in floats and 16-bit samples: its bits are the same either way.
            self.assertRegex(line, r"fmodmix32: 48 voices, 3989 ms of audio in \d+ ms \(\d+% of a core\), 962628 bytes "
                                   r"written, sum 0x6fdce804$", said[-3000:])
            self.assertIn("fmod-exit=0", said, said[-3000:])
            for effect in ("SFX Reverb", "Lowpass", "Echo"):
                self.assertRegex(said, r"fmodmix32: master effect \d: (FMOD )?" + effect, said[-3000:])
            if rule == "1":
                self.assertIn("x87: libfmodex.so computes in double", said, said[-3000:])
            else:
                self.assertNotIn("computes in double", said, said[-3000:])

    @unittest.skipUnless((STEAMRT / "libc.so.6").is_file(), "no cached Steam runtime")
    def test_a_library_without_80_bit_values_computes_in_double(self):
        # FEX computes the x87 of a 32-bit shared library in double when none of its instructions moves an 80-bit value
        # or the FPU state (X87ReducedPrecisionLibraries): Tomb Raider's FMOD Ex mixer took a whole core at 80 bits. The
        # same library built with one 80-bit load keeps 80 bits, as the program does. A value crossing in st(0) keeps 80
        # bits only from 80-bit code into 80-bit code; the rounding control holds in double too; the fild and fistp m64
        # pair compilers move 64-bit atomics with keeps all 64 bits. The libraries are built as Tomb Raider's FMOD Ex is,
        # not position-independent (the loader writes into their text) and not executable: FEX found no file behind
        # such code on build 320, and the rule never applied. Only where x87 is a real share of the code: the same
        # library padded with integer code, x87 then under 5% of it, keeps 80 bits (on build 321 the rule put some 110
        # system libraries in double and Tomb Raider's launcher no longer started). A file is read only once code of it
        # that uses x87 runs: the program's other libraries get no line.
        root32(())
        target = ROOT / "tmp/pinguin-fex"
        x87_libraries(target)
        build32("x87libs32.c", target / "x87libs32")
        env = ["FEX_ROOTFS=/tmp/pinguin-fex/root32", "FEX_SILENTLOG=0", "FEX_OUTPUTLOG=stderr"]
        host_env = {"PINGUIN_NATIVE_FEX_JIT": "native", "PINGUIN_NATIVE_FEX_JIT_MB": "272"}
        said = under_fex("/tmp/pinguin-fex/FEX /tmp/pinguin-fex/x87libs32 /tmp/pinguin-fex/libx87double32.so "
                         "/tmp/pinguin-fex/libx87exact32.so; echo libs-exit=$?", b"libs-exit=", timeout=300, env=env,
                         host_env=host_env)
        print("\n" + "\n".join(l for l in said.splitlines() if l.startswith(("x87libs32", "FAIL")) or "x87: " in l))
        self.assertNotIn("FAIL", said, said[-3000:])
        self.assertIn("x87libs32: ok", said, said[-3000:])
        self.assertIn("libs-exit=0", said, said[-3000:])
        self.assertRegex(said, r"x87: libx87double32\.so computes in double: x87 is [\d.]+% of its \d+ instructions",
                         said[-3000:])
        self.assertRegex(said, r"x87: libx87exact32\.so keeps 80 bits: its instruction at file offset 0x[0-9a-f]+ moves",
                         said[-3000:])
        # The program's libc and loader run no x87 code: never read.
        self.assertNotIn("x87: libc.so.6", said, said[-3000:])
        took = re.search(r"the loop took (\d+) ms in double, (\d+) ms at 80 bits", said)
        self.assertTrue(took, said[-3000:])
        self.assertLess(int(took[1]), int(took[2]), took[0])
        # The padded library passes the checks of the 80-bit one.
        said = under_fex("/tmp/pinguin-fex/FEX /tmp/pinguin-fex/x87libs32 /tmp/pinguin-fex/libx87double32.so "
                         "/tmp/pinguin-fex/libx87sparse32.so; echo libs-exit=$?", b"libs-exit=", timeout=300, env=env,
                         host_env=host_env)
        print("\n" + "\n".join(l for l in said.splitlines() if l.startswith(("x87libs32", "FAIL")) or "x87: " in l))
        self.assertNotIn("FAIL", said, said[-3000:])
        self.assertIn("libs-exit=0", said, said[-3000:])
        self.assertRegex(said, r"x87: libx87sparse32\.so keeps 80 bits: x87 is [\d.]+% of its \d+ instructions, under the "
                               r"5% the rule is for", said[-3000:])

    @unittest.skipUnless((STEAMRT / "libc.so.6").is_file(), "no cached Steam runtime")
    def test_a_long_pause_spin_waits_and_a_short_one_stays_fast(self):
        # A PAUSE was a yield, which Apple cores treat as nothing: Tomb Raider's main thread spent 95-99% of a core in
        # Feral's GL ring (pause; mov %edx,%eax; xchg %al,(%esi)) while its GL thread waited for the GPU. FEX's
        # SpinPause waits on the byte the loop reads next once a spin has gone on for 20 us, and sleeps on the host
        # once that byte has stayed the same for 200 us. Results must not change: the ring hands each job's value
        # over, a handoff between two threads stays as fast (its byte changes at every turn, so it never sleeps), and
        # a spin whose memory never changes, ended by the clock, still ends. Under qemu WFE returns at once, but the
        # sleep gives the core back there too: the ring's thread used all of its 2 ms waits and now uses well under.
        # FEX counts the spins it begins and their time for the host's report (JITMemory::Stats version 3).
        root32(())
        target = ROOT / "tmp/pinguin-fex"
        build32("spin32.c", target / "spin32")
        runs = {}
        for wait in ("1", "0"):
            said = under_fex("/tmp/pinguin-fex/FEX /tmp/pinguin-fex/spin32; echo spin-exit=$?", b"spin-exit=", timeout=300,
                             env=["FEX_ROOTFS=/tmp/pinguin-fex/root32", "FEX_SPINPAUSEWAIT=" + wait],
                             host_env={"PINGUIN_NATIVE_FEX_JIT": "native", "PINGUIN_NATIVE_FEX_JIT_MB": "272",
                                       "PINGUIN_NATIVE_PROFILE": "1", "PINGUIN_TEST_REPORT_SECONDS": "1"})
            print("\n" + ("waits: " if wait == "1" else "spins: ") +
                  " | ".join(l for l in said.splitlines() if l.startswith("spin32")))
            self.assertIn("spin32: ok", said, said[-3000:])
            self.assertIn("spin-exit=0", said, said[-3000:])
            self.assertRegex(said, r"spin32 ring: 40 waits of 2000 us: .*, 40 handed right", said[-3000:])
            self.assertRegex(said, r"spin32 ring entered past its pause: 40 waits of 2000 us: .*, 40 handed right",
                             said[-3000:])
            self.assertRegex(said, r"spin32 ring as Tomb Raider's binary has it: 40 waits of 2000 us: .*, 40 handed right",
                             said[-3000:])
            runs[wait] = said
        handoff = {w: int(re.search(r"round trips in \d+ us, (\d+) ns each", s)[1]) for w, s in runs.items()}
        # The handoff is a young spin, a yield as before: no slower (with room for the PC's timing noise).
        self.assertLessEqual(handoff["1"], handoff["0"] * 1.5 + 2000, handoff)
        timed = int(re.search(r"a 5 ms spin on the clock took (\d+) us", runs["1"])[1])
        self.assertLess(timed, 1000000, runs["1"][-3000:])
        # Tomb Raider's binary enters its ring past the PAUSE (jmp 2f; 1: pause; 2: mov; xchg; test; jne 1b): FEX
        # decodes the PAUSE as a block of its own, after which the jmp's target starts another, and the PAUSE found
        # nothing after it to watch. It stayed a yield on iPad build 355, where WinMain kept 93-97% of a core.
        for which in ("ring", "ring entered past its pause", "ring as Tomb Raider's binary has it"):
            wall, cpu = (int(v) for v in re.search(r"spin32 %s: .*wall (\d+) ms, this thread's CPU (\d+) ms" % which,
                                                   runs["1"]).groups())
            self.assertLess(cpu, wall * 0.6, (which, runs["1"][-3000:]))
        # On GitHub's arm64 runners spin32 can end within a second, before any periodic report: what an ended process
        # counted goes into the next report, and pinguin-linux makes a last one as it ends (it once failed at random).
        spins = re.findall(r"x86 PAUSE spins (\d+) a second, ([\d.]+) us each on average", runs["1"])
        print("spins counted:", spins)
        self.assertTrue(any(int(n) > 0 for n, _ in spins), runs["1"][-3000:])

    @unittest.skipUnless((STEAMRT / "libc.so.6").is_file(), "no cached Steam runtime")
    def test_handing_work_to_a_waiting_thread_is_timed(self):
        # Feral's OpenGL ring: Tomb Raider's main thread posts each command to a semaphore its dispatch thread may
        # sleep on (a FUTEX_WAKE), and for a call that returns something spins until that thread has run it, 46,000
        # posts a second on build 332. What each post costs, and how soon the woken thread runs again, are the main
        # thread's to wait. selftest/semwake32 posts every 200 us to a thread asleep in sem_wait for 11 s and times
        # both; the thread report (PINGUIN_NATIVE_PROFILE) times each woken futex wait from the wake to the thread's
        # return (core/futex.c), and gives the thread's nice and what the host made of it.
        root32(())
        target = ROOT / "tmp/pinguin-fex"
        build32("semwake32.c", target / "semwake32")
        said = under_fex("/tmp/pinguin-fex/FEX /tmp/pinguin-fex/semwake32; echo semwake-exit=$?", b"semwake-exit=",
                         timeout=300, env=["FEX_ROOTFS=/tmp/pinguin-fex/root32"], host_env={"PINGUIN_NATIVE_PROFILE": "1", "PINGUIN_TEST_REPORT_SECONDS": "3"})
        self.assertIn("semwake-exit=0", said, said[-3000:])
        m = re.search(r"semwake32: (\d+) posts in (\d+) us, sem_post (\d+) ns in all, the waiter running again after "
                      r"(\d+) ns in all, half within (\d+) us", said)
        self.assertTrue(m, said[-3000:])
        posts, post_ns, woken_ns, half = int(m[1]), int(m[3]), int(m[4]), int(m[5])
        reported = re.findall(r"semwaiter \((\d+)\) spent the most in .*; nice (-?\d+) \(([^)]*)\); woken (\d+) x, "
                              r"running again (\d+) us after on average, (\d+)% within 50 us, at most ([\d.]+) ms", said)
        print(f"\nsemwake32: {posts} posts, sem_post {post_ns // posts} ns each, the waiter running again after "
              f"{woken_ns // posts // 1000} us on average (half within {half} us); thread report: {reported}")
        self.assertGreater(posts, 1000)
        self.assertTrue(reported, said[-3000:])
        nice, woken, average = int(reported[-1][1]), int(reported[-1][3]), int(reported[-1][4])
        self.assertEqual(nice, 0)
        self.assertGreater(woken, 1000)
        # The host's time from the wake to the return is part of what the program measures from before its post.
        self.assertLessEqual(average, woken_ns // posts // 1000 + 50)

    @unittest.skipUnless((STEAMRT / "libc.so.6").is_file(), "no cached Steam runtime")
    def test_a_forked_child_reads_its_descriptors_while_fex_reads_its_libraries(self):
        # Chromium's zygote hands a new renderer its channel over a socket right after the fork. On build 321 Tomb
        # Raider's zygote killed the renderer at once ("FileDescriptorSet destroyed with unconsumed descriptors: 0/1")
        # while FEX read each library's file to classify it for the x87 rule, inside the process. Here the child
        # receives three sockets as the parent and the child each run a library's first x87 code: each still reads
        # what the parent wrote, before and after.
        root32(())
        target = ROOT / "tmp/pinguin-fex"
        x87_libraries(target)
        build32("forkfd32.c", target / "forkfd32")
        said = under_fex("/tmp/pinguin-fex/FEX /tmp/pinguin-fex/forkfd32 /tmp/pinguin-fex/libx87double32.so "
                         "/tmp/pinguin-fex/libx87exact32.so; echo forkfd-exit=$?", b"forkfd-exit=", timeout=300,
                         env=["FEX_ROOTFS=/tmp/pinguin-fex/root32", "FEX_SILENTLOG=0", "FEX_OUTPUTLOG=stderr"],
                         host_env={"PINGUIN_NATIVE_FEX_JIT": "native", "PINGUIN_NATIVE_FEX_JIT_MB": "272"})
        print("\n" + "\n".join(l for l in said.splitlines() if l.startswith("forkfd32") or "x87: " in l))
        self.assertIn("forkfd32: ok", said, said[-3000:])
        self.assertIn("forkfd-exit=0", said, said[-3000:])
        # Both files were read in that window, the child's and the parent's.
        self.assertIn("x87: libx87double32.so computes in double", said, said[-3000:])
        self.assertIn("x87: libx87exact32.so keeps 80 bits", said, said[-3000:])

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

    @unittest.skipUnless((STEAMRT / "libc.so.6").is_file(), "no cached Steam runtime")
    def test_a_family_member_exec_leaves_what_the_others_share(self):
        # Family mode (core/family.c): a launcher whose GOT, data and .bss share one 16 KiB host page forks a worker
        # that stays and a helper that execs. The helper gives back its own memory there; the GOT, one mapping for the
        # whole family, must stay readable for the launcher (the app's relay-gl launch check faulted reading
        # glGetError's entry).
        target = ROOT / "tmp/pinguin-fex"
        libs = target / "root32/lib/i386-linux-gnu"
        libs.mkdir(parents=True, exist_ok=True)
        for name in ("ld-linux.so.2", "libc.so.6"):
            shutil.copy(STEAMRT / name, libs / name)
        program = target / "relayfork32"
        linker = os.environ.get("PINGUIN_LD", SYSROOT / "usr/lib/llvm-18/bin/ld.lld")
        subprocess.run(["clang", "--target=i386-linux-gnu", f"--ld-path={linker}", "-O2", "-nostdlib", "-no-pie",
                        "-Wl,-z,relro,-z,now", "-Wl,--dynamic-linker=/lib/i386-linux-gnu/ld-linux.so.2", "-o", program,
                        NATIVE / "tests/fixtures/relayfork32.c", libs / "libc.so.6"], check=True)
        sections = {}
        for line in subprocess.check_output(["readelf", "-SW", program], text=True).splitlines():
            fields = line.replace("[ ", "[").split()
            if len(fields) > 4 and fields[1] in (".got.plt", ".data", ".bss"):
                sections[fields[1]] = (int(fields[3], 16), int(fields[5], 16))
        got, data, bss = sections[".got.plt"][0], sections[".data"][0], sections[".bss"]
        self.assertTrue(got >> 14 == data >> 14 and data & 0x3fff and (bss[0] + bss[1]) >> 12 > data >> 12,
                        f"layout moved: {sections}")
        # Also with FEX's code memory from the layer laid out as on iOS: run from a view never writable, written
        # through another. A switch exchanges it where it is written (an iPad faulted writing where it runs).
        layouts = {"FEX's own code memory": {}, "the layer's, as on iOS": {
            "PINGUIN_NATIVE_FEX_JIT": "native", "PINGUIN_NATIVE_FEX_JIT_MB": "272", "PINGUIN_NATIVE_JIT_DUAL": "1"}}
        for layout, extra in layouts.items():
            with self.subTest(layout=layout):
                said = under_fex("/tmp/pinguin-fex/FEX /tmp/pinguin-fex/relayfork32; echo relayfork32-exit=$?",
                                 (b"relayfork32-exit=",), env=["FEX_ROOTFS=/tmp/pinguin-fex/root32"],
                                 host_env={"PINGUIN_NATIVE_FAMILY": "1", **extra})
                self.assertIn("relayfork32: ok", said, said[-3000:])
                self.assertIn("relayfork32-exit=0", said, said[-3000:])

    def test_a_fork_child_compiles_into_a_code_buffer_of_its_own(self):
        # A 32-bit program compiles thousands of functions, forks, and it and its child compile and run thousands more
        # while they take turns with the memory, FEX's code memory coming from the layer (forkbuffer.patch). The child
        # gives back the buffer it took over and compiles into its own: sharing it, the two wrote different code at the
        # same addresses, which every switch exchanged (114 MiB here; 14 to 37 MiB a switch in Garry's Mod).
        layouts = {"one view": {}, "two views, as on iOS": {"PINGUIN_NATIVE_JIT_DUAL": "1"}}
        for layout, extra in layouts.items():
            with self.subTest(layout=layout):
                said = under_fex("/tmp/pinguin-fex/FEX /tmp/pinguin-fex/codefork32 1 3000 3; echo codefork32-exit=$?",
                                 (b"codefork32-exit=",), timeout=900,
                                 host_env={"PINGUIN_NATIVE_FAMILY": "1", "PINGUIN_NATIVE_PAGE_SIZE": "16384",
                                           "PINGUIN_NATIVE_FEX_JIT": "native", "PINGUIN_NATIVE_FEX_JIT_MB": "272", **extra})
                self.assertIn("codefork32: ok", said, said[-3000:])
                self.assertIn("codefork32-exit=0", said, said[-3000:])
                self.assertIn("gives back its copy of", said, said[-3000:])
                copied = re.search(r"([0-9]+) KiB of FEX code copied", said)
                self.assertIsNotNone(copied, said[-3000:])
                self.assertLess(int(copied.group(1)), 8192, said[-3000:])

    def test_family_members_keep_their_bytes_in_host_pages_they_share(self):
        # A parent and two fork children map, fill, check, protect and unmap memory and move their break while they
        # take turns, at 16 KiB host pages where FEX packs their mappings 4 KiB apart. Members lost bytes there: a host
        # page unplaced whole by an unmap of part of it, a region giving one member everyone's bytes, a hole given back
        # under a new mapping at the family's end. Garry's Mod's Awesomium zygote then crashed in FEX's own records.
        layouts = {"FEX's own code memory": {}, "the layer's, as on iOS": {
            "PINGUIN_NATIVE_FEX_JIT": "native", "PINGUIN_NATIVE_FEX_JIT_MB": "272", "PINGUIN_NATIVE_JIT_DUAL": "1"}}
        for layout, extra in layouts.items():
            with self.subTest(layout=layout):
                said = under_fex("/tmp/pinguin-fex/FEX /tmp/pinguin-fex/mmapfamily32; echo mmapfamily32-exit=$?",
                                 (b"mmapfamily32-exit=",), timeout=900,
                                 host_env={"PINGUIN_NATIVE_FAMILY": "1", "PINGUIN_NATIVE_PAGE_SIZE": "16384", **extra})
                for k in range(3):
                    self.assertIn(f"process {k} kept all its memory", said, said[-3000:])
                self.assertIn("mmapfamily32: ok", said, said[-3000:])
                self.assertIn("mmapfamily32-exit=0", said, said[-3000:])

    def test_family_children_run_the_code_they_rewrite_beside_their_data(self):
        # Two fork children rewrite x86 code in a page and run it while they take turns with the memory, a data page
        # beside it in the same 16 KiB host page. A switch made that host page writable again, so FEX saw no
        # rewrite and ran old code (Garry's Mod's Awesomium renderers on an iPad), in both layouts of FEX's code memory.
        layouts = {"FEX's own code memory": {}, "the layer's, as on iOS": {
            "PINGUIN_NATIVE_FEX_JIT": "native", "PINGUIN_NATIVE_FEX_JIT_MB": "272", "PINGUIN_NATIVE_JIT_DUAL": "1"}}
        for layout, extra in layouts.items():
            with self.subTest(layout=layout):
                said = under_fex("/tmp/pinguin-fex/FEX /tmp/pinguin-fex/smcfamily32; echo smcfamily32-exit=$?",
                                 (b"smcfamily32-exit=",), timeout=300,
                                 host_env={"PINGUIN_NATIVE_FAMILY": "1", "PINGUIN_NATIVE_PAGE_SIZE": "16384", **extra})
                self.assertIn("child 0 ran what it wrote every time", said, said[-3000:])
                self.assertIn("child 1 ran what it wrote every time", said, said[-3000:])
                self.assertIn("smcfamily32: ok", said, said[-3000:])
                self.assertIn("smcfamily32-exit=0", said, said[-3000:])

    @unittest.skipUnless((STEAMRT / "libc.so.6").is_file() and SCOUT.is_file(), "no cached Steam runtimes")
    def test_a_32_bit_program_can_load_nss(self):
        # A small root with the real i386 loader and libc from runtime 4, and NSS from Steam's scout archive.
        # The program loads the module by name, without an extra search path or a prebuilt loader cache.
        target = ROOT / "tmp/pinguin-fex"
        with tempfile.TemporaryDirectory() as work:
            tool = Path(work) / "runtime-root"
            subprocess.run(["cc", "-DRUNTIME_ROOT_TOOL", "-o", tool, NATIVE / "ios/Engine/RuntimeRoot.c", "-lz"],
                           check=True)
            platform = Path(work) / "platform"
            libs = platform / "files/lib/i386-linux-gnu"
            libs.mkdir(parents=True)
            with gzip.open(platform / "usr-mtree.txt.gz", "wt") as out:
                for name in ("ld-linux.so.2", "libc.so.6", "libm.so.6", "libdl.so.2", "libpthread.so.0",
                             "librt.so.1", "libsqlite3.so.0", "libz.so.1", "libgcc_s.so.1"):
                    shutil.copy(STEAMRT / name, libs / name)
                    print(f"./lib/i386-linux-gnu/{name} type=file mode=755", file=out)
            prefix = "steam-runtime/usr/lib/i386-linux-gnu/"
            with tarfile.open(SCOUT, "r|xz") as archive, gzip.open(Path(work) / "mtree.txt.gz", "wt") as out:
                for member in archive:
                    if not member.isfile() or not member.name.startswith(prefix):
                        continue
                    name = member.name[len(prefix):]
                    if name not in ("libnss3.so", "libnssutil3.so", "libnspr4.so", "libplc4.so", "libplds4.so") and \
                            not (name.startswith("nss/") and name.count("/") == 1):
                        continue
                    dest = Path(work) / member.name
                    dest.parent.mkdir(parents=True, exist_ok=True)
                    dest.write_bytes(archive.extractfile(member).read())
                    print(f"./{member.name} type=file", file=out)
            subprocess.run([tool, platform, target / "root", "-", work], check=True)
            linker = os.environ.get("PINGUIN_LD", SYSROOT / "usr/lib/llvm-18/bin/ld.lld")
            subprocess.run(["clang", "--target=i386-linux-gnu", f"--ld-path={linker}", "-nostdlib", "-no-pie",
                            "-Wl,--dynamic-linker=/lib/i386-linux-gnu/ld-linux.so.2", "-o", target / "nss32",
                            NATIVE / "tests/fixtures/nss32.c", libs / "libc.so.6"], check=True)
        database = target / "nssdb"
        database.mkdir()
        said = under_fex("/tmp/pinguin-fex/FEX /tmp/pinguin-fex/nss32; echo nss32-finished",
                         (b"nss32: ", b"nss32-finished"), env=["FEX_ROOTFS=/tmp/pinguin-fex/root"])
        self.assertIn("nss32: ok", said, said[-3000:])
        for name in ("cert9.db", "key4.db"):
            self.assertGreater((database / name).stat().st_size, 0)

    def tomb_raider_launcher(self, geometry, options=()):
        """Tomb Raider's launcher as on the phone: the game's files with Steam's modes, FEX portable with OpenGL through
        its thunk to zink (lavapipe on the PC), Steam Linux Runtime 4 as FEX's root with the old runtime's i386
        libraries behind it, and the app's session environment. A stand-in libsteam_api.so (tests/fixtures/fakesteam.py)
        answers for the Steam client. Returns the session and the list its output lines go to."""
        # The zygote's renderer is a fork that never execs and starts threads at once: the engine runs it beside its
        # parent as the app does (PINGUIN_NATIVE_FAMILY, core/family.c). An engine without that cannot start its I/O
        # thread ("Check failed: io_thread_.StartWithOptions").
        if b"PINGUIN_NATIVE_FAMILY" not in (BUILD / "pinguin-linux").read_bytes():
            self.skipTest("this engine runs a fork without exec in reply turns, where CEF's renderer starts no thread")
        from test_native_vk import host_vulkan, install
        import importlib.util
        install()
        work = ROOT / "tmp/pinguin-tr"
        game = work / "Tomb Raider"
        work.mkdir(parents=True, exist_ok=True)
        subprocess.run(["rsync", "-a", "--delete", "--no-perms", "--chmod=D755,F644", f"{TOMBRAIDER}/", f"{game}/"],
                       check=True)
        for name in ("TombRaider.sh", "bin/TombRaider", "bin/FeralLinuxMessage", "bin/feral_linux_crash_reporter"):
            (game / name).chmod(0o755)
        spec = importlib.util.spec_from_file_location("fakesteam", NATIVE / "tests/fixtures/fakesteam.py")
        fakesteam = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(fakesteam)
        linker = os.environ.get("PINGUIN_LD", SYSROOT / "usr/lib/llvm-18/bin/ld.lld")
        with tempfile.TemporaryDirectory(prefix="pinguin-steam-") as tmp:
            (Path(tmp) / "fakesteam.c").write_text(fakesteam.source(203160))
            subprocess.run(["clang", "--target=i386-linux-gnu", f"--ld-path={linker}", "-nostdlib", "-shared", "-fPIC",
                            "-O1", "-Wno-int-conversion", "-o", game / "lib/i686/libsteam_api.so",
                            Path(tmp) / "fakesteam.c", STEAMRT / "libc.so.6"], check=True)
        (game / "lib/i686/libsteam_api.so").chmod(0o644)
        subprocess.run(["rsync", "-a", "--delete", f"{STEAMRT.parents[2]}/", f"{work / 'rootfs'}/"], check=True)
        if not (work / "steam-runtime/usr/lib/i386-linux-gnu").is_dir():
            subprocess.run(["tar", "-xJf", SCOUT, "-C", work, "--wildcards", "steam-runtime/lib/i386-linux-gnu*",
                            "steam-runtime/usr/lib/i386-linux-gnu*"], check=True)
        # Portable, as the app runs it: FEX finds ThunksDB.json in ../share/fex-emu from its own folder.
        fex = ROOT / "tmp/pinguin-fex"
        (fex / "usr/bin").mkdir(parents=True, exist_ok=True)
        for name in ("FEX", "FEXServer"):
            shutil.copy2(fex / name, fex / "usr/bin" / name)
        (work / "thunks-gl.json").write_bytes(b'{"ThunksDB": {"Vulkan": 1, "GL": 1}}\n')
        (ROOT / "run/user/1000").mkdir(parents=True, exist_ok=True)
        for stale in ("tmp/screen", "tmp/.X0-lock", "tmp/.X11-unix/X0"):
            try:
                (ROOT / stale).unlink()
            except FileNotFoundError:
                pass
        (ROOT / "tmp/.X11-unix").mkdir(parents=True, exist_ok=True)
        # ARM64 libraries for FEX's host thunks and x86 ones for the game: each loader skips the other's files.
        libs = ":".join(["/opt/pinguin/mesa/lib", "/tmp/pinguin-fex/usr/lib", "/opt/pinguin/vk", "/usr/lib/i386-linux-gnu",
                         "/tmp/pinguin-tr/steam-runtime/lib/i386-linux-gnu",
                         "/tmp/pinguin-tr/steam-runtime/usr/lib/i386-linux-gnu"])
        script = ("while [ ! -e /tmp/.X11-unix/X0 ]; do sleep 1; done; "
                  "/usr/bin/matchbox-window-manager -use_titlebar no & sleep 3; "
                  f"cd '/tmp/pinguin-tr/Tomb Raider/bin' && LD_LIBRARY_PATH={libs} /tmp/pinguin-fex/usr/bin/FEX ./TombRaider; "
                  "echo tr-exit=$?; sleep 600")
        env = ["PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", "LANG=C.UTF-8", "TZ=:/etc/localtime",
               "XDG_RUNTIME_DIR=/run/user/1000", "DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1000/bus",
               "DISPLAY=:0", "HOME=/home/deck", "USER=deck", "SteamAppId=203160", "SteamGameId=203160",
               "FEX_PORTABLE=1", "FEX_ROOTFS=/tmp/pinguin-tr/rootfs", "FEX_SILENTLOG=0", "FEX_OUTPUTLOG=stderr",
               "FEX_VECTORTSOENABLED=1", "FEX_MEMCPYSETTSOENABLED=1", "FEX_MAXINST=100", "FEX_DISABLEL2CACHE=1",
               "FEX_THUNKCONFIG=/tmp/pinguin-tr/thunks-gl.json",
               "FEX_THUNKHOSTLIBS=/tmp/pinguin-fex/usr/lib/aarch64-linux-gnu/fex-emu/HostThunks",
               "FEX_THUNKGUESTLIBS=/tmp/pinguin-fex/usr/share/fex-emu/GuestThunks",
               "MESA_LOADER_DRIVER_OVERRIDE=zink", "GALLIUM_DRIVER=zink", "LIBGL_KOPPER_DRI2=1",
               "LIBGL_DRIVERS_PATH=/opt/pinguin/mesa/lib/dri", "LIBGL_ALWAYS_SOFTWARE=1"]
        tmp = tempfile.mkdtemp(prefix="pinguin-vk-")
        self.addCleanup(shutil.rmtree, tmp, ignore_errors=True)
        session = pinguin_linux(
            [["/opt/pinguin/Xtigervnc", ":0", "-geometry", geometry, "-depth", "24", "-fp", "built-ins",
              "-SecurityTypes", "None", "-rfbport", "-1", "-rfbunixpath", "/tmp/screen", "-nolisten", "tcp"],
             ["/tmp/pinguin-fex/usr/bin/FEXServer", "-f", "-p", "20"],
             ["/bin/sh", "-c", script]],
            env=env, host_libs=ROOT, options=list(options),
            host_env={**host_vulkan(tmp), **PHONE, "LP_NUM_THREADS": "2", "PINGUIN_NATIVE_FEX_JIT": "native",
                      "PINGUIN_NATIVE_FEX_JIT_MB": "272", "PINGUIN_NATIVE_FAMILY": "1"})
        output = []
        reader = threading.Thread(target=lambda: output.extend(iter(session.stdout.readline, b"")), daemon=True)
        reader.start()

        def stop():
            session.terminate()
            session.wait(timeout=30)
            reader.join(timeout=5)
            session.stdout.close()
        self.addCleanup(stop)
        return session, output

    @unittest.skipUnless((TOMBRAIDER / "bin/TombRaider").is_file() and (STEAMRT / "libc.so.6").is_file() and
                         SCOUT.is_file() and (ROOT / "opt/pinguin/mesa/lib/dri/zink_dri.so").exists(),
                         "no PINGUIN_TOMBRAIDER install, Steam runtimes or bundled Mesa")
    def test_tomb_raiders_launcher_starts_its_renderer_under_the_x87_rule(self):
        # Build 321 put some 110 libraries of the system and Steam's runtimes in double (X87ReducedPrecisionLibraries:
        # they are not executable files, as Steam leaves the libraries a game bundles too) and Tomb Raider's launcher
        # never started: its zygote killed its renderer right after the fork.
        session, output = self.tomb_raider_launcher("1280x720")
        deadline, renderer_at = time.monotonic() + 900, None
        while session.poll() is None and time.monotonic() < deadline:
            text = b"".join(output)
            if b"tr-exit=" in text:
                break
            if renderer_at is None and b"Running without renderer sandbox" in text:
                renderer_at = time.monotonic()
            # On 321 the zygote killed the renderer within 0.1 s; on 320 it went on drawing.
            if renderer_at is not None and time.monotonic() - renderer_at > 120:
                break
            time.sleep(2)
        said = b"".join(output).decode(errors="replace")
        print("\n" + "\n".join(l for l in said.splitlines() if "x87: " in l or "renderer" in l or "Check failed" in l))
        self.assertIn("Running without renderer sandbox", said, said[-3000:])
        renderer = re.search(r"Failed to adjust OOM score of renderer with pid (\d+)", said)
        self.assertTrue(renderer, said[-3000:])
        self.assertNotIn(f"sends signal 9 to {renderer[1]}", said, said[-3000:])
        self.assertNotRegex(said, rf"pid {renderer[1]} \([^)]*\) ended with", said[-3000:])
        self.assertNotIn("FileDescriptorSet destroyed", said, said[-3000:])
        # Chromium's sandbox counted its threads on an open /proc/self/task, which said 1 link (fixed in core/sys_fs.c).
        self.assertNotIn("Check failed", said, said[-3000:])
        # The rule reached the game's own 0644 libraries, and none of the system's.
        self.assertIn("x87: libfmodex.so computes in double", said, said[-3000:])
        self.assertNotRegex(said, r"x87: lib(c|m|glib|gobject|gio|dbus|systemd|X11|nss3)[-.][^ ]* computes in double",
                            said[-3000:])

    @unittest.skipUnless((TOMBRAIDER / "bin/TombRaider").is_file() and (STEAMRT / "libc.so.6").is_file() and
                         SCOUT.is_file() and (ROOT / "opt/pinguin/mesa/lib/dri/zink_dri.so").exists(),
                         "no PINGUIN_TOMBRAIDER install, Steam runtimes or bundled Mesa")
    def test_tomb_raiders_launcher_is_shown_at_its_page_size(self):
        # Feral's launcher page is 930x640 (share/FeralUI). It asks to be centred on the screen, matchbox stretches it
        # to the screen, and it then sets its minimum and maximum size to the size it was given: the app showed the
        # whole X screen with the page in its top-left corner and white past it. At the iPhone's 2248x1206, the box
        # (core/xinput.c) must be the page, from where the launcher asked to be centred, once the page is drawn; while
        # its splash fills the window, the whole window.
        import ctypes as C
        import socket
        work = Path(tempfile.mkdtemp(prefix="pinguin-tr-box-"))
        self.addCleanup(shutil.rmtree, work, ignore_errors=True)
        (work / "stub.c").write_text("int pinguin_native_connect_unix(const char *path) { (void)path; return -1; }\n")
        subprocess.run(["cc", "-O2", "-shared", "-fPIC", "-pthread", "-I", str(NATIVE / "include"),
                        "-I", str(NATIVE / "core"), "-I", str(NATIVE / "host"), str(NATIVE / "core/xinput.c"),
                        str(work / "stub.c"), "-o", str(work / "libxinput-host.so")], check=True)
        xinput = C.CDLL(str(work / "libxinput-host.so"))
        xinput.pinguin_native_x11_shown_area_why.argtypes = [C.c_int] + [C.POINTER(C.c_int)] * 4 + [C.c_char_p,
                                                                                                  C.c_size_t]
        exported = work / "X0"
        session, output = self.tomb_raider_launcher("2248x1206", ["--export-unix", f"/tmp/.X11-unix/X0={exported}"])
        seen, last = [], None
        deadline = time.monotonic() + 1500  # under qemu the page shows some 8 minutes after the renderer starts
        while session.poll() is None and time.monotonic() < deadline and b"tr-exit=" not in b"".join(output):
            time.sleep(10)
            if not exported.is_socket():
                continue
            box, why = [C.c_int() for _ in range(4)], C.create_string_buffer(4096)
            with socket.socket(socket.AF_UNIX) as s:
                s.connect(str(exported))
                found = xinput.pinguin_native_x11_shown_area_why(s.fileno(), *[C.byref(v) for v in box], why, 4096)
            last = (found, tuple(v.value for v in box), why.value.decode(errors="replace"))
            seen.append(last[:2])
            if b"Running without renderer sandbox" in b"".join(output) and last[:2] == (1, (0, 0, 930, 640)) and \
                    "centred 930x640" in last[2] and (0, (0, 0, 0, 0)) in seen:
                break
        print(f"\nlast box: {last}")
        self.assertEqual(last[:2] if last else None, (1, (0, 0, 930, 640)),
                         b"".join(output).decode(errors="replace")[-3000:])
        self.assertIn("placed at 659,283: centred 930x640", last[2])
        # The splash, centred on the whole window, was shown whole.
        self.assertIn((0, (0, 0, 0, 0)), seen)

    def gl32(self, runs):
        """selftest/glbuf32.c (i386), once with each list of arguments in `runs`, as a 32-bit game draws on the phone:
        FEX portable with OpenGL through its thunk to zink (lavapipe on the PC) given the guest's KosmicKrisp extensions,
        Steam Linux Runtime 4 as FEX's root, 16 KiB pages and the processes of a family as the app runs them. Returns
        what it printed."""
        from test_native_vk import host_vulkan, install
        install()
        work = ROOT / "tmp/pinguin-gl32"
        work.mkdir(parents=True, exist_ok=True)
        subprocess.run(["rsync", "-a", "--delete", f"{STEAMRT.parents[2]}/", f"{work / 'rootfs'}/"], check=True)
        fex = ROOT / "tmp/pinguin-fex"
        (fex / "usr/bin").mkdir(parents=True, exist_ok=True)
        for name in ("FEX", "FEXServer"):
            shutil.copy2(fex / name, fex / "usr/bin" / name)
        build32("glbuf32.c", work / "glbuf32")
        (work / "thunks-gl.json").write_bytes(b'{"ThunksDB": {"Vulkan": 1, "GL": 1}}\n')
        for stale in ("tmp/screen", "tmp/.X0-lock", "tmp/.X11-unix/X0"):
            try:
                (ROOT / stale).unlink()
            except FileNotFoundError:
                pass
        (ROOT / "tmp/.X11-unix").mkdir(parents=True, exist_ok=True)
        libs = ":".join(["/opt/pinguin/mesa/lib", "/tmp/pinguin-fex/usr/lib", "/opt/pinguin/vk", "/usr/lib/i386-linux-gnu"])
        script = ("while [ ! -e /tmp/.X11-unix/X0 ]; do sleep 1; done; "
                  + "".join(f"LD_LIBRARY_PATH={libs} /tmp/pinguin-fex/usr/bin/FEX /tmp/pinguin-gl32/glbuf32 "
                            + " ".join(arguments) + "; " for arguments in runs)
                  + "echo gl32-exit=$?; sleep 600")
        env = ["PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", "LANG=C.UTF-8", "DISPLAY=:0",
               "HOME=/home/deck", "FEX_PORTABLE=1", "FEX_ROOTFS=/tmp/pinguin-gl32/rootfs", "FEX_SILENTLOG=0",
               "FEX_OUTPUTLOG=stderr", "FEX_THUNKCONFIG=/tmp/pinguin-gl32/thunks-gl.json",
               "FEX_THUNKHOSTLIBS=/tmp/pinguin-fex/usr/lib/aarch64-linux-gnu/fex-emu/HostThunks",
               "FEX_THUNKGUESTLIBS=/tmp/pinguin-fex/usr/share/fex-emu/GuestThunks",
               "MESA_LOADER_DRIVER_OVERRIDE=zink", "GALLIUM_DRIVER=zink", "LIBGL_KOPPER_DRI2=1",
               "LIBGL_DRIVERS_PATH=/opt/pinguin/mesa/lib/dri", "LIBGL_ALWAYS_SOFTWARE=1", "PINGUIN_VK_DRIVER=kosmickrisp",
               # Mesa's glthread, on by default here as on the phone (Garry's Mod's "gl0" thread): a glBufferSubData at an
               # offset becomes a copy from glthread's upload buffer, which zink makes a rename of a busy buffer.
               "mesa_glthread=true", "PINGUIN_VK_STATS=1"]
        tmp = tempfile.mkdtemp(prefix="pinguin-vk-")
        self.addCleanup(shutil.rmtree, tmp, ignore_errors=True)
        session = pinguin_linux(
            [["/opt/pinguin/Xtigervnc", ":0", "-geometry", "640x480", "-depth", "24", "-fp", "built-ins",
              "-SecurityTypes", "None", "-rfbport", "-1", "-rfbunixpath", "/tmp/screen", "-nolisten", "tcp"],
             ["/tmp/pinguin-fex/usr/bin/FEXServer", "-f", "-p", "20"],
             ["/bin/sh", "-c", script]],
            env=env, host_libs=ROOT,
            host_env={**host_vulkan(tmp), **PHONE, "LP_NUM_THREADS": "2", "PINGUIN_NATIVE_FEX_JIT": "native",
                      "PINGUIN_NATIVE_FEX_JIT_MB": "272", "PINGUIN_NATIVE_FAMILY": "1",
                      "PINGUIN_TEST_VK_CALLS": "1"})  # the Vulkan report every 2 s
        output = []
        reader = threading.Thread(target=lambda: output.extend(iter(session.stdout.readline, b"")), daemon=True)
        reader.start()
        deadline = time.monotonic() + 600
        try:
            while session.poll() is None and time.monotonic() < deadline and b"gl32-exit=" not in b"".join(output):
                time.sleep(2)
        finally:
            session.terminate()
            session.wait(timeout=30)
            reader.join(timeout=5)
            session.stdout.close()
        return b"".join(output).decode(errors="replace")

    @staticmethod
    def gl32_buffer_copies(said):
        """The GPU's buffer copies during each glbuf32 run in `said`, from the Vulkan report's lines (each 2 s) since
        the run before ended. glbuf32's own lines come at its exit (its output is a pipe), after the report's."""
        runs, copies = [], 0
        for line in said.splitlines():
            if "vulkan per second" in line:
                found = re.search(r"copies \d+ \(buffer (\d+)", line)
                copies += int(found[1]) * 2 if found else 0
            elif "frames of 60 quads" in line:
                runs.append(copies)
                copies = 0
        return runs

    @unittest.skipUnless((STEAMRT / "libc.so.6").is_file() and (ROOT / "opt/pinguin/mesa/lib/dri/zink_dri.so").exists(),
                         "no cached Steam runtime or bundled Mesa")
    def test_dynamic_buffers_filled_as_togl_does_keep_every_quad(self):
        # Locks up to 320 bytes are queued by Mesa's threaded context, larger ones copied in at once: into the buffer
        # when it is idle, else into new storage (tools/mesa/patches/0017) or through a staging copy on the GPU.
        # Modes (selftest/glbuf32.c): "a" appends across frames and orphans only once full, as a Direct3D 9 dynamic
        # buffer is, so that the buffer is still read when it is written; "i" draws through a dynamic index buffer, "r"
        # writes each quad's indices over the ones the draw before read, "s" makes them Direct3D 9's 16-bit ones in a
        # 4 KiB buffer that starts again within a frame (Garry's Mod's is 64 KiB, filled fast under a menu full of text);
        # "b" writes all of a frame's quads before drawing them, as a batch of a menu's elements is drawn, "o" writes each
        # frame over the last one's; "f" has a child forked without exec work beside the parent, as a game's browser
        # helpers do. With Mesa 0001-0025, the batches lost whole quads (32 to 85 cells drawn black a run, timing
        # dependent), as Garry's Mod's menus tore for a frame (iPhone build 348); patch 0026 writes those with the CPU.
        runs = [["120", "72", "8", "-"], ["120", "516", "8", "-"], ["60", "4104", "1", "-"], ["30", "200004", "0", "-"],
                ["120", "72", "8", "a"], ["120", "516", "8", "a"], ["120", "72", "8", "ai"], ["120", "516", "8", "aif"],
                ["120", "72", "8", "f"], ["60", "72", "8", "ir"], ["120", "516", "8", "ais"], ["120", "72", "8", "ab"],
                ["60", "4104", "1", "aib"], ["60", "4104", "1", "oib"]]
        said = self.gl32(runs)
        copies = self.gl32_buffer_copies(said)
        print("\n" + "\n".join(l for l in said.splitlines() if "glbuf32: " in l or "ZINK: Pinguin" in l))
        print("buffer copies on the GPU in each run:", copies)
        # The index buffer got new storage after it was bound ("r"), and zink bound it again (tools/mesa/patches/0025):
        # before, the draws after it in the batch read its old storage and drew nothing here, large wrong triangles on
        # the phone.
        self.assertIn("ZINK: Pinguin binds an index buffer again", said, said[-3000:])
        # Appended to ("a"), nearly every quad goes into a range never written of a buffer the GPU still reads: the CPU
        # writes it there (tools/mesa/patches/0026). Before, each was a copy on the GPU or a rename: 7400 to 17000 buffer
        # copies for the 7200 quads of each of those runs, 0 to 204 since on the PC, up to 2020 on an arm64 CI runner,
        # where the GPU's work ends at other times: fewer than one copy for two quads.
        self.assertIn("ZINK: Pinguin writes a buffer copy with the CPU", said, said[-3000:])
        for run, made in zip(runs, copies):
            if "a" in run[3]:
                self.assertLess(made, int(run[0]) * 60 // 2, f"{run}: {copies}")
        for frames, lock, flush, modes in runs:
            self.assertRegex(said, rf"glbuf32: {frames} frames of 60 quads, locks of {lock} bytes, a flush every "
                                   rf"{flush}, modes \"{modes}\", \d+ orphans, 0 wrong, error 0x0", said[-3000:])

    @unittest.skipUnless((STEAMRT / "libc.so.6").is_file() and (ROOT / "opt/pinguin/mesa/lib/dri/zink_dri.so").exists(),
                         "no cached Steam runtime or bundled Mesa")
    def test_indices_rewritten_before_a_flush_are_drawn(self):
        # glbuf32 "ir" writes each quad's indices at the same place of an index buffer the GPU still reads, then draws
        # it, a flush every 8 quads, as Source's ToGL fills Garry's Mod's. On GitHub's arm64 runners one cell came out
        # black in about one run in ten, always the last quad before a flush (cells 7, 23, 31, 47, 55): just after the
        # flush, zink took the batch for done before its flush thread had given it its id, and wrote the next quad's
        # indices in place under the draw not yet run (Mesa patch 0029). 16 runs, every cell of every frame checked.
        said = self.gl32([["60", "72", "8", "ir"]] * 16)
        runs = re.findall(r'glbuf32: 60 frames of 60 quads, locks of 72 bytes, a flush every 8, modes "ir", \d+ '
                          r'orphans, (\d+) wrong, error 0x0', said)
        cells = re.findall(r"glbuf32: frame \d+ cell \d+ is \w+, not \w+", said)
        print(f"\nglbuf32 \"ir\": wrong cells by run {runs}; {cells}")
        self.assertEqual(len(runs), 16, said[-3000:])
        self.assertEqual(runs, ["0"] * 16, cells)

    def test_buffers_left_mapped_give_their_32_bit_shadows_back(self):
        # FEX's 32-bit OpenGL thunk gives glMapBuffer a shadow of the mapping in the program's own heap, below 4 GiB,
        # which glUnmapBuffer gives back. A buffer deleted while mapped, or given new data store (glBufferData), is
        # unmapped without it, and its shadow stayed: Tomb Raider (32-bit) stopped after 5 to 34 minutes on "Out of
        # memory, size = 1". glbuf32 "m" maps 2000 buffers of 64 KiB and leaves them so (125 MiB in all); its heap
        # grew by all of it.
        said = self.gl32([["1", "72", "8", "m"]])
        m = re.search(r"glbuf32: maps: 2000 buffers left mapped, the heap grew (-?\d+) KiB of (\d+) KiB mapped, error "
                      r"0x0", said)
        self.assertIsNotNone(m, said[-3000:])
        print(f"\n{m.group(0)}")
        self.assertLess(int(m.group(1)), 4096, m.group(0))

if __name__ == "__main__":
    unittest.main()
