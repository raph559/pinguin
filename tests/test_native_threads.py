import re
import unittest

import shutil

from native_helpers import BUILD, ROOT, build, run_guest

LOCK_SCRIPT = """
import threading
count = 0
lock = threading.Lock()
def work():
    global count
    for _ in range(20000):
        with lock:
            count += 1
threads = [threading.Thread(target=work) for _ in range(8)]
for t in threads: t.start()
for t in threads: t.join()
print(count)
"""


class ThreadTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build()

    def test_python_threads_lock(self):
        result = run_guest(["/usr/bin/python3", "-c", LOCK_SCRIPT], timeout=600)
        self.assertEqual(result.stdout, b"160000\n", result.stderr)

    def test_nice_is_a_threads_own(self):
        # As on Linux, setpriority(PRIO_PROCESS, 0) sets the calling thread's nice only, and a thread starts at its
        # creator's: lowering a worker left the main thread (on iOS, the whole game) at the low class before. Each ask
        # is logged with the host class it comes to, and a real-time policy asked for is logged as not applied.
        script = ("import ctypes, threading\n"
                  "l = ctypes.CDLL(None, use_errno=True)\n"
                  "seen = {}\n"
                  "def child(): seen['child'] = l.getpriority(0, 0)\n"
                  "def worker():\n"
                  "    l.setpriority(0, 0, 10)\n"
                  "    seen['worker'] = l.getpriority(0, 0)\n"
                  "    l.sched_setscheduler(0, 1, ctypes.byref(ctypes.c_int(10)))\n"
                  "    t = threading.Thread(target=child); t.start(); t.join()\n"
                  "w = threading.Thread(target=worker); w.start(); w.join()\n"
                  "print(l.getpriority(0, 0), seen['worker'], seen['child'])\n")
        result = run_guest(["/usr/bin/python3", "-c", script], timeout=300)
        self.assertEqual(result.stdout, b"0 10 10\n", result.stderr[-2000:])
        err = result.stderr.decode(errors="replace")
        self.assertRegex(err, r"sched: tid \d+ \(.*\) set nice 10 for thread or process 0 \(.*\): host class", err[-2000:])
        self.assertRegex(err, r"sched: tid \d+ \(.*\) asked policy 1, priority 10 for tid 0 \(.*\): not applied",
                         err[-2000:])

    def test_thread_join(self):
        script = 'import threading; t=threading.Thread(target=print,args=("x",)); t.start(); t.join()'
        result = run_guest(["/usr/bin/python3", "-c", script], timeout=300)
        self.assertEqual(result.stdout, b"x\n", result.stderr)
        self.assertEqual(result.returncode, 0)

    def test_exit_from_thread(self):
        script = 'import os, threading, time\nthreading.Thread(target=lambda: os._exit(5)).start()\ntime.sleep(30)'
        result = run_guest(["/usr/bin/python3", "-c", script], timeout=120)
        self.assertEqual(result.returncode, 5, result.stderr)


EVENTFD = """
import os, select, threading, time
fd = os.eventfd(0, os.EFD_NONBLOCK)
try:
    os.eventfd_read(fd)
except BlockingIOError:
    print('empty would block')
os.eventfd_write(fd, 3)
os.eventfd_write(fd, 4)
print('poll', bool(select.select([fd], [], [], 0)[0]))
print('read', os.eventfd_read(fd))
print('poll after read', bool(select.select([fd], [], [], 0)[0]))
sem = os.eventfd(2, os.EFD_SEMAPHORE)
print('semaphore', os.eventfd_read(sem), os.eventfd_read(sem))
blocking = os.eventfd(0)
threading.Thread(target=lambda: (time.sleep(0.5), os.eventfd_write(blocking, 9))).start()
print('woken', os.eventfd_read(blocking))
ep = select.epoll()
ep.register(fd, select.EPOLLIN)
os.eventfd_write(fd, 1)
print('epoll', len(ep.poll(1)))
"""


FORK_WITH_THREADS = """
import os, threading
lock = threading.Lock()
count = 0
stop = False
def work():
    global count
    while not stop:
        with lock:
            count += 1
workers = [threading.Thread(target=work) for _ in range(2)]
for w in workers: w.start()
for i in range(40):
    pid = os.fork()
    if pid == 0:
        os._exit(7)
    _, status = os.waitpid(pid, 0)
    assert os.WEXITSTATUS(status) == 7
stop = True
for w in workers: w.join()
print('forked with threads', count > 0)
"""


