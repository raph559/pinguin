import errno
import os
import stat
import threading
import time
import unittest

from native_helpers import BUILD, ROOT, TempRoot, bash, build, run_guest

# PINGUIN_NATIVE_FAMILY=1 (core/family.c): processes forked without exec run side by side instead of in reply turns.
FAMILY = os.environ.get("PINGUIN_NATIVE_FAMILY") == "1"


class BashTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build()

    def assert_turns(self, result, *logs):
        """What the reply-turn model logs: a parent frozen while its fork child borrows its memory. A family has no
        turns; its members run side by side, so the family's own guarantees are checked instead: no deadlock reported,
        every system call made holding the process's memory, and the family ended once the others had gone."""
        if not FAMILY:
            for log in logs:
                self.assertIn(log, result.stderr)
            return
        self.assertNotIn(b"deadlock", result.stderr)
        self.assertNotIn(b"without holding its memory", result.stderr)
        self.assertIn(b"PINGUIN family: pid", result.stderr)
        self.assertIn(b"alone again after", result.stderr)

    def check(self, script, expected, returncode=0, timeout=300):
        result = bash(script, timeout=timeout)
        self.assertEqual(result.stdout, expected, result.stderr)
        self.assertEqual(result.returncode, returncode, result.stderr)
        return result

    def test_the_host_adds_to_the_guest_environment(self):
        # The app passes only the host's PINGUIN_NATIVE_ variables to the engine, so FEX's options (FEX_SPINPAUSEWAIT=0)
        # could not be changed on a device without a build. PINGUIN_NATIVE_FEX_ENV="KEY=VALUE;..." adds them to the
        # first program's environment, replacing the same keys, and children inherit them.
        result = run_guest(["/bin/sh", "-c", "echo \"$FEX_SPINPAUSEWAIT $HOME $KEEP\"; sh -c 'echo child $FEX_SPINPAUSEWAIT'"],
                           env=["HOME=/home/old", "KEEP=kept"],
                           host_env={"PINGUIN_NATIVE_FEX_ENV": "FEX_SPINPAUSEWAIT=0;HOME=/home/new;;not-a-pair"})
        self.assertEqual(result.stdout, b"0 /home/new kept\nchild 0\n", result.stderr)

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

    def test_a_fifo_reader_sees_a_writer_that_already_closed(self):
        # A reader blocked in open() looked for a writer every 5 ms. On GitHub's arm64 runners, `echo hi > fifo` opened,
        # wrote and closed in between, and cat waited until the deadlock check failed its open. A writer thread that
        # does the same in a few microseconds missed it at every round under qemu.
        root = TempRoot()
        try:
            target = root.path / "fifoopen"
            target.write_bytes((BUILD / "guest/fifoopen").read_bytes())
            target.chmod(0o755)
            result = run_guest(["/fifoopen"], root=root.path, timeout=120)
        finally:
            root.cleanup()
        self.assertEqual(result.stdout, b"fifoopen: 5 rounds\n", result.stderr[-2000:])
        self.assertEqual(result.returncode, 0, result.stderr[-2000:])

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
        # The background group is a forked bash that never execs, so its parent stays frozen and cannot write. In a
        # family the parent writes while the group reads, as on Linux.
        started = time.monotonic()
        script = 'rm -f /tmp/g; mkfifo /tmp/g; { read line < /tmp/g; echo "$line"; } & echo hi > /tmp/g; wait; rm -f /tmp/g'
        result = bash(script, timeout=60)
        self.assertLess(time.monotonic() - started, 30)
        if FAMILY:
            self.assertEqual((result.returncode, result.stdout), (0, b"hi\n"), result.stderr)
            self.assert_turns(result)
            return
        self.assertIn(b"PINGUIN fork deadlock", result.stderr)

    def test_fork_pipe_deadlock_fails_fast(self):
        # Crash handlers (such as .NET createdump) fork and read a sync byte from a pipe whose only writer is the
        # frozen parent; Pinguin fails the read with EDEADLK immediately instead of stalling 2 seconds. In a family the
        # parent is not frozen: it writes the byte a moment later, as a crash handler's parent does, and reaps the
        # child.
        if FAMILY:
            code = (
                "import os, time\n"
                "r, w = os.pipe()\n"
                "t0 = time.monotonic()\n"
                "pid = os.fork()\n"
                "if pid == 0:\n"
                "    os.close(w)\n"
                "    os._exit(0 if os.read(r, 1) == b'x' else 99)\n"
                "os.close(r)\n"
                "time.sleep(0.3)\n"
                "os.write(w, b'x')\n"
                "_, st = os.waitpid(pid, 0)\n"
                "print(os.waitstatus_to_exitcode(st), time.monotonic() - t0 < 5)\n"
            )
            result = bash(f"python3 -c \"{code}\"", timeout=60)
            self.assertEqual((result.returncode, result.stdout.strip()), (0, b"0 True"), result.stderr)
            self.assert_turns(result)
            return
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
        # EDEADLK after 2 s, as a wait on a pipe does, and the parent goes on once the child has gone. In a family the
        # child's wait is a wait like any (nothing may ever connect, as on Linux): a stop from its parent ends it, and
        # the parent reaps it.
        if FAMILY:
            code = (
                "import os, select, signal, socket, time\n"
                "s = socket.socket()\n"
                "s.bind(('127.0.0.1', 0))\n"
                "s.listen()\n"
                "pid = os.fork()\n"
                "if pid == 0:\n"
                "    watch = select.poll()\n"
                "    watch.register(s, select.POLLIN)\n"
                "    watch.poll()\n"
                "    os._exit(99)\n"
                "time.sleep(0.5)\n"
                "t0 = time.monotonic()\n"
                "os.kill(pid, signal.SIGTERM)\n"
                "_, st = os.waitpid(pid, 0)\n"
                "print(os.waitstatus_to_exitcode(st), time.monotonic() - t0 < 5)\n"
            )
            result = bash(f"python3 -c \"{code}\"", timeout=60)
            self.assertEqual((result.returncode, result.stdout.strip()), (0, b"-15 True"), result.stderr)
            self.assert_turns(result)
            return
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
        self.assert_turns(result, b"PINGUIN fork deadlock")

    def test_chromium_style_launcher_handshakes_before_exec(self):
        # Chromium and CEF (Garry's Mod's Awesomium menu), and launchers like them: the child of a fork talks to its
        # parent over a socketpair, the parent answers, and only then does the child exec.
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
        result = bash(f"python3 -c \"{code}\"", timeout=20)
        self.assertEqual(result.stdout.strip(), b"ready\n0", result.stderr)

    def test_socketpair_read_when_the_parent_only_waits(self):
        if FAMILY:  # a wait like any (as on Linux): its parent's stop ends it, and the parent reaps the child
            code = (
                "import os, signal, socket, time\n"
                "parent, child = socket.socketpair()\n"
                "pid = os.fork()\n"
                "if pid == 0:\n"
                "    parent.close()\n"
                "    child.recv(1)\n"
                "    os._exit(98)\n"
                "child.close()\n"
                "time.sleep(0.5)\n"
                "os.kill(pid, signal.SIGTERM)\n"
                "print(os.waitstatus_to_exitcode(os.waitpid(pid, 0)[1]))\n"
            )
            self.assert_turns(self.check(f"python3 -c \"{code}\"", b"-15\n", timeout=30))
            return
        code = (
            "import errno, os, socket\n"
            "parent, child = socket.socketpair()\n"
            "pid = os.fork()\n"
            "if pid == 0:\n"
            "    parent.close()\n"
            "    try:\n"
            "        child.recv(1)\n"
            "    except OSError as exc:\n"
            "        os._exit(42 if exc.errno == errno.EDEADLK else 99)\n"
            "    os._exit(98)\n"
            "child.close()\n"
            "print(os.waitstatus_to_exitcode(os.waitpid(pid, 0)[1]))\n"
        )
        self.check(f"python3 -c \"{code}\"", b"42\n", timeout=30)

    def test_child_only_poll_does_not_resume_the_parent(self):
        code = (
            "import os, select\n"
            "pid = os.fork()\n"
            "if pid == 0:\n"
            "    r, w = os.pipe()\n"
            "    poll = select.poll()\n"
            "    poll.register(r, select.POLLIN)\n"
            "    os._exit(1 if poll.poll(25) else 0)\n"
            "print(os.waitpid(pid, 0)[1])\n"
        )
        result = self.check(f"python3 -c \"{code}\"", b"0\n", timeout=30)
        self.assertNotIn(b"lets parent", result.stderr)

    def test_fork_reply_passes_a_descriptor_then_closes_the_socket(self):
        code = (
            "import array, os, socket\n"
            "parent, child = socket.socketpair()\n"
            "pid = os.fork()\n"
            "if pid == 0:\n"
            "    parent.close()\n"
            "    data, control, _, _ = child.recvmsg(1, socket.CMSG_SPACE(4))\n"
            "    fd = array.array('i', control[0][2])[0]\n"
            "    assert data == b'x' and os.read(fd, 1) == b'y'\n"
            "    assert child.recv(1) == b''\n"
            "    os._exit(0)\n"
            "child.close()\n"
            "fd = os.memfd_create('reply')\n"
            "os.write(fd, b'y')\n"
            "os.lseek(fd, 0, 0)\n"
            "parent.sendmsg([b'x'], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array('i', [fd]))])\n"
            "parent.close()\n"
            "print(os.waitpid(pid, 0)[1])\n"
        )
        self.check(f"python3 -c \"{code}\"", b"0\n", timeout=30)

    def test_repeated_fork_replies_keep_private_and_shared_pages_separate(self):
        code = (
            "import mmap, os, select, socket\n"
            "data = mmap.mmap(-1, 8 << 20, flags=mmap.MAP_PRIVATE)\n"
            "shared = mmap.mmap(-1, 16384, flags=mmap.MAP_SHARED)\n"
            "data[0] = 9\n"
            "parent, child = socket.socketpair()\n"
            "idle_r, idle_w = os.pipe()\n"
            "pid = os.fork()\n"
            "if pid == 0:\n"
            "    parent.close()\n"
            "    data[0] = data[40960] = 11\n"
            "    for turn in range(4):\n"
            "        shared[0] = 41\n"
            "        child.sendall(b'x')\n"
            "        if turn == 0:\n"
            "            assert select.select([idle_r, child], [], [], 5)[0] == [child]\n"
            "        if turn == 1:\n"
            "            poll = select.poll()\n"
            "            poll.register(child, select.POLLIN)\n"
            "            poll.register(idle_r, select.POLLIN)\n"
            "            assert poll.poll(5000)\n"
            "        if turn == 2:\n"
            "            with select.epoll() as ep:\n"
            "                ep.register(child, select.EPOLLIN)\n"
            "                ep.register(idle_r, select.EPOLLIN)\n"
            "                assert ep.poll(5)\n"
            "        assert child.recv(1) == b'y'\n"
            "        assert shared[0] == 42 and data[0] == data[40960] == 11 and data[65536] == 0\n"
            "    os._exit(0)\n"
            "child.close()\n"
            "for turn in range(4):\n"
            "    assert parent.recv(1) == b'x'\n"
            "    assert shared[0] == 41 and data[40960] == 0 and data[0] == 9 + turn\n"
            "    shared[0] = 42\n"
            "    data[0] += 1\n"
            "    data[65536] = 33\n"
            "    parent.sendall(b'y')\n"
            "_, st = os.waitpid(pid, 0)\n"
            "assert st == 0 and data[0] == 13 and data[40960] == 0 and data[65536] == 33\n"
            "print('ok')\n"
        )
        self.check(f"python3 -c \"{code}\"", b"ok\n", timeout=30)

    def test_parent_polls_an_independent_stream_between_fork_replies(self):
        # A window client synchronizes with a server after answering its
        # worker once. The second request is already in the worker socket.
        code = """
import mmap, os, select, socket
client, server = socket.socketpair()
server.set_inheritable(True)
service = os.fork()
if not service:
    fd = server.fileno()
    script = (f'read -r -n1 <&{fd} && sleep 3 && printf s >&{fd}'
              f' && read -r -n1 <&{fd} && sleep 0.2')
    os.execv('/usr/bin/bash', ['bash', '-c', script])
server.close()
poll = select.poll()
poll.register(client, select.POLLIN)
page = mmap.mmap(-1, 65536, flags=mmap.MAP_PRIVATE)
page[0] = 11
parent, child = socket.socketpair()
worker = os.fork()
if not worker:
    parent.close()
    client.close()
    page[0] = 22
    for request in (b'a', b'b'):
        child.sendall(request)
        assert child.recv(1) == request and page[0] == 22
    os._exit(0)
child.close()
assert parent.recv(1) == b'a' and page[0] == 11
page[0] = 33
parent.sendall(b'a')
client.sendall(b'?')
assert poll.poll() and client.recv(1) == b's'
client.sendall(b'q')
assert poll.poll() and client.recv(1) == b''
assert parent.recv(1) == b'b' and page[0] == 33
parent.sendall(b'b')
assert os.waitpid(worker, 0) == (worker, 0) and page[0] == 33
assert parent.recv(1) == b''
assert os.waitpid(service, 0) == (service, 0)
"""
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=30)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assert_turns(result, b"run for a reply")
        self.assertNotIn(b"fork deadlock", result.stderr)

    def test_signal_releases_a_worker_while_its_parent_polls_a_server(self):
        # The server cannot answer until the worker has handled SIGTERM
        # and closed the last writer. Neither side should need a timeout.
        code = """
import os, select, signal, socket
client, server = socket.socketpair()
r, w = os.pipe()
for fd in (server.fileno(), r):
    os.set_inheritable(fd, True)
service = os.fork()
if not service:
    fd = server.fileno()
    script = (f'read -r pid <&{fd} && sleep 0.2 && kill -TERM $pid || exit 1; '
              f'read -r -n1 <&{r} || printf z >&{fd}')
    os.execv('/usr/bin/bash', ['bash', '-c', script])
server.close()
os.close(r)
parent, child = socket.socketpair()
worker = os.fork()
if not worker:
    parent.close()
    child.recv(1)
    os._exit(2)
child.close()
os.close(w)
client.sendall(str(worker).encode() + bytes([10]))
assert select.select([client], [], [])[0] and client.recv(1) == b'z'
assert os.waitstatus_to_exitcode(os.waitpid(worker, 0)[1]) == -signal.SIGTERM
assert os.waitpid(service, 0) == (service, 0)
"""
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=30)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn(b"fork deadlock", result.stderr)

    # A worker waits on its launcher's socket while the launcher opens a server connection: a 12-byte request, then a
    # long reply after three seconds (an X11 client's setup). With SIB, a sibling the launcher starts meanwhile wakes
    # the worker once the launcher has its reply; without, the launcher answers the worker itself. CHILD is how the
    # worker waits (poll, epoll, select), PARENT how the launcher waits for its server (poll on the stream alone or
    # with another fd, or a blocking recv). Pages at 16 KiB offsets and one inside a 16 KiB page must stay private to
    # each of the three images.
    SERVER_CHAIN = """
import mmap, os, select, socket
client, server = socket.socketpair()
server.set_inheritable(True)
service = os.fork()
if not service:
    fd = server.fileno()
    reply = '' if CLOSE else f' && printf %05476d 1 >&{fd} && read -r -N1 <&{fd} && printf ok >&{fd}'
    os.execv('/usr/bin/bash', ['bash', '-c', f'read -r -N12 <&{fd} && sleep {PAUSE}' + reply])
server.close()
page = mmap.mmap(-1, 1 << 20, flags=mmap.MAP_PRIVATE)
page[0] = 10
page[40960] = 5
worker, sender = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
other = os.eventfd(0)
sender.set_inheritable(True)
first = os.fork()
if not first:
    if SIB:
        sender.close()
    client.close()
    page[0] = page[49152] = page[40960] = 11
    if CHILD == 'select':
        assert select.select([worker, other], [], [])[0]
    else:
        poll = select.epoll() if CHILD == 'epoll' else select.poll()
        poll.register(worker, select.POLLIN)
        poll.register(other, select.POLLIN)
        if not SIB:
            assert poll.poll(1.5 if CHILD == 'epoll' else 1500) == []
        assert poll.poll()
    assert worker.recvmsg(1)[0] == b'y'
    assert page[0] == page[49152] == page[40960] == 11 and page[131072] == page[262144] == 0
    os._exit(0)
worker.close()
os.close(other)
assert page[0] == 10 and page[49152] == 0 and page[40960] == 5
page[0] = page[131072] = 12
if SIB:
    control, child = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    child.set_inheritable(True)
    second = os.fork()
    if not second:
        assert page[0] == page[131072] == 12 and page[49152] == 0
        page[0] = page[49152] = page[131072] = 13
        fd = child.fileno()
        script = f'read -r -N1 <&{fd} && printf wait >&{fd} && read -r -N1 <&{fd} && printf y >&{sender.fileno()}'
        os.execv('/usr/bin/bash', ['bash', '-c', script])
    child.close()
    sender.close()
    control.send(b'activate')
assert page[0] == page[131072] == 12 and page[49152] == 0 and page[40960] == 5
page[0] = 14
poll = select.poll()
if PARENT == 'poll2':
    poll.register(os.eventfd(0), select.POLLIN)
poll.register(client, select.POLLIN)
client.sendall(b'x' * 12)
assert PARENT == 'recv' or poll.poll()
if CLOSE:
    assert client.recv(5476) == b''
else:
    assert client.recv(5476, socket.MSG_WAITALL) == b'0' * 5475 + b'1'
    page[262144] = 15
    client.sendall(b'q')
    assert (PARENT == 'recv' or poll.poll()) and client.recv(2, socket.MSG_WAITALL) == b'ok'
if SIB:
    assert control.recvmsg(4)[0] == b'wait'
    control.send(b'g')
else:
    sender.send(b'y')
assert os.waitpid(first, 0) == (first, 0)
if SIB:
    assert os.waitpid(second, 0) == (second, 0)
assert os.waitpid(service, 0) == (service, 0)
assert page[0] == 14 and page[49152] == 0 and page[131072] == 12 and page[40960] == 5
assert page[262144] == (0 if CLOSE else 15)
print('chain ok')
"""

    def server_chain(self, sib, close, child="poll", parent="poll", pause=3):
        code = f"SIB, CLOSE, CHILD, PARENT, PAUSE = {sib}, {close}, {child!r}, {parent!r}, {pause}\n" + self.SERVER_CHAIN
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=60)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, b"chain ok\n", result.stderr)
        self.assert_turns(result, b"run for a reply")
        self.assertNotIn(b"fork deadlock", result.stderr)
        return result

    def test_polling_worker_waits_while_its_launcher_opens_a_server_connection(self):
        result = self.server_chain(sib=True, close=False)
        self.assert_turns(result, b"can receive from pid")

    def test_polling_worker_waits_for_its_launchers_slow_server(self):
        # Only the launcher can wake the worker, after a round trip longer than the two-second deadlock check. The
        # worker's timed 1.5 s poll comes first, so its untimed wait reaches that deadline 3.5 s after the launcher's
        # request: with the server's 3 s pause, GitHub's arm64 runners answered before it (the whole test in 3.1 s).
        result = self.server_chain(sib=False, close=False, pause=5)
        self.assert_turns(result, b"expects a reply from pid")

    def test_polling_worker_waits_while_the_launchers_server_closes(self):
        self.server_chain(sib=True, close=True)

    def test_epoll_worker_waits_while_its_launcher_reads_a_server_reply(self):
        self.server_chain(sib=True, close=False, child="epoll", parent="recv")

    def test_select_worker_waits_while_its_launcher_polls_a_server_and_another_fd(self):
        self.server_chain(sib=True, close=False, child="select", parent="poll2")

    # A launcher changes its memory during its worker's reply turn, then activates the sibling that wakes the worker.
    # The worker keeps every byte and page it had; the launcher keeps what it changed; what it unmapped is free once
    # the worker is gone.
    MEMORY_TURN = """
import ctypes, os, select, socket
libc = ctypes.CDLL(None, use_errno=True)
libc.mmap.restype = ctypes.c_void_p
libc.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_long]
libc.munmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
libc.mprotect.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int]
libc.mremap.restype = ctypes.c_void_p
libc.mremap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_size_t, ctypes.c_int]
MB = 1 << 20
def anon(size, at=None, flags=0):
    a = libc.mmap(at, size, 3, 0x22 | flags, -1, 0)
    assert a and a != ctypes.c_void_p(-1).value
    return a
def peek(a, off=0): return ctypes.c_ubyte.from_address(a + off).value
def poke(a, v, off=0): ctypes.c_ubyte.from_address(a + off).value = v
heap, moving = anon(4 * MB), anon(4 * MB)
for a in (heap, moving):
    for off in (0, MB, MB + 4096, 3 * MB): poke(a, 10, off)
worker, sender = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
other = os.eventfd(0)
sender.set_inheritable(True)
first = os.fork()
if not first:
    sender.close()
    for a in (heap, moving):
        for off in (0, MB, MB + 4096, 3 * MB): poke(a, 11, off)
    p = select.poll(); p.register(worker, select.POLLIN); p.register(other, select.POLLIN)
    assert p.poll() and worker.recvmsg(1)[0] == b'y'
    assert all(peek(a, off) == 11 for a in (heap, moving) for off in (0, MB, MB + 4096, 3 * MB))
    os._exit(0)
worker.close()
os.close(other)
control, child = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
child.set_inheritable(True)
second = os.fork()
if not second:
    fd = child.fileno()
    os.execv('/usr/bin/bash', ['bash', '-c', f'read -r -N1 <&{fd} && printf y >&{sender.fileno()}'])
child.close()
sender.close()
assert libc.munmap(heap + 2 * MB, MB) == 0 and libc.munmap(heap + MB + 4096, 4096) == 0
fresh = anon(2 * MB)
poke(fresh, 33, MB)
moved = libc.mremap(moving, 4 * MB, 8 * MB, 1)
assert moved and moved != ctypes.c_void_p(-1).value and peek(moved, 3 * MB) == 10
poke(moved, 44, 7 * MB)
control.send(b'g')
assert os.waitpid(first, 0) == (first, 0) and os.waitpid(second, 0) == (second, 0)
assert peek(heap) == peek(heap, MB) == peek(heap, 3 * MB) == 10 and peek(fresh, MB) == 33
assert peek(moved) == peek(moved, MB) == 10 and peek(moved, 7 * MB) == 44
again = anon(MB, heap + 2 * MB, 0x100000)
assert again == heap + 2 * MB and peek(again) == 0
print('turn ok')
"""

    def test_launcher_changes_its_memory_during_a_reply_turn(self):
        result = run_guest(["/usr/bin/python3", "-c", self.MEMORY_TURN], timeout=60)
        self.assertEqual(result.stdout, b"turn ok\n", result.stderr)
        self.assertNotIn(b"waits for child before", result.stderr)

    def test_launcher_waits_before_replacing_or_protecting_borrowed_memory(self):
        # The worker still uses those pages: the turn ends for good, the worker finishes alone, and each side keeps
        # its own bytes and access.
        code = """
import ctypes, os, select, socket
libc = ctypes.CDLL(None, use_errno=True)
libc.mmap.restype = ctypes.c_void_p
libc.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_long]
libc.munmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
libc.mprotect.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int]
MB = 1 << 20
a, b = libc.mmap(None, 2 * MB, 3, 0x22, -1, 0), libc.mmap(None, 2 * MB, 3, 0x22, -1, 0)
def peek(at, off=0): return ctypes.c_ubyte.from_address(at + off).value
def poke(at, v, off=0): ctypes.c_ubyte.from_address(at + off).value = v
for at in (a, b): poke(at, 10); poke(at, 10, MB)
parent, child = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
pid = os.fork()
if not pid:
    parent.close()
    for at in (a, b): poke(at, 11); poke(at, 11, MB)
    p = select.poll(); p.register(child, select.POLLIN)
    p.poll(1500)
    os._exit(0 if all(peek(at, off) == 11 for at in (a, b) for off in (0, MB)) else 3)
child.close()
assert libc.munmap(a, 2 * MB) == 0
assert libc.mmap(a, 2 * MB, 3, 0x32, -1, 0) == a and peek(a) == 0
poke(a, 77)
assert libc.mprotect(b, MB, 1) == 0 and peek(b) == 10
assert os.waitpid(pid, 0) == (pid, 0)
assert peek(a) == 77 and peek(b) == 10 and peek(b, MB) == 10
print('ok')
"""
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=60)
        self.assertEqual(result.stdout, b"ok\n", result.stderr)
        self.assert_turns(result, b"waits for child before mapping over memory it uses")

    # A launcher starts a thread during its worker's reply turn (OP), with or without a thread it already had at fork
    # (PRE), then activates the sibling that wakes the worker; or it sleeps first.
    THREAD_TURN = """
import os, select, socket, threading, time
# OP: the launcher starts a thread during its worker's reply turn. 'reply': the thread activates the sibling that wakes
# the worker, and the launcher joins it. 'background': the thread only sleeps; the launcher replies itself.
# 'sleep': no thread, the launcher sleeps first. 'relay': the thread asks the sibling, waits for its answer and wakes
# the worker itself. 'nap': the thread sleeps, then wakes the worker. 'wait': as 'reply', but the launcher waits for
# the worker at once. 'io': as 'reply', after a long read of its own. PRE: the launcher already has a thread at fork,
# parked meanwhile.
page = bytearray(bytes([10]) * 65536)
held = threading.Event()
if PRE:
    pre = threading.Thread(target=held.wait); pre.start()
worker, sender = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
other = os.eventfd(0)
sender.set_inheritable(True)
first = os.fork()
if not first:
    sender.close()
    page[0] = 11
    p = select.poll(); p.register(worker, select.POLLIN); p.register(other, select.POLLIN)
    assert p.poll() and worker.recvmsg(1)[0] == b'y'
    os._exit(0 if page[0] == 11 else 3)
worker.close()
os.close(other)
control, child = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
child.set_inheritable(True)
second = os.fork()
if not second:
    fd = child.fileno()
    command = {'relay': f'read -r -N1 <&{fd} && sleep 0.3 && printf y >&{fd}', 'nap': f'read -r -N1 <&{fd}'}
    os.execv('/usr/bin/bash', ['bash', '-c', command.get(OP, f'read -r -N1 <&{fd} && printf y >&{sender.fileno()}')])
child.close()
if OP not in ('relay', 'nap'):
    sender.close()
assert page[0] == 10
done = []
def reply():
    page[1] = 22
    control.send(b'g')
    done.append(1)
def io():
    started = time.monotonic()
    fd = os.open('/dev/urandom', os.O_RDONLY)
    assert len(os.read(fd, 128 << 20)) > 0
    os.close(fd)
    done.append(time.monotonic() - started)
    page[1] = 22
    control.send(b'g')
def background():
    time.sleep(0.3)
    page[2] = 33
    done.append(2)
def relay():
    control.send(b'g')
    assert control.recv(1) == b'y'
    page[3] = 44
    sender.send(b'y')
    done.append(4)
def nap():
    time.sleep(0.3)
    page[3] = 55
    sender.send(b'y')
    control.send(b'g')
    done.append(5)
t = threading.Thread(target={'reply': reply, 'wait': reply, 'io': io, 'relay': relay, 'nap': nap}.get(OP, background))
if OP == 'sleep':
    time.sleep(0.3)
    control.send(b'g')
    done.append(3)
else:
    t.start()
if OP in ('reply', 'io', 'relay', 'nap'):
    t.join()
elif OP == 'background':
    control.send(b'g')
assert os.waitpid(first, 0) == (first, 0) and os.waitpid(second, 0) == (second, 0)
if OP != 'sleep':
    t.join()
held.set()
assert page[0] == 10 and done and (page[2] == 33 if OP == 'background' else True)
assert page[1] == (22 if OP in ('reply', 'wait', 'io') else 10) and page[3] == {'relay': 44, 'nap': 55}.get(OP, 10)
assert OP != 'io' or done[0] > 0.02, done  # the read took long enough to count
print('thread turn ok')
"""

    # A worker asks its launcher five times, each wait a turn; the thread the launcher starts in the first turn (OP)
    # runs only in the launcher's turns and never touches the worker's copy of memory.
    THREAD_TURNS = """
import ctypes, mmap, os, socket, threading, time
# A worker asks its launcher five times; each wait gives the launcher a turn. In the first turn the launcher starts a
# thread (OP), which must run only in the launcher's turns and never touch the worker's copy of memory.
libc = ctypes.CDLL(None, use_errno=True)
libc.mmap.restype = ctypes.c_void_p
libc.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_long]
libc.munmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
ROUNDS = 5
page = mmap.mmap(-1, 1 << 20, flags=mmap.MAP_PRIVATE)
region = libc.mmap(None, 1 << 20, 3, 0x22, -1, 0)
def peek(off=0): return ctypes.c_ubyte.from_address(region + off).value
def poke(v, off=0): ctypes.c_ubyte.from_address(region + off).value = v
page[0] = page[65536] = 10
page[3] = 30
poke(10)
held = threading.Event()
if PRE:
    pre = threading.Thread(target=held.wait); pre.start()
parent, child = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
pid = os.fork()
if not pid:
    parent.close()
    page[0] = page[65536] = 11
    page[3] = 31
    poke(11)
    for i in range(ROUNDS):
        child.send(b'r')
        assert child.recv(1) == b'a'
        assert page[0] == page[65536] == 11 and page[3] == 31 and peek() == 11, (i, page[0], page[65536], page[3], peek())
    os._exit(0)
child.close()
stop, seen = [], []
def loop():  # a private page written in a tight loop, on every turn the thread gets
    n = 0
    while not stop:
        page[0] = page[65536] = 20 + n % 100
        n += 1
def mm():  # a region the worker still uses goes, a new one comes
    assert libc.munmap(region, 1 << 20) == 0
    fresh = libc.mmap(None, 1 << 20, 3, 0x22, -1, 0)
    ctypes.c_ubyte.from_address(fresh).value = 55
    seen.append(fresh)
def forker():  # a process started from a thread of the turn waits for the worker; ctypes leaves the GIL free meanwhile
    spawned = ctypes.c_int()
    argv = (ctypes.c_char_p * 2)(b'true', None)
    assert libc.posix_spawn(ctypes.byref(spawned), b'/usr/bin/true', None, None, argv, None) == 0
    seen.append(os.waitpid(spawned.value, 0)[1])
def outlive():  # runs across turns and after the worker is gone, always on the launcher's bytes
    while page[4] != 50:
        if page[3] != 30:
            seen.append(page[3])
        time.sleep(0.01)
    seen.append('released')
t = None
for i in range(ROUNDS):
    assert parent.recv(1) == b'r'
    if i == 0 and OP != 'none':
        t = threading.Thread(target={'loop': loop, 'mm': mm, 'fork': forker, 'exit': lambda: page.__setitem__(1, 44),
                                     'outlive': outlive, 'sibling': loop}[OP])
        t.start()
        if OP == 'sibling':  # a second child on its own snapshot: the launcher's bytes; the thread stops while it runs
            s = os.fork()
            if not s:
                ok = page[3] == 30
                page[0] = page[65536] = 5
                page[3] = 77
                time.sleep(0.2)
                os._exit(0 if ok and page[0] == page[65536] == 5 and page[3] == 77 else 9)
            assert os.waitpid(s, 0) == (s, 0)
        if OP in ('mm', 'exit'):
            t.join()
    parent.send(b'a')
assert os.waitpid(pid, 0) == (pid, 0)
page[4] = 50
stop.append(1)
if t:
    t.join()
held.set()
if OP in ('loop', 'sibling'):
    assert 20 <= page[0] < 120 and page[0] == page[65536]
if OP == 'mm':
    assert ctypes.c_ubyte.from_address(seen[0]).value == 55
if OP == 'fork':
    assert seen == [0], seen
if OP == 'exit':
    assert page[1] == 44
if OP == 'outlive':
    assert seen == ['released'], seen
assert page[3] == 30
print('thread turn ok')
"""

    def thread_turn(self, script, op, pre=False):
        code = f"OP, PRE = {op!r}, {pre}\n" + script
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=60)
        self.assertEqual(result.stdout, b"thread turn ok\n", result.stderr)
        self.assertNotIn(b"fork deadlock", result.stderr)
        return result

    def test_a_thread_started_in_a_reply_turn_answers(self):
        # Garry's Mod's launcher has threads at fork and starts its IO thread in the turn; that thread answers.
        result = self.thread_turn(self.THREAD_TURN, "reply", pre=True)
        self.assertNotIn(b"waits for child before", result.stderr)

    def test_a_thread_started_in_a_reply_turn_runs_beside_the_answer(self):
        self.thread_turn(self.THREAD_TURN, "background")

    def test_a_launcher_sleeps_before_its_reply(self):
        # The child gets the turn while the launcher sleeps and lends it back when the sleep ends.
        self.thread_turn(self.THREAD_TURN, "sleep")

    def test_a_turn_thread_waits_before_it_answers(self):
        # A launcher's IO thread asks another program, or pauses, and only then answers the worker. It is parked
        # meanwhile; the worker gives the turn back when the program replies or the pause ends.
        for op, pre in (("relay", False), ("relay", True), ("nap", False)):
            with self.subTest(op=op, pre=pre):
                self.thread_turn(self.THREAD_TURN, op, pre)

    def test_a_launcher_answered_by_its_server_in_a_turn_gets_the_turn_back(self):
        # A relay as in a launch test's cases: in its worker's reply turn, a program makes round trips with a server
        # while the worker waits on a socket a relay can write, and the relay waits for the program. When a reply came
        # while the parent noted the streams it waits on, it looked again, twice a turn at most; past that, the
        # readable stream was skipped, never looked at again, and the parent stayed frozen with the reply in hand while
        # the worker waited for the relay. PINGUIN_TEST_TURN_SCAN_US slows the scan so that each reply comes during
        # it: the third round trip hung before.
        code = """
import os, select, socket
ROUNDS = 5
mine, theirs = socket.socketpair()
server = os.fork()
if not server:
    mine.close()
    os.dup2(theirs.fileno(), 0)
    os.dup2(theirs.fileno(), 1)
    os.execv('/bin/bash', ['bash', '-c', 'while read -r -N1 c; do printf "%2596s" ""; done'])
theirs.close()
def round_trip():
    mine.send(b'q')
    got = 0
    while got < 2596:
        select.select([mine], [], [])
        got += len(mine.recv(4096))
round_trip()  # the server is up before the turns
packet = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
worker = os.fork()
if not worker:
    packet[0].close()
    waiting = select.poll()
    waiting.register(packet[1], select.POLLIN)
    waiting.poll()
    os._exit(0 if packet[1].recv(1) == b'y' else 2)
packet[1].close()
command = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
relay = os.fork()
if not relay:
    command[0].close()
    os.dup2(command[1].fileno(), 0)
    os.dup2(packet[0].fileno(), 1)
    os.execv('/bin/bash', ['bash', '-c', 'read -r -n1 c && test "$c" = x && printf y'])
command[1].close()
for k in range(ROUNDS):
    round_trip()
command[0].send(b'x')
assert os.waitpid(worker, 0) == (worker, 0)
assert os.waitpid(relay, 0) == (relay, 0)
mine.close()
assert os.waitpid(server, 0) == (server, 0)
print('turn relay ok', ROUNDS)
"""
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=120,
                           host_env={"PINGUIN_TEST_TURN_SCAN_US": "300000"})
        self.assertEqual(result.stdout, b"turn relay ok 5\n", result.stderr[-3000:])

    def test_a_launcher_whose_server_has_not_accepted_yet_gets_its_turn_back(self):
        # A launch test's 64-bit relay cases on GitHub's runners, 1 in 20: in its worker's reply turn, a program
        # connects to the X server, sends its 12-byte setup request and waits for the reply, while the worker waits on
        # a socket a relay can write (and an eventfd) and the relay waits for the program. When the program gave its
        # turn back before the X server had accepted the connection, no process held the other end: the stream was not
        # watched, and the program stayed frozen with the server's 2596 bytes ready. The server here accepts a
        # connection a second after it comes, so the program always waits before it is accepted.
        server = r"""
use Socket;
my $path = shift;
socket(my $l, PF_UNIX, SOCK_STREAM, 0) or die "socket: $!";
unlink $path;
bind($l, pack_sockaddr_un($path)) or die "bind: $!";
listen($l, 5) or die "listen: $!";
syswrite(STDOUT, "listening\n");
my $waiting = '';
vec($waiting, fileno($l), 1) = 1;
select(my $ready = $waiting, undef, undef, undef);
select(undef, undef, undef, 1);
accept(my $c, $l) or die "accept: $!";
my $got = '';
while (length($got) < 12) { sysread($c, $got, 12 - length($got), length($got)) or die "short request" }
syswrite($c, ' ' x 2596) == 2596 or die "reply: $!";
while (sysread($c, my $rest, 4096)) {}
"""
        code = """
import os, select, socket, sys
path = '/tmp/late-accept-%d' % os.getpid()
ready = os.pipe()
server = os.fork()
if not server:
    os.close(ready[0])
    os.dup2(ready[1], 1)
    os.execv('/usr/bin/perl', ['perl', '-e', sys.argv[1], path])
os.close(ready[1])
assert os.read(ready[0], 64) == b'listening\\n'
packet = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
worker = os.fork()
if not worker:
    packet[0].close()
    wake = os.eventfd(0)
    waiting = select.poll()
    waiting.register(packet[1], select.POLLIN)
    waiting.register(wake, select.POLLIN)
    waiting.poll()
    os._exit(0 if packet[1].recv(1) == b'y' else 2)
packet[1].close()
command = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
relay = os.fork()
if not relay:
    command[0].close()
    os.dup2(command[1].fileno(), 0)
    os.dup2(packet[0].fileno(), 1)
    os.execv('/bin/bash', ['bash', '-c', 'read -r -n1 c && test "$c" = x && printf y'])
command[1].close()
x = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
x.connect(path)
x.send(b'l' + bytes(11))
got = 0
while got < 2596:
    select.select([x], [], [])
    got += len(x.recv(4096))
command[0].send(b'x')
assert os.waitpid(worker, 0) == (worker, 0)
assert os.waitpid(relay, 0) == (relay, 0)
x.close()
assert os.waitpid(server, 0) == (server, 0)
os.unlink(path)
print('late accept ok', got)
"""
        result = run_guest(["/usr/bin/python3", "-c", code, server], timeout=120)
        self.assertEqual(result.stdout, b"late accept ok 2596\n", result.stderr[-3000:])

    def test_a_thread_from_before_the_fork_works_for_the_turn(self):
        # A thread the launcher had before the fork does work it needs before it can answer, as a GL driver's submit
        # thread does: the parent's threads run in its turns.
        code = """
import os, queue, socket, threading
jobs, results = queue.Queue(), queue.Queue()
def work():
    while True:
        j = jobs.get()
        if j is None:
            return
        results.put(j * 2)
w = threading.Thread(target=work)
w.start()
jobs.put(1)
assert results.get() == 2
child_end, sender = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
first = os.fork()
if not first:
    sender.close()
    os._exit(0 if child_end.recv(1) == b'y' else 3)
child_end.close()
jobs.put(21)
v = results.get(timeout=20)
sender.send(b'y')
assert os.waitpid(first, 0) == (first, 0)
jobs.put(None)
w.join()
print('pre worker ok', v)
"""
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=60)
        self.assertEqual(result.stdout, b"pre worker ok 42\n", result.stderr)
        self.assertNotIn(b"fork deadlock", result.stderr)

    def test_a_launcher_waits_for_its_worker_while_its_thread_answers(self):
        # The launcher starts the thread that answers, then waits for the worker at once (waitpid), as a launcher
        # reaping its helper does: the turn lasts while that thread can run.
        for pre in (False, True):
            with self.subTest(pre=pre):
                self.thread_turn(self.THREAD_TURN, "wait", pre)

    def test_a_turn_thread_works_before_it_answers(self):
        # A long call doing work of its own (a big read) is not a wait: the turn lasts through it.
        for pre in (False, True):
            with self.subTest(pre=pre):
                self.thread_turn(self.THREAD_TURN, "io", pre)

    def test_a_turn_thread_stops_while_a_second_child_runs(self):
        # The launcher forks another helper while a thread of the turn writes its memory: the helper runs on the
        # launcher's bytes, the thread stops meanwhile, and neither sees the other's writes.
        for pre in (False, True):
            with self.subTest(pre=pre):
                self.thread_turn(self.THREAD_TURNS, "sibling", pre)

    def test_a_turn_thread_never_writes_the_childs_memory(self):
        self.thread_turn(self.THREAD_TURNS, "loop", pre=True)

    def test_a_turn_thread_changes_memory_and_ends(self):
        for op in ("mm", "exit"):
            with self.subTest(op=op):
                self.thread_turn(self.THREAD_TURNS, op)

    def test_a_turn_thread_starts_a_process_and_outlives_the_child(self):
        # A process started from a thread of the turn waits for the worker to finish; a turn thread goes on after it.
        self.thread_turn(self.THREAD_TURNS, "fork")
        self.thread_turn(self.THREAD_TURNS, "outlive")

    def test_signal_ends_a_polling_worker_while_its_launcher_waits_for_a_server(self):
        code = """
import os, select, signal, socket
client, server = socket.socketpair()
server.set_inheritable(True)
service = os.fork()
if not service:
    fd = server.fileno()
    script = f'read -r pid <&{fd} && sleep 0.5 && kill -TERM $pid && sleep 0.5 && printf z >&{fd}'
    os.execv('/usr/bin/bash', ['bash', '-c', script])
server.close()
worker, sender = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
first = os.fork()
if not first:
    client.close()
    poll = select.poll()
    poll.register(worker, select.POLLIN)
    poll.poll()
    os._exit(2)
worker.close()
client.sendall(str(first).encode() + bytes([10]))
poll = select.poll()
poll.register(client, select.POLLIN)
assert poll.poll() and client.recv(1) == b'z'
assert os.waitstatus_to_exitcode(os.waitpid(first, 0)[1]) == -signal.SIGTERM
assert os.waitpid(service, 0) == (service, 0)
print('ok')
"""
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=30)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, b"ok\n", result.stderr)
        self.assertNotIn(b"fork deadlock", result.stderr)

    def test_fork_parent_waits_for_a_delayed_packet_before_pipe_reply(self):
        # A browser's reply can take longer than the two-second deadlock check.
        code = """
import os, socket
left, right = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
right.set_inheritable(True)
server = os.fork()
if not server:
    os.execv('/usr/bin/bash', ['bash', '-c', f'read -r -n1 <&{right.fileno()} && sleep 3 && printf z >&{right.fileno()}'])
right.close()
r,w = os.pipe()
pid = os.fork()
if not pid:
    os.close(w)
    os._exit(0 if os.read(r, 1) == b'z' else 2)
os.close(r)
left.send(b'x')
reply = left.recvmsg(1)[0]
os.write(w, reply)
assert os.waitpid(pid, 0)[1] == 0
assert os.waitpid(server, 0)[1] == 0
print('ok')
"""
        self.check(f'python3 -c "{code}"', b"ok\n", timeout=30)

    def test_fork_parent_releases_a_third_process_to_answer_recvmsg(self):
        # A launcher keeps the same control socket as its child. A separate process owns
        # the opposite end and cannot send the first packet until the launcher signals it.
        code = """
import os, socket
reader, writer = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
r, w = os.pipe()
for f in (r, writer.fileno()):
    os.set_inheritable(f, True)
server = os.fork()
if not server:
    os.execv('/usr/bin/bash', ['bash', '-c', f'read -r -n1 <&{r} && printf x >&{writer.fileno()}'])
os.close(r)
writer.close()
pid = os.fork()
if not pid:
    os.close(w)
    os._exit(0 if reader.recvmsg(1)[0] == b'x' else 2)
os.write(w, b'x')
assert os.waitpid(pid, 0)[1] == 0
assert os.waitpid(server, 0)[1] == 0
print('ok')
"""
        self.check(f'python3 -c "{code}"', b"ok\n", timeout=30)

    def test_launcher_starts_another_process_before_replying(self):
        # A long-lived helper waits for the launcher, which first forks and execs a sibling.
        # Check a page dirtied before fork and two initially sparse pages in all three images.
        code = """
import mmap, os, select, socket
page = mmap.mmap(-1, 8 << 20, flags=mmap.MAP_PRIVATE)
page[0] = 10
parent, child = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
first = os.fork()
if not first:
    parent.close()
    page[0] = page[49152] = 11
    with select.epoll() as ep:
        ep.register(child, select.EPOLLIN)
        assert ep.poll(15)
    assert child.recv(1) == b'b'
    assert page[0] == page[49152] == 11 and page[131072] == 0
    child.send(b'c')
    assert child.recv(1) == b'd'
    os._exit(0 if page[0] == 11 else 7)
child.close()
assert page[0] == 10 and page[49152] == 0
page[0] = page[131072] = 12
second = os.fork()
if not second:
    assert page[0] == page[131072] == 12 and page[49152] == 0
    page[0] = page[49152] = page[131072] = 13
    os.execv('/usr/bin/true', ['true'])
assert page[0] == page[131072] == 12 and page[49152] == 0
page[0] = 14
parent.send(b'b')
assert parent.recv(1) == b'c'
assert page[0] == 14
parent.send(b'd')
assert os.waitpid(first, 0)[1] == os.waitpid(second, 0)[1] == 0
assert page[0] == 14 and page[49152] == 0
print('ok')
"""
        result = self.check(f'python3 -c "{code}"', b"ok\n", timeout=60)
        self.assert_turns(result, b"before replying")

    def test_epoll_on_a_shared_stream_after_the_startup_pipe(self):
        # The launcher has to tell a third process that its child is ready.
        code = """
import os, select, socket
reader, writer = socket.socketpair()
r, w = os.pipe()
for fd in (r, writer.fileno()):
    os.set_inheritable(fd, True)
server = os.fork()
if not server:
    os.execv('/usr/bin/bash', ['bash', '-c', f'read -r -n1 <&{r} && printf y >&{writer.fileno()}'])
os.close(r)
writer.close()
ready, signal = os.pipe()
pid = os.fork()
if not pid:
    os.close(w)
    os.close(signal)
    assert os.read(ready, 1) == b'x'
    with select.epoll() as ep:
        ep.register(reader, select.EPOLLIN)
        assert ep.poll(15)
    os._exit(0 if reader.recv(1) == b'y' else 1)
os.close(ready)
os.write(signal, b'x')
os.write(w, b'g')
assert os.waitpid(pid, 0)[1] == 0
assert os.waitpid(server, 0)[1] == 0
print('ok')
"""
        self.check(f'python3 -c "{code}"', b"ok\n", timeout=60)

    def test_epoll_reply_with_a_second_child_thread(self):
        # The child starts a renderer thread after the startup pipe. Both threads
        # must see the child's memory when the parent answers on the socket.
        code = """
import mmap, os, select, socket, threading
data = mmap.mmap(-1, 1 << 20, flags=mmap.MAP_PRIVATE)
data[0] = 17
reader, writer = socket.socketpair()
r, w = os.pipe()
pid = os.fork()
if not pid:
    os.close(w)
    writer.close()
    data[0] = 18
    assert os.read(r, 1) == b'x'
    def receive():
        with select.epoll() as ep:
            ep.register(reader, select.EPOLLIN)
            for i in range(3):
                assert ep.poll()
                assert reader.recv(1) == bytes([i])
                assert data[0] == 18 and data[65536] == i
                data[65536] += 1
                reader.send(b'y')
    thread = threading.Thread(target=receive)
    thread.start()
    thread.join()
    os._exit(0 if data[0] == 18 and data[65536] == 3 else 3)
os.close(r)
reader.close()
os.write(w, b'x')
for i in range(3):
    assert data[0] == 17 + 10*i and data[65536] == 0
    data[0] += 10
    if i == 1:
        # Reaping this sibling must leave the renderer's pending reply intact.
        sibling = os.fork()
        if not sibling:
            data[0] = 128
            os._exit(0)
        assert os.waitpid(sibling, 0) == (sibling, 0) and data[0] == 37
    writer.send(bytes([i]))
    assert writer.recv(1) == b'y'
assert os.waitpid(pid, 0)[1] == 0
assert data[0] == 47 and data[65536] == 0
"""
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=45)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assert_turns(result, b"reply turn, parked threads 1")
        self.assertNotIn(b"fork deadlock", result.stderr)

    def test_renderer_waits_for_a_live_browser_after_the_launcher_reply(self):
        # A separate browser keeps the opposite endpoint. The launcher waits
        # in recvmsg while the renderer starts its compositor and workers.
        code = """
import mmap, os, select, socket, threading
renderer, browser = socket.socketpair()
control, ack = socket.socketpair()
for f in (browser, ack):
    f.set_inheritable(True)
server = os.fork()
if not server:
    os.execv('/usr/bin/bash', ['bash', '-c', f'read -r -n1 <&{browser.fileno()} && sleep 3 && printf z >&{browser.fileno()} && printf q >&{ack.fileno()}'])
browser.close()
ack.close()
data = mmap.mmap(-1, 1 << 20, flags=mmap.MAP_PRIVATE)
data[0] = 17
reader, writer = socket.socketpair()
r, w = os.pipe()
pid = os.fork()
if not pid:
    writer.close()
    control.close()
    os.close(w)
    data[0] = 18
    assert os.read(r, 1) == b'x'
    def receive():
        with select.epoll() as ep:
            ep.register(reader, select.EPOLLIN)
            assert ep.poll() and reader.recv(1) == b'y'
            stop = threading.Event()
            workers = [threading.Thread(target=stop.wait) for i in range(5)]
            for worker in workers: worker.start()
            try:
                ep.register(renderer, select.EPOLLIN)
                renderer.sendall(b'r')
                assert ep.poll() and renderer.recv(1) == b'z'
                assert data[0] == 18
                data[65536] = 42
            finally:
                stop.set()
                for worker in workers: worker.join()
    thread = threading.Thread(target=receive)
    thread.start()
    thread.join()
    os._exit(0 if data[65536] == 42 else 3)
reader.close()
os.close(r)
os.write(w, b'x')
data[0] = 19
writer.sendall(b'y')
assert control.recvmsg(1)[0] == b'q'
assert os.waitpid(pid, 0) == (pid, 0)
assert os.waitpid(server, 0) == (server, 0)
assert data[0] == 19 and data[65536] == 0
assert writer.recv(1) == b''
"""
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=60)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assert_turns(result, b"reply turn, parked threads 1", b"can receive from pid")
        self.assertNotIn(b"fork deadlock", result.stderr)

    def test_only_the_frozen_parent_can_answer_after_startup(self):
        # A live process on the same end of the socket cannot send us a reply.
        code = """
import errno, os, select, socket
reader, writer = socket.socketpair()
reader.set_inheritable(True)
other = os.fork()
if not other:
    os.execv('/usr/bin/bash', ['bash', '-c', f'read -r -n1 <&{reader.fileno()}'])
r, w = os.pipe()
pid = os.fork()
if not pid:
    writer.close()
    os.close(w)
    assert os.read(r, 1) == b'x'
    with select.epoll() as ep:
        ep.register(reader, select.EPOLLIN)
        try:
            ep.poll()
        except OSError as exc:
            os._exit(0 if exc.errno == errno.EDEADLK else 2)
        os._exit(3)
reader.close()
os.close(r)
os.write(w, b'x')
assert os.waitpid(pid, 0) == (pid, 0)
writer.sendall(b'y')
assert os.waitpid(other, 0) == (other, 0)
"""
        if FAMILY:
            # Side by side, the child's epoll wait is a wait like any: its parent's stop ends it, the parent reaps it,
            # then wakes the exec'd reader and reaps it too.
            code = code.replace("""        try:
            ep.poll()
        except OSError as exc:
            os._exit(0 if exc.errno == errno.EDEADLK else 2)
        os._exit(3)""", """        ep.poll()
        os._exit(3)""").replace("""os.write(w, b'x')
assert os.waitpid(pid, 0) == (pid, 0)""", """os.write(w, b'x')
import signal, time
time.sleep(0.5)
os.kill(pid, signal.SIGTERM)
assert os.waitpid(pid, 0) == (pid, signal.SIGTERM)""")
            self.assertIn("os.kill(pid, signal.SIGTERM)", code)
            self.assertNotIn("EDEADLK else 2", code)
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=45)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assert_turns(result, b"fork deadlock")
        self.assertNotIn(b"can receive from pid", result.stderr)

    def test_sibling_fork_reuses_unchanged_private_pages(self):
        # The first snapshot fits. A second full copy would exceed the margin.
        code = """
import mmap, os
heap = mmap.mmap(-1, 64 << 20, flags=mmap.MAP_PRIVATE)
for i in range(0, 32 << 20, 4096):
    heap[i] = 17
r, w = os.pipe()
first = os.fork()
if not first:
    os.close(w)
    heap[0] = 18
    assert os.read(r, 1) == b'y'
    assert heap[0] == 18 and heap[65536] == heap[1 << 20] == 17 and heap[-4096] == 0
    os._exit(0)
os.close(r)
heap[65536] = 19
for i in range(32 << 20, len(heap), 4096):
    heap[i] = 17
second = os.fork()
if not second:
    assert heap[0] == 17 and heap[65536] == 19 and heap[-4096] == 17
    heap[0] = heap[65536] = heap[-4096] = 20
    heap[1 << 20] = 21  # unchanged in the first two images, borrowed for this restore
    os._exit(0)
assert heap[0] == heap[1 << 20] == 17 and heap[65536] == 19 and heap[-4096] == 17
os.write(w, b'y')
assert os.waitpid(first, 0)[1] == os.waitpid(second, 0)[1] == 0
assert heap[0] == heap[1 << 20] == 17 and heap[65536] == 19 and heap[-4096] == 17
"""
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=60,
                           host_env={"PINGUIN_NATIVE_MEMORY_MB": "176", "PINGUIN_NATIVE_FILE_MEMORY": "0"})
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assert_turns(result, b"reuses")
        self.assertNotIn(b"fork refused", result.stderr)

    def test_refused_sibling_fork_preserves_the_pending_reply(self):
        # The first snapshot is sparse. Dirtying the rest puts the second one over budget.
        code = """
import errno, mmap, os
heap = mmap.mmap(-1, 64 << 20, flags=mmap.MAP_PRIVATE)
heap[0] = 4
r, w = os.pipe()
pid = os.fork()
if not pid:
    os.close(w)
    heap[0] = 5
    assert os.read(r, 1) == b'x'
    os._exit(0 if heap[0] == 5 and heap[1 << 20] == 0 else 8)
os.close(r)
for i in range(0, len(heap), 4096):
    heap[i] = 6
try:
    if not os.fork(): os._exit(9)
    raise AssertionError('second fork unexpectedly fit')
except OSError as exc:
    assert exc.errno == errno.ENOMEM
os.write(w, b'x')
assert os.waitpid(pid, 0)[1] == 0
assert heap[0] == heap[1 << 20] == 6
"""
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=60,
                           host_env={"PINGUIN_NATIVE_MEMORY_MB": "176", "PINGUIN_NATIVE_FILE_MEMORY": "0"})
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(b"fork refused", result.stderr)

    def test_fork_parent_discards_private_pages_before_reply(self):
        code = """
import mmap, os, socket
data = mmap.mmap(-1, 8 << 20, flags=mmap.MAP_PRIVATE)
data[4096] = 11
parent, child = socket.socketpair()
pid = os.fork()
if pid == 0:
    parent.close()
    data[4096] = data[65536] = 29
    for i in range(2):
        assert child.recvmsg(1)[0] == b'y'
        assert data[4096] == data[65536] == 29
    os._exit(0)
child.close()
for advice in (mmap.MADV_DONTNEED, mmap.MADV_FREE):
    data[0] = 7
    data[4096] = data[65536] = 12
    data.madvise(advice, 4096, 4096)
    data.madvise(advice, 65536, 16384)
    assert data[0] == 7 and data[4096] == data[65536] == 0
    parent.sendall(b'y')
assert os.waitpid(pid, 0)[1] == 0 and data[0] == 7 and data[4096] == data[65536] == 0
print('ok')
"""
        self.check(f'python3 -c "{code}"', b"ok\n", timeout=30)

    def test_fork_parent_kills_child_waiting_for_a_reply(self):
        code = """
import os, signal
r, w = os.pipe()
pid = os.fork()
if pid == 0:
    os.close(w)
    os.read(r, 1)
    os._exit(99)
os.close(r)
os.kill(pid, signal.SIGKILL)
assert os.waitstatus_to_exitcode(os.waitpid(pid, 0)[1]) == -signal.SIGKILL
print('ok')
"""
        result = self.check(f'python3 -c "{code}"', b"ok\n", timeout=30)
        self.assertNotIn(b"fork deadlock", result.stderr)

    def test_fork_reply_keeps_translated_code_private_until_signal_exit(self):
        # Execute different code at the same address on both sides, including a page first touched after fork.
        code = (
            "import ctypes, mmap, os, signal\n"
            "page = mmap.mmap(-1, 131072, flags=mmap.MAP_PRIVATE, prot=7)\n"
            "fn = ctypes.CFUNCTYPE(ctypes.c_int)(ctypes.addressof(ctypes.c_char.from_buffer(page, 65536)))\n"
            "def install(v):\n"
            "    page[65536:65544] = (0xd2800000 + (v << 5)).to_bytes(4, 'little') + bytes.fromhex('c0035fd6')\n"
            "r, w = os.pipe()\n"
            "pid = os.fork()\n"
            "if pid == 0:\n"
            "    os.close(w)\n"
            "    install(23)\n"
            "    assert fn() == 23 and os.read(r, 1) == b'x' and fn() == 23\n"
            "    os.kill(os.getpid(), signal.SIGKILL)\n"
            "    os._exit(99)\n"
            "os.close(r)\n"
            "assert page[65536:65544] == bytes(8)\n"
            "install(34)\n"
            "assert fn() == 34 and os.write(w, b'x') == 1\n"
            "assert os.waitstatus_to_exitcode(os.waitpid(pid, 0)[1]) == -signal.SIGKILL\n"
            "print(fn())\n"
        )
        self.check(f"python3 -c \"{code}\"", b"34\n", timeout=30)

    def test_fork_parent_cannot_unmap_the_blocked_childs_pages(self):
        code = (
            "import errno, mmap, os\n"
            "page = mmap.mmap(-1, 16384, flags=mmap.MAP_PRIVATE)\n"
            "r, w = os.pipe()\n"
            "pid = os.fork()\n"
            "if pid == 0:\n"
            "    os.close(w)\n"
            "    page[0] = 23\n"
            "    try: os.read(r, 1)\n"
            "    except OSError as exc:\n"
            "        os._exit(0 if exc.errno == errno.EDEADLK and page[0] == 23 else 98)\n"
            "    os._exit(99)\n"
            "assert page[0] == 0\n"
            "page.close()\n"
            "print(os.waitpid(pid, 0)[1], page.closed)\n"
        )
        if FAMILY:
            # Side by side there is no frozen parent to break the child's wait: the parent unmaps its page, then writes
            # the byte. The child's page is its own all along.
            code = code.replace(
                "    try: os.read(r, 1)\n"
                "    except OSError as exc:\n"
                "        os._exit(0 if exc.errno == errno.EDEADLK and page[0] == 23 else 98)\n",
                "    os._exit(0 if os.read(r, 1) == b'x' and page[0] == 23 else 98)\n").replace(
                "page.close()\n", "page.close()\nos.write(w, b'x')\n")
            self.assertIn("os.write(w, b'x')", code)
            self.assertNotIn("EDEADLK and", code)
        # The unmap no longer ends the turn: the pages stay the child's until it is gone.
        result = self.check(f"python3 -c \"{code}\"", b"0 True\n", timeout=30)
        self.assertNotIn(b"waits for child before syscall 215", result.stderr)
        if FAMILY:
            self.assert_turns(result)


if __name__ == "__main__":
    unittest.main()
