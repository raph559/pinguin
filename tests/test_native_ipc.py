import unittest

from native_helpers import build, run_guest

IPC = """
import ctypes, os
libc = ctypes.CDLL(None, use_errno=True)
IPC_PRIVATE, IPC_CREAT, IPC_EXCL, IPC_NOWAIT, IPC_RMID = 0, 0o1000, 0o2000, 0o4000, 0
GETVAL, SETVAL = 12, 16
class sembuf(ctypes.Structure):
    _fields_ = [("num", ctypes.c_ushort), ("op", ctypes.c_short), ("flg", ctypes.c_short)]
def op(sid, delta, flags=0):
    return libc.semop(sid, ctypes.byref(sembuf(0, delta, flags)), 1)

sid = libc.semget(IPC_PRIVATE, 1, IPC_CREAT | 0o600)
libc.semctl(sid, 0, SETVAL, 1)
op(sid, -1)
print('value', libc.semctl(sid, 0, GETVAL))
print('nowait', op(sid, -1, IPC_NOWAIT), ctypes.get_errno() == 11)
pid = os.fork()
if pid == 0:
    op(sid, 1)
    os._exit(0)
op(sid, -1)
os.waitpid(pid, 0)
print('posted by child')
keyed = libc.semget(0x4d44, 2, IPC_CREAT | 0o600)
print('same key', libc.semget(0x4d44, 2, 0) == keyed, libc.semget(0x4d44, 2, IPC_CREAT | IPC_EXCL) == -1)
libc.semctl(keyed, 0, IPC_RMID)
print('removed', libc.semget(0x4d44, 2, 0) == -1 and ctypes.get_errno() == 2)

libc.shmat.restype = ctypes.c_void_p
shm = libc.shmget(IPC_PRIVATE, 65536, IPC_CREAT | 0o600)
p = libc.shmat(shm, None, 0)
ctypes.memmove(p, b'hello', 5)
pid = os.fork()
if pid == 0:
    q = libc.shmat(shm, None, 0)
    ctypes.memmove(q, b'HELLO', 5)
    libc.shmdt(ctypes.c_void_p(q))
    os._exit(0)
os.waitpid(pid, 0)
print('shm', ctypes.string_at(p, 5).decode())
libc.shmctl(shm, IPC_RMID, None)
print('still attached', ctypes.string_at(p, 5).decode())
# Linux lets a segment marked for removal be attached while it exists (SDL relies on it with the X server).
print('attach removed', libc.shmat(shm, None, 0) == p)
libc.shmdt(ctypes.c_void_p(p))
print('detach', libc.shmdt(ctypes.c_void_p(p)))
libc.semctl(sid, 0, IPC_RMID)
"""


class IpcTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build()

    def test_sysv_semaphores_and_shared_memory(self):
        result = run_guest(["/usr/bin/python3", "-c", IPC], timeout=300)
        self.assertEqual(result.stdout.decode().split("\n"),
                         ["value 0", "nowait -1 True", "posted by child", "same key True True", "removed True",
                          "shm HELLO", "still attached HELLO", "attach removed True", "detach 0", ""], result.stderr)

    def test_passed_file_keeps_its_name(self):
        # FEX passes a program's file to its server, which names code maps after /proc/self/fd/N.
        script = ("import socket, os\n"
                  "a, b = socket.socketpair()\n"
                  "fd = os.open('/etc/hostname', os.O_RDONLY)\n"
                  "socket.send_fds(a, [b'x'], [fd])\n"
                  "msg, fds, flags, addr = socket.recv_fds(b, 1, 1)\n"
                  "print(os.readlink('/proc/self/fd/%d' % fds[0]))\n")
        result = run_guest(["/usr/bin/python3", "-c", script], timeout=300)
        self.assertEqual(result.stdout, b"/etc/hostname\n", result.stderr)


if __name__ == "__main__":
    unittest.main()