class ThreadSignalTests(unittest.TestCase):
    def test_a_signal_for_a_thread_reaches_that_thread(self):
        # A Mono game's garbage collector pauses each thread with a signal: sent to the process instead, another
        # thread took it and the game stopped while loading.
        script = """
import signal, threading, time
signal.pthread_sigmask(signal.SIG_BLOCK, {signal.SIGUSR1})
got, ready = {}, threading.Event()
def named():
    ready.wait()
    got['named'] = signal.sigtimedwait({signal.SIGUSR1}, 1) is not None
def other():
    got['other'] = signal.sigtimedwait({signal.SIGUSR1}, 1) is not None
first = threading.Thread(target=named)
first.start()
second = threading.Thread(target=other)
second.start()
time.sleep(0.3)
signal.pthread_kill(first.ident, signal.SIGUSR1)
second.join()
ready.set()
first.join()
print(sorted(got.items()))
"""
        path = ROOT / "tmp/tgkill.py"
        path.write_text(script)
        try:
            result = run_guest(["/usr/bin/python3", "/tmp/tgkill.py"], timeout=600)
        finally:
            path.unlink()
        self.assertEqual(result.stdout.decode().strip(), "[('named', True), ('other', False)]", result.stderr)


class YieldTests(unittest.TestCase):
    def test_a_thread_spinning_on_sched_yield_gives_its_core_back(self):
        # A thread that waits for another by yielding again and again (tests/guest/yieldspin.c): Tomb Raider's main
        # thread yielded 400 000 times a second and took a whole core, 274 ms of 300 here before. It still yields often
        # enough to see at once what it waits for, on under half a core.
        build()
        target = ROOT / "opt/pinguin/yieldspin"
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes((BUILD / "guest/yieldspin").read_bytes())
        target.chmod(0o755)
        result = run_guest(["/opt/pinguin/yieldspin"], timeout=120)
        out = result.stdout.decode()
        print("\n" + out.strip())
        match = re.search(r"yieldspin: (\d+) yields in (\d+) ms, (\d+) ms of a core", out)
        self.assertTrue(match, out + result.stderr.decode())
        yields, wall, cpu = map(int, match.groups())
        self.assertGreater(yields, 10 * wall, out)
        self.assertLess(cpu * 2, wall, out)


class PriorityInheritanceTests(unittest.TestCase):
    def test_priority_inheritance_mutex_and_priority_calls(self):
        # Mono makes its locks priority-inheriting; without the futex operations the Unity game stopped at the first.
        script = """
import ctypes, os, signal, threading, time
libc = ctypes.CDLL(None)
attr, mutex = ctypes.create_string_buffer(64), ctypes.create_string_buffer(64)
libc.pthread_mutexattr_init(attr)
libc.pthread_mutexattr_setprotocol(attr, 1)  # PTHREAD_PRIO_INHERIT
print('init', libc.pthread_mutex_init(mutex, attr), flush=True)
count = 0
def work():
    global count
    for _ in range(100):
        libc.pthread_mutex_lock(mutex)
        seen = count
        time.sleep(0)
        count = seen + 1
        libc.pthread_mutex_unlock(mutex)
threads = [threading.Thread(target=work) for _ in range(4)]
for t in threads: t.start()
for t in threads: t.join()
print('count', count, flush=True)
# A handler without SA_RESTART interrupts the waiting thread: Linux restarts the lock all the same.
signal.signal(signal.SIGUSR1, lambda *a: None)
libc.pthread_mutex_lock(mutex)
got = []
waiter = threading.Thread(target=lambda: got.append((libc.pthread_mutex_lock(mutex), libc.pthread_mutex_unlock(mutex))))
waiter.start()
time.sleep(0.5)
signal.pthread_kill(waiter.ident, signal.SIGUSR1)
time.sleep(0.5)
libc.pthread_mutex_unlock(mutex)
waiter.join()
print('after signal', got, flush=True)
print(os.sched_get_priority_max(os.SCHED_FIFO), os.sched_get_priority_min(os.SCHED_RR),
      os.sched_get_priority_max(os.SCHED_OTHER))
"""
        path = ROOT / "tmp/pi.py"
        path.write_text(script)
        try:
            result = run_guest(["/usr/bin/python3", "/tmp/pi.py"], timeout=600)
        finally:
            path.unlink()
        self.assertEqual(result.stdout.decode().splitlines(),
                         ["init 0", "count 400", "after signal [(0, 0)]", "99 1 0"], result.stderr)


class ForkWithThreadsTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build()

    def test_a_fork_waits_for_threads_slow_to_stop(self):
        # Four threads spin in their own code while the main thread forks three times, each thread taking 2.5 s to stop
        # for a fork (PINGUIN_NATIVE_TEST_SLOW_PARK), as under heavy load. The fork waited 2 s at most and failed: an
        # OpenGL test under the matrix's load saw "fork: 1 of 6 other threads stopped". With the family and without.
        target = ROOT / "opt/pinguin/forkbusy"
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes((BUILD / "selftest/forkbusy").read_bytes())
        target.chmod(0o755)
        for family in ("0", "1"):
            with self.subTest(family=family):
                result = run_guest(["/opt/pinguin/forkbusy"], timeout=300,
                                   host_env={"PINGUIN_NATIVE_FAMILY": family, "PINGUIN_NATIVE_TEST_SLOW_PARK": "2500"})
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr[-3000:])
                self.assertIn(b"forkbusy ok", result.stdout)
                self.assertIn(b"other threads took", result.stderr)

    def test_fork_while_other_threads_run(self):
        # Model B runs the child in the parent's memory: the parent's other threads must not run meanwhile.
        result = run_guest(["/usr/bin/python3", "-c", FORK_WITH_THREADS], timeout=300)
        self.assertEqual(result.stdout, b"forked with threads True\n", result.stderr[-2000:])


TIMERFD = """
import ctypes, os, select, struct, time
libc = ctypes.CDLL(None, use_errno=True)
CLOCK_MONOTONIC, TFD_NONBLOCK = 1, 0o4000
fd = libc.timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK)
try:
    os.read(fd, 8)
except BlockingIOError:
    print('disarmed would block')
spec = struct.pack('qqqq', 0, 50000000, 0, 50000000)
libc.timerfd_settime(fd, 0, spec, None)
print('ready', bool(select.select([fd], [], [], 2)[0]))
time.sleep(0.3)
count = struct.unpack('Q', os.read(fd, 8))[0]
print('expirations', count >= 3)
cur = ctypes.create_string_buffer(32)
libc.timerfd_gettime(fd, cur)
print('interval', struct.unpack('qqqq', cur.raw)[1])
libc.timerfd_settime(fd, 0, struct.pack('qqqq', 0, 0, 0, 0), None)
time.sleep(0.1)
print('disarmed', select.select([fd], [], [], 0.1)[0] == [])
ino = libc.inotify_init1(0o4000)
print('inotify', ino >= 0, libc.inotify_add_watch(ino, b'/tmp', 2) > 0)
"""


class TimerfdTests(unittest.TestCase):
    def test_timerfd(self):
        result = run_guest(["/usr/bin/python3", "-c", TIMERFD], timeout=300)
        self.assertEqual(result.stdout.decode().split("\n"),
                         ["disarmed would block", "ready True", "expirations True", "interval 50000000",
                          "disarmed True", "inotify True True", ""], result.stderr)


ROBUST = """
import ctypes, threading
libc = ctypes.CDLL(None, use_errno=True)
def head():
    h, n = ctypes.c_void_p(), ctypes.c_size_t()
    assert libc.syscall(100, 0, ctypes.byref(h), ctypes.byref(n)) == 0
    return h.value, n.value
main = head()
print('main', main[0] is not None and main[0] != 0, main[1])
other = []
t = threading.Thread(target=lambda: other.append(head()))
t.start(); t.join()
print('threads differ', other[0][0] != main[0])
"""


SHARED_FUTEX = """
import ctypes, mmap, os, subprocess, sys, time
libc = ctypes.CDLL(None, use_errno=True)
path = '/dev/shm/pinguin-futex-test'
with open(path, 'wb') as f: f.write(bytes(4096))
m = mmap.mmap(os.open(path, os.O_RDWR), 4096)
addr = ctypes.addressof(ctypes.c_char.from_buffer(m))
child = subprocess.Popen(['/tmp/futexwake'])
start = time.monotonic()
libc.syscall(98, ctypes.c_void_p(addr), 0, 0, None)
child.wait()
print('woken', time.monotonic() - start < 20, m[0])
os.unlink(path)
"""


