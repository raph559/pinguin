import unittest

from native_helpers import build, run_guest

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


class ForkWithThreadsTests(unittest.TestCase):
    def test_fork_while_other_threads_run(self):
        # Model B runs the child in the parent's memory: the parent's other threads must not run meanwhile.
        result = run_guest(["/usr/bin/python3", "-c", FORK_WITH_THREADS], timeout=300)
        self.assertEqual(result.stdout, b"forked with threads True\n", result.stderr[-2000:])


class EventfdTests(unittest.TestCase):
    def test_eventfd(self):
        result = run_guest(["/usr/bin/python3", "-c", EVENTFD], timeout=300)
        self.assertEqual(result.stdout.decode().split("\n"),
                         ["empty would block", "poll True", "read 7", "poll after read False", "semaphore 1 1",
                          "woken 9", "epoll 1", ""], result.stderr)


if __name__ == "__main__":
    unittest.main()
