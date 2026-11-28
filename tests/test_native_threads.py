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


if __name__ == "__main__":
    unittest.main()
