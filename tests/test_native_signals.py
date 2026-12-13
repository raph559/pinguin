import time
import unittest

from native_helpers import BUILD, ROOT, bash, build, run_guest


class SignalTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build()
        target = ROOT / "opt/pinguin"
        target.mkdir(parents=True, exist_ok=True)
        for name in ("segv", "alignfault", "nullcall", "faultstack", "unrepaired"):
            (target / name).write_bytes((BUILD / "guest" / name).read_bytes())
            (target / name).chmod(0o755)

    def test_trap_usr1(self):
        result = bash('trap "echo caught" USR1; kill -USR1 $$; echo after')
        self.assertEqual(result.stdout, b"caught\nafter\n", result.stderr)

    def test_background_wait(self):
        started = time.monotonic()
        result = bash("sleep 1 & wait; echo done", timeout=120)
        self.assertEqual(result.stdout, b"done\n", result.stderr)
        self.assertLess(time.monotonic() - started, 60)

    def test_segfault_status(self):
        result = bash("/opt/pinguin/segv; echo $?")
        self.assertEqual(result.stdout, b"139\n", result.stderr)

    def test_a_signal_frame_never_goes_past_writable_memory(self):
        # A handler faulting on every delivery fills its alternate stack with frames; the one that would reach the
        # guard page below it kills the process with SIGSEGV, as on Linux, and nothing is written there or below.
        # On 16 KiB host pages the 4 KiB guard shares a host page that stays writable, so only the guest's own view
        # of its memory can stop the frame (Human Fall Flat's Mono handler overwrote the app's memory so).
        for size in ("4096", "16384"):
            result = bash("/opt/pinguin/faultstack; echo status=$?; echo alive", host_env={"PINGUIN_NATIVE_PAGE_SIZE": size},
                          timeout=60)
            self.assertEqual(result.stdout, b"status=139\nalive\n", (size, result.stderr[-2000:]))
            self.assertIn(b"does not fit in writable memory", result.stderr, (size, result.stderr[-2000:]))

    def test_call_through_null_pointer(self):
        # An empty fast-lookup slot holds pc 0: a jump to guest address 0 must not take it for a translation.
        result = bash("/opt/pinguin/nullcall; echo $?")
        self.assertEqual(result.stdout, b"139\n", result.stderr)

    def test_crash_log_lists_the_callers(self):
        # A fatal fault logs the chain of return addresses from the frame records, to place crashes in big programs.
        result = bash("/usr/bin/python3 -c 'import ctypes; ctypes.string_at(0)'; echo $?", timeout=300)
        self.assertEqual(result.stdout, b"139\n", result.stderr)
        self.assertRegex(result.stderr.decode(), r"called from .*_ctypes[^ ]*\.so\+0x[0-9a-f]+", result.stderr)

    def test_fault_signals_name_the_faulting_instruction(self):
        # FEX repairs its misaligned atomic accesses from a SIGBUS handler, at the pc the signal reports.
        result = run_guest(["/opt/pinguin/alignfault"])
        self.assertEqual(result.returncode, 0, result.stdout.decode() + result.stderr.decode())
        self.assertEqual(result.stdout.decode().count(": ok\n"), 3, result.stdout)
        self.assertNotIn(b"not repaired", result.stderr)

    def test_an_unaligned_access_the_handler_leaves_is_named(self):
        # FEX passes the misaligned accesses it cannot repair on to the program, whose crash handler then ends it:
        # the layer names the access and the end, with the parent and the real status.
        result = run_guest(["/opt/pinguin/unrepaired"])
        self.assertEqual(result.returncode, 3, result.stderr)
        said = result.stderr.decode()
        self.assertRegex(said, r"unaligned access not repaired: pc 0x[0-9a-f]+ \(.*unrepaired.*\), address 0x[0-9a-f]*9, "
                               r"instruction 0x[0-9a-f]{8}, exclusive load \(LDXR\); the handler resumed at", said)
        self.assertRegex(said, r"pid \d+ \(/opt/pinguin/unrepaired\) ended with exit code 3; parent \d+", said)

    def test_an_unaligned_access_ending_the_process_from_its_handler_is_named(self):
        # FEX can also restore the default action and raise the signal from its handler: the process then ends before
        # the handler returns, as a CEF renderer did on the iPad.
        result = run_guest(["/opt/pinguin/unrepaired", "raise"])
        self.assertEqual(result.returncode, 128 + 7, result.stderr)  # killed by SIGBUS, as the shell reports it
        said = result.stderr.decode()
        self.assertRegex(said, r"unaligned access not repaired: pc 0x[0-9a-f]+ \(.*unrepaired.*\), address 0x[0-9a-f]*9, "
                               r"instruction 0x[0-9a-f]{8}, exclusive load \(LDXR\); the process ended by signal 7 before "
                               r"its handler returned", said)
        self.assertRegex(said, r"pid \d+ \(/opt/pinguin/unrepaired\) ended with signal 7 \(core\); parent \d+", said)

    def test_sigpipe(self):
        result = bash("yes | head -n 1", timeout=120)
        self.assertEqual(result.stdout, b"y\n", result.stderr)
        self.assertEqual(result.returncode, 0)

    def test_interrupted_pselect_keeps_its_sets(self):
        # Linux leaves the fd sets alone when pselect6 fails with EINTR; programs such as xdemineur call it again
        # with the same sets.
        script = (
            "import ctypes, os, signal\n"
            "libc = ctypes.CDLL(None, use_errno=True)\n"
            "r, w = os.pipe()\n"
            "signal.signal(signal.SIGALRM, lambda s, f: None)\n"
            "fds = (ctypes.c_ulong * 16)()\n"
            "fds[r // 64] |= 1 << (r % 64)\n"
            "signal.setitimer(signal.ITIMER_REAL, 0.5, 0.5)\n"
            "n = libc.syscall(72, r + 1, ctypes.byref(fds), None, None, None, None)\n"
            "print(n, ctypes.get_errno(), bool(fds[r // 64] >> (r % 64) & 1))\n")
        result = bash(f"python3 -c '{script}'", timeout=300)
        self.assertEqual(result.stdout, b"-1 4 True\n", result.stderr)

    def test_guest_exit_releases_posix_timer_slots(self):
        script = """
import ctypes, os, signal
libc = ctypes.CDLL(None, use_errno=True)
for _ in range(17):
    pid = os.fork()
    if pid == 0:
        # Together the children create more than the native layer's 256 POSIX timer slots.
        for _ in range(16):
            timer = ctypes.c_int()
            assert libc.syscall(107, 1, None, ctypes.byref(timer)) == 0, ctypes.get_errno()
        assert libc.syscall(110, timer.value, 0, (ctypes.c_long * 4)(0, 0, 120, 0), None) == 0
        signal.setitimer(signal.ITIMER_REAL, 120)
        os._exit(0)
    assert os.waitpid(pid, 0)[1] == 0
print('timer slots recycled')
"""
        result = run_guest(["/usr/bin/python3", "-c", script], timeout=300)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, b"timer slots recycled\n", result.stderr)

    def test_exec_clears_posix_timers_and_keeps_real_timer(self):
        after = """
import ctypes, errno, signal, sys
libc = ctypes.CDLL(None, use_errno=True)
assert libc.syscall(108, int(sys.argv[1]), (ctypes.c_long * 4)()) == -1
assert ctypes.get_errno() == errno.EINVAL
left, interval = signal.getitimer(signal.ITIMER_REAL)
assert 0 < left <= 120 and interval == 120, (left, interval)
print('retained interval timer')
"""
        script = f"""
import ctypes, errno, os, signal
libc = ctypes.CDLL(None, use_errno=True)
signal.setitimer(signal.ITIMER_REAL, 120, 120)
assert libc.syscall(111, 0) == -1 and ctypes.get_errno() == errno.EINVAL
timer = ctypes.c_int()
assert libc.syscall(107, 1, None, ctypes.byref(timer)) == 0
# Bash is PIE and can load while the old fixed-address Python image is still mapped.
os.execv('/usr/bin/bash', ['bash', '-c', 'exec /usr/bin/python3 -c "$1" "$2"', 'timer-check', {after!r}, str(timer.value)])
"""
        result = run_guest(["/usr/bin/python3", "-c", script], timeout=300)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, b"retained interval timer\n", result.stderr)

    def test_a_fork_child_keeps_the_signal_stack(self):
        # Linux copies the alternate signal stack on fork. FEX reads its thread just below that stack in its SIGSEGV
        # handler, so a program started from Java crashed there when the child had none.
        code = ("import ctypes, os\n"
                "class Stack(ctypes.Structure):\n"
                "    _fields_ = [('sp', ctypes.c_void_p), ('flags', ctypes.c_int), ('size', ctypes.c_size_t)]\n"
                "libc = ctypes.CDLL(None)\n"
                "area = ctypes.create_string_buffer(65536)\n"
                "libc.sigaltstack(ctypes.byref(Stack(ctypes.addressof(area), 0, 65536)), None)\n"
                "if os.fork() == 0:\n"
                "    now = Stack()\n"
                "    libc.sigaltstack(None, ctypes.byref(now))\n"
                "    os.write(1, b'%d %d\\n' % (now.sp == ctypes.addressof(area), now.size))\n"
                "    os._exit(0)\n"
                "os.wait()\n")
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=600)
        self.assertEqual(result.stdout, b"1 65536\n", result.stderr)

    def test_a_fault_beside_x18_keeps_the_other_registers(self):
        target = ROOT / "opt/pinguin/borrowed"
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes((BUILD / "selftest/borrowed").read_bytes())
        target.chmod(0o755)
        result = run_guest(["/opt/pinguin/borrowed"], timeout=600)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(result.stdout.count(b": yes"), 2, result.stdout)

    def test_python_signal_handler(self):
        script = "import os, signal\nsignal.signal(signal.SIGUSR1, lambda s, f: print('handled', s))\nos.kill(os.getpid(), signal.SIGUSR1)\nprint('done')"
        result = bash(f"python3 -c \"{script}\"", timeout=300)
        self.assertEqual(result.stdout, b"handled 10\ndone\n", result.stderr)


if __name__ == "__main__":
    unittest.main()
