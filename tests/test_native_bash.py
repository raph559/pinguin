import errno
import os
import stat
import threading
import time
import unittest

from native_helpers import ROOT, bash, build


class BashTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build()

    def check(self, script, expected, returncode=0, timeout=300):
        result = bash(script, timeout=timeout)
        self.assertEqual(result.stdout, expected, result.stderr)
        self.assertEqual(result.returncode, returncode, result.stderr)
        return result

    def test_echo_arith(self):
        self.check("echo $((6*7))", b"42\n")

    def test_pipeline(self):
        self.check("ls / | grep -c usr", b"1\n")

    def test_command_substitution(self):
        self.check('x=$(echo hi); echo "<$x>"', b"<hi>\n")

    def test_subshell_exit(self):
        self.check("(exit 3); echo $?", b"3\n")

    def test_script_loop(self):
        self.check('for i in 1 2 3; do printf "%s," $i; done', b"1,2,3,")

    def test_python_from_bash(self):
        self.check('python3 -c "print(1+1)" | cat', b"2\n")

    def test_exit_status(self):
        self.check("false; echo $?; exit 4", b"1\n", returncode=4)

    def test_sleep_infinity_sleeps(self):
        # coreutils asks for the largest time_t of seconds, which had overflowed into a deadline already past.
        self.check("sleep infinity & p=$!; sleep 2; kill -0 $p && echo still; kill $p; wait $p; echo $?",
                   b"still\n143\n")

    def test_fifo_between_processes(self):
        self.check("rm -f /tmp/f; mkfifo /tmp/f; (cat /tmp/f) & echo hi > /tmp/f; wait; rm /tmp/f", b"hi\n")

    def test_fifo_written_from_the_host(self):
        # An app hands the running Steam client a URL by writing to the FIFO the client made in the root. The
        # client opens it as here, for reading without blocking, and polls it.
        fifo = ROOT / "tmp/pinguin-host-fifo"
        result = {}
        reader_script = (
            "import os, time\n"
            "p = '/tmp/pinguin-host-fifo'\n"
            "if os.path.lexists(p): os.unlink(p)\n"
            "os.mkfifo(p, 0o600)\n"
            "fd = os.open(p, os.O_RDONLY | os.O_NONBLOCK | os.O_CLOEXEC)\n"
            "data, end = b'', time.monotonic() + 60\n"
            "while not data.endswith(b'\\n') and time.monotonic() < end:\n"
            "    try:\n"
            "        data += os.read(fd, 4096)\n"
            "    except BlockingIOError:\n"
            "        pass\n"
            "    time.sleep(0.05)\n"
            "os.unlink(p)\n"
            "os.write(1, b'got ' + data)\n")
        reader = threading.Thread(target=lambda: result.update(done=bash(
            f"python3 -c \"{reader_script}\"", timeout=120)))
        reader.start()
        line = b"'/home/deck/.local/share/Steam/steamrtarm64/steam' 'steam://open/main'\n"
        deadline = time.monotonic() + 90
        written = False
        while not written and time.monotonic() < deadline and reader.is_alive():
            try:
                if stat.S_ISFIFO(fifo.stat().st_mode):
                    fd = os.open(fifo, os.O_WRONLY | os.O_NONBLOCK)
                    try:
                        written = os.write(fd, line) == len(line)
                    finally:
                        os.close(fd)
            except (FileNotFoundError, OSError) as error:
                if getattr(error, "errno", None) not in (None, errno.ENOENT, errno.ENXIO):
                    raise
            if not written:
                time.sleep(0.05)
        reader.join(120)
        self.assertTrue(written, "the guest's FIFO never had a reader")
        done = result["done"]
        self.assertEqual(done.stdout, b"got " + line, done.stderr)

    def test_fork_deadlock_reported(self):
        # The background group is a forked bash that never execs, so its parent stays frozen and cannot write.
        started = time.monotonic()
        script = 'rm -f /tmp/g; mkfifo /tmp/g; { read line < /tmp/g; echo "$line"; } & echo hi > /tmp/g; wait; rm -f /tmp/g'
        result = bash(script, timeout=60)
        self.assertLess(time.monotonic() - started, 30)
        self.assertIn(b"PINGUIN fork deadlock", result.stderr)

    def test_fork_pipe_deadlock_fails_fast(self):
        # Crash handlers (such as .NET createdump) fork and read a sync byte from a pipe whose only writer is the
        # frozen parent; Pinguin fails the read with EDEADLK immediately instead of stalling 2 seconds.
        code = (
            "import errno, os, time\n"
            "r, w = os.pipe()\n"
            "t0 = time.monotonic()\n"
            "pid = os.fork()\n"
            "if pid == 0:\n"
            "    os.close(w)\n"
            "    try:\n"
            "        os.read(r, 1)\n"
            "        os._exit(99)\n"
            "    except OSError as exc:\n"
            "        os._exit(42 if exc.errno == errno.EDEADLK else 100 + exc.errno)\n"
            "os.close(r)\n"
            "_, st = os.waitpid(pid, 0)\n"
            "dt = time.monotonic() - t0\n"
            "os.close(w)\n"
            "print(os.waitstatus_to_exitcode(st), dt < 1.2)\n"
        )
        result = bash(f"python3 -c \"{code}\"", timeout=60)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.strip(), b"42 True", result.stderr)
        self.assertIn(b"PINGUIN fork deadlock", result.stderr)

    def test_fork_child_polling_a_host_socket_is_told_of_the_deadlock(self):
        # A fork child that waits, without a timeout, on a descriptor of the host's (here a listening TCP socket) while
        # its parent is frozen: Garry's Mod's child sat in ppoll for good and the game with it. The wait fails with
        # EDEADLK after 2 s, as a wait on a pipe does, and the parent goes on once the child has gone.
        code = (
            "import errno, os, select, socket, time\n"
            "s = socket.socket()\n"
            "s.bind(('127.0.0.1', 0))\n"
            "s.listen()\n"
            "t0 = time.monotonic()\n"
            "pid = os.fork()\n"
            "if pid == 0:\n"
            "    watch = select.poll()\n"
            "    watch.register(s, select.POLLIN)\n"
            "    try:\n"
            "        watch.poll()\n"
            "        os._exit(99)\n"
            "    except OSError as exc:\n"
            "        os._exit(42 if exc.errno == errno.EDEADLK else 100 + exc.errno)\n"
            "_, st = os.waitpid(pid, 0)\n"
            "print(os.waitstatus_to_exitcode(st), time.monotonic() - t0 < 20)\n"
        )
        result = bash(f"python3 -c \"{code}\"", timeout=60)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.strip(), b"42 True", result.stderr)
        self.assertIn(b"PINGUIN fork deadlock", result.stderr)

    # A known failure until a fork child can block while its parent runs (swap on blocking, after the matrix, the
    # class audits and the efficiency pass): unittest then reports an unexpected success, and this mark goes.
    @unittest.expectedFailure
    def test_chromium_style_launcher_handshakes_before_exec(self):
        # Chromium and CEF (Garry's Mod's Awesomium menu), and launchers like them: the child of a fork talks to its
        # parent over a socketpair, the parent answers, and only then does the child exec. Here the parent stays
        # frozen until the child execs, so the child waits for an answer that cannot come.
        code = (
            "import os, socket\n"
            "parent, child = socket.socketpair()\n"
            "pid = os.fork()\n"
            "if pid == 0:\n"
            "    parent.close()\n"
            "    child.sendall(b'ready')\n"
            "    try:\n"
            "        if child.recv(2) != b'go':\n"
            "            os._exit(98)\n"
            "    except OSError:\n"
            "        os._exit(97)\n"
            "    os.execv('/usr/bin/true', ['true'])\n"
            "child.close()\n"
            "parent.settimeout(20)\n"
            "print(parent.recv(5).decode())\n"
            "parent.sendall(b'go')\n"
            "_, st = os.waitpid(pid, 0)\n"
            "print(os.waitstatus_to_exitcode(st))\n"
        )
        # 20 s: the child's recv does not yet fail with EDEADLK either (the class audit of waits on a frozen parent).
        result = bash(f"python3 -c \"{code}\"", timeout=20)
        self.assertEqual(result.stdout.strip(), b"ready\n0", result.stderr)


if __name__ == "__main__":
    unittest.main()