FORK_LARGE_HEAP = """
import os, time
big = bytearray(b'\\x01') * (96 << 20)
start = time.monotonic()
for i in range(20):
    pid = os.fork()
    if pid == 0:
        big[0] = 2; big[len(big) // 2] = 3; big[-1] = 4
        os._exit(0)
    os.waitpid(pid, 0)
print('unchanged', big[0], big[len(big) // 2], big[-1])
print('forks took', round(time.monotonic() - start, 1), flush=True)
"""


class ForkLargeHeapTests(unittest.TestCase):
    def test_child_writes_to_large_heap_are_undone(self):
        result = run_guest(["/usr/bin/python3", "-c", FORK_LARGE_HEAP], timeout=600)
        lines = result.stdout.decode().splitlines()
        self.assertEqual(lines[:1], ["unchanged 1 1 1"], result.stderr)
        print(lines[1:])


class SharedFutexTests(unittest.TestCase):
    def test_wake_through_another_mapping(self):
        # The waker is a separate PIE program: Ubuntu's python3 is not PIE, so two cannot share one address space.
        (ROOT / "dev/shm").mkdir(parents=True, exist_ok=True)
        shutil.copy2(BUILD / "guest/futexwake", ROOT / "tmp/futexwake")
        result = run_guest(["/usr/bin/python3", "-c", SHARED_FUTEX], timeout=300)
        self.assertEqual(result.stdout, b"woken True 1\n", result.stderr)


class RobustListTests(unittest.TestCase):
    def test_get_robust_list_returns_glibc_head(self):
        # Steam aborts with "robust_list is corrupt" unless it reads back the head glibc registered.
        result = run_guest(["/usr/bin/python3", "-c", ROBUST], timeout=300)
        self.assertEqual(result.stdout, b"main True 24\nthreads differ True\n", result.stderr)


class EventfdTests(unittest.TestCase):
    def test_eventfd(self):
        result = run_guest(["/usr/bin/python3", "-c", EVENTFD], timeout=300)
        self.assertEqual(result.stdout.decode().split("\n"),
                         ["empty would block", "poll True", "read 7", "poll after read False", "semaphore 1 1",
                          "woken 9", "epoll 1", ""], result.stderr)

    def test_lsof_finds_the_process_behind_a_local_connection(self):
        # Steam accepts its web UI's connection only after lsof names the process on the other end; lsof reads
        # /proc/net/tcp and matches socket:[inode] links under /proc/<pid>/fd of every process.
        # The client is in the same process here: the test root's Python is not position-independent, so a second
        # one cannot start beside it. lsof still reads this process's /proc from its own.
        code = ("import os, socket, subprocess\n"
                "srv = socket.socket(); srv.bind(('127.0.0.1', 0)); srv.listen(1)\n"
                "cli = socket.create_connection(srv.getsockname())\n"
                "conn, peer = srv.accept()\n"
                "port = cli.getsockname()[1]\n"
                "out = subprocess.run(['/usr/bin/lsof', '-P', '-F', 'upnR', '-i', 'TCP@127.0.0.1:%d' % port],"
                " capture_output=True, text=True)\n"
                "fields = out.stdout.split()\n"
                "print('pid', 'p%d' % os.getpid() in fields)\n"
                "print('uid', 'u1000' in fields)\n"
                "print('ppid', 'R%d' % os.getppid() in fields)\n"
                "print('connection', any(f.split('->')[0].endswith(':%d' % port) and f.endswith(':%d' % srv.getsockname()[1])"
                " for f in fields if f.startswith('n')))\n"
                "print(repr(out.stdout), repr(out.stderr[:300]))\n")
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=300)
        lines = result.stdout.decode().split("\n")
        self.assertEqual(lines[:4], ["pid True", "uid True", "ppid True", "connection True"],
                         result.stdout.decode() + result.stderr.decode()[-2000:])

    def test_tcp_info_reports_an_established_connection(self):
        # Steam measures its servers' round trip with TCP_INFO and gave up on every server when it was refused.
        code = ("import socket\n"
                "srv = socket.socket(); srv.bind(('127.0.0.1', 0)); srv.listen(1)\n"
                "cli = socket.create_connection(srv.getsockname())\n"
                "info = cli.getsockopt(socket.IPPROTO_TCP, socket.TCP_INFO, 104)\n"
                "print('state', info[0])\n")
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=300)
        # Only the state is checked: on Linux the host's answer is passed through, and qemu-user (which runs these
        # tests on x86) returns TCP_INFO as a 4-byte integer. On Darwin the layer builds the whole structure.
        self.assertEqual(result.stdout, b"state 1\n", result.stderr)

    def test_epoll_forgets_closed_files(self):
        # Steam closes a socket and registers the next one, which gets the same fd number: Linux drops the closed
        # file's registration, so the add must not fail with EEXIST.
        code = ("import os, select, socket\n"
                "ep = select.epoll()\n"
                "a, b = socket.socketpair()\n"
                "ep.register(a.fileno(), select.EPOLLIN)\n"
                "n = a.fileno(); a.close(); b.close()\n"
                "c, d = socket.socketpair()\n"
                "print('same fd', c.fileno() == n)\n"
                "ep.register(c.fileno(), select.EPOLLIN)\n"
                "d.send(b'x')\n"
                "print('events', ep.poll(1))\n")
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=300)
        lines = result.stdout.decode().split("\n")
        self.assertEqual(lines[0], "same fd True", result.stderr)
        self.assertRegex(lines[1], r"^events \[\(\d+, 1\)\]$", result.stderr)

    def test_epoll_regular_file_returns_eperm_and_epollet_does_not_spin(self):
        # Go's runtime probes epoll_ctl on every opened file expecting EPERM on regular files, and registers every
        # pipe/socket with EPOLLIN|EPOLLOUT|EPOLLET; ignoring EPOLLET turned epoll_pwait into a 100% CPU spin loop.
        code = (
            "import errno, os, select, socket, time\n"
            "ep = select.epoll()\n"
            "f = open('/etc/hostname', 'rb')\n"
            "try:\n"
            "    ep.register(f.fileno(), select.EPOLLIN | select.EPOLLET)\n"
            "    raise AssertionError('regular file registered in epoll')\n"
            "except OSError as exc:\n"
            "    assert exc.errno == errno.EPERM, exc\n"
            "f.close()\n"
            "d = os.open('/tmp', os.O_RDONLY)\n"
            "try:\n"
            "    ep.register(d, select.EPOLLIN)\n"
            "    raise AssertionError('directory registered in epoll')\n"
            "except OSError as exc:\n"
            "    assert exc.errno == errno.EPERM, exc\n"
            "os.close(d)\n"
            "a, b = socket.socketpair()\n"
            "a.setblocking(False); b.setblocking(False)\n"
            "ep.register(a.fileno(), select.EPOLLIN | select.EPOLLOUT | select.EPOLLET)\n"
            "ev1 = ep.poll(0.1)\n"
            "assert len(ev1) == 1 and (ev1[0][1] & select.EPOLLOUT), ev1\n"
            "t0 = time.monotonic()\n"
            "ev2 = ep.poll(0.06)\n"
            "dt = time.monotonic() - t0\n"
            "assert ev2 == [] and dt >= 0.04, (ev2, dt)\n"
            "b.send(b'hi')\n"
            "ev3 = ep.poll(1.0)\n"
            "assert len(ev3) == 1 and (ev3[0][1] & select.EPOLLIN), ev3\n"
            "assert ep.poll(0.03) == []\n"
            "assert a.recv(2) == b'hi'\n"
            "b.send(b'yo')\n"
            "ev4 = ep.poll(1.0)\n"
            "assert len(ev4) == 1 and (ev4[0][1] & select.EPOLLIN), ev4\n"
            "assert a.recv(2) == b'yo'\n"
            "assert ep.poll(0.03) == []\n"
            "r, w = os.pipe()\n"
            "os.set_blocking(r, False)\n"
            "ep.register(r, select.EPOLLIN | select.EPOLLET)\n"
            "assert ep.poll(0.03) == []\n"
            "os.write(w, b'1')\n"
            "ev5 = ep.poll(1.0)\n"
            "assert len(ev5) == 1 and ev5[0][0] == r and (ev5[0][1] & select.EPOLLIN), ev5\n"
            "assert ep.poll(0.03) == []\n"
            "os.write(w, b'2')\n"
            "ev6 = ep.poll(1.0)\n"
            "assert len(ev6) == 1 and ev6[0][0] == r and (ev6[0][1] & select.EPOLLIN), ev6\n"
            "assert os.read(r, 2) == b'12'\n"
            "assert ep.poll(0.03) == []\n"
            "os.close(r); os.close(w); a.close(); b.close(); ep.close()\n"
            "print('EPOLL_ET_OK')\n"
        )
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=120)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.strip(), b"EPOLL_ET_OK", result.stderr)


if __name__ == "__main__":
    unittest.main()
