import os
import unittest

from native_helpers import NATIVE, ROOT, build, run_guest


FUTEX_WAITV_SCRIPT = r"""
import ctypes, errno, mmap, os, struct, time

libc = ctypes.CDLL("libc.so.6", use_errno=True)
syscall = libc.syscall
syscall.restype = ctypes.c_long

SYS_FUTEX = 98
SYS_FUTEX_WAITV = 449
FUTEX_WAIT = 0
FUTEX_WAKE = 1
FUTEX_32 = 2
FUTEX_PRIVATE_FLAG = 128
CLOCK_MONOTONIC = 1

class FutexWaitv(ctypes.Structure):
    _fields_ = [
        ("val", ctypes.c_uint64),
        ("uaddr", ctypes.c_uint64),
        ("flags", ctypes.c_uint32),
        ("reserved", ctypes.c_uint32),
    ]

class Timespec(ctypes.Structure):
    _fields_ = [("tv_sec", ctypes.c_int64), ("tv_nsec", ctypes.c_int64)]

# 1. Exact Wine fsync_init probe: futex_waitv(NULL, 0, 0, NULL, 0) must return -1 with EINVAL.
ctypes.set_errno(0)
r = syscall(ctypes.c_long(SYS_FUTEX_WAITV), ctypes.c_void_p(0), ctypes.c_uint(0), ctypes.c_uint(0), ctypes.c_void_p(0), ctypes.c_int(0))
assert r == -1 and ctypes.get_errno() == errno.EINVAL, f"probe failed: r={r} err={ctypes.get_errno()}"

# 2. Mismatch returns EAGAIN immediately.
w0 = ctypes.c_uint32(42)
arr = (FutexWaitv * 1)(FutexWaitv(99, ctypes.addressof(w0), FUTEX_32 | FUTEX_PRIVATE_FLAG, 0))
ctypes.set_errno(0)
r = syscall(ctypes.c_long(SYS_FUTEX_WAITV), ctypes.byref(arr), ctypes.c_uint(1), ctypes.c_uint(0), ctypes.c_void_p(0), ctypes.c_int(CLOCK_MONOTONIC))
assert r == -1 and ctypes.get_errno() == errno.EAGAIN, f"mismatch failed: r={r} err={ctypes.get_errno()}"

# 3. Absolute monotonic timeout returns ETIMEDOUT.
now = time.clock_gettime_ns(time.CLOCK_MONOTONIC) + 40_000_000
ts = Timespec(now // 1_000_000_000, now % 1_000_000_000)
arr[0].val = 42
ctypes.set_errno(0)
r = syscall(ctypes.c_long(SYS_FUTEX_WAITV), ctypes.byref(arr), ctypes.c_uint(1), ctypes.c_uint(0), ctypes.byref(ts), ctypes.c_int(CLOCK_MONOTONIC))
assert r == -1 and ctypes.get_errno() == errno.ETIMEDOUT, f"timeout failed: r={r} err={ctypes.get_errno()}"

# 4. Two distinct MAP_SHARED mappings of the same file at different virtual addresses wake futex_waitv entry 2.
import threading
shm_path = "/tmp/test_fsync_shm"
fd = os.open(shm_path, os.O_RDWR | os.O_CREAT | os.O_TRUNC, 0o600)
os.ftruncate(fd, 4096)
pm1 = mmap.mmap(fd, 4096, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE)
pm2 = mmap.mmap(fd, 4096, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE)
ctypes.c_uint32.from_buffer(pm1, 64).value = 0
addr1 = ctypes.addressof(ctypes.c_uint32.from_buffer(pm1, 64))
addr2 = ctypes.addressof(ctypes.c_uint32.from_buffer(pm2, 64))
assert addr1 != addr2, f"expected distinct mappings, got {hex(addr1)}"

def waker():
    time.sleep(0.03)
    ctypes.c_uint32.from_buffer(pm2, 64).value = 7
    syscall(ctypes.c_long(SYS_FUTEX), ctypes.c_void_p(addr2), ctypes.c_int(FUTEX_WAKE), ctypes.c_int(1),
            ctypes.c_void_p(0), ctypes.c_void_p(0), ctypes.c_int(0))

p1 = ctypes.c_uint32(1)
p2 = ctypes.c_uint32(2)
items = (FutexWaitv * 3)(
    FutexWaitv(1, ctypes.addressof(p1), FUTEX_32 | FUTEX_PRIVATE_FLAG, 0),
    FutexWaitv(2, ctypes.addressof(p2), FUTEX_32 | FUTEX_PRIVATE_FLAG, 0),
    FutexWaitv(0, addr1, FUTEX_32, 0),
)
t = threading.Thread(target=waker)
t.start()
deadline = time.clock_gettime_ns(time.CLOCK_MONOTONIC) + 5_000_000_000
ts = Timespec(deadline // 1_000_000_000, deadline % 1_000_000_000)
r = syscall(ctypes.c_long(SYS_FUTEX_WAITV), ctypes.byref(items), ctypes.c_uint(3), ctypes.c_uint(0), ctypes.byref(ts), ctypes.c_int(CLOCK_MONOTONIC))
t.join()
assert r == 2, f"expected woken index 2, got {r} (errno={ctypes.get_errno()})"
assert ctypes.c_uint32.from_buffer(pm1, 64).value == 7
pm2.close()
pm1.close()
os.close(fd)
os.unlink(shm_path)
print("FUTEX_WAITV_OK")
"""


ESYNC_SCM_RIGHTS_SCRIPT = r"""
import array, os, socket

# Pass an EFD_SEMAPHORE eventfd over AF_UNIX SCM_RIGHTS (socketpair + bound/accepted socket).
s1, s2 = socket.socketpair(socket.AF_UNIX, socket.SOCK_STREAM)
efd = os.eventfd(0, os.EFD_SEMAPHORE | os.EFD_NONBLOCK)
s1.sendmsg([b"e"], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array("i", [efd]))])
msg, anc, flags, addr = s2.recvmsg(16, socket.CMSG_SPACE(array.array("i").itemsize))
assert msg == b"e" and len(anc) == 1
fds = array.array("i")
fds.frombytes(anc[0][2][:fds.itemsize])
rfd = fds[0]

# Write 3 on the received end; read 1 three times on the original end (EFD_SEMAPHORE preserved!).
os.eventfd_write(rfd, 3)
assert os.eventfd_read(efd) == 1
assert os.eventfd_read(efd) == 1
assert os.eventfd_read(efd) == 1
try:
    os.eventfd_read(efd)
    raise AssertionError("expected EAGAIN")
except BlockingIOError:
    pass
os.close(rfd)
os.close(efd)
s1.close()
s2.close()

# Now test over bound AF_UNIX listen/connect/accept too (wineserver topology).
sock_path = "/tmp/test_esync.sock"
try:
    os.unlink(sock_path)
except FileNotFoundError:
    pass
srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
srv.bind(sock_path)
srv.listen(4)
cli = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
cli.connect(sock_path)
acc, _ = srv.accept()

efd2 = os.eventfd(0, os.EFD_NONBLOCK)
acc.sendmsg([b"w"], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array("i", [efd2]))])
msg, anc, _, _ = cli.recvmsg(16, socket.CMSG_SPACE(array.array("i").itemsize))
fds2 = array.array("i")
fds2.frombytes(anc[0][2][:fds2.itemsize])
rfd2 = fds2[0]
os.eventfd_write(efd2, 42)
assert os.eventfd_read(rfd2) == 42
os.close(rfd2)
os.close(efd2)
acc.close()
cli.close()
srv.close()
os.unlink(sock_path)
print("ESYNC_SCM_RIGHTS_OK")
"""


VM_AND_MISC_SCRIPT = r"""
import ctypes, errno, mmap, os, resource, struct

libc = ctypes.CDLL("libc.so.6", use_errno=True)
syscall = libc.syscall
syscall.restype = ctypes.c_long

SYS_PROCESS_VM_READV = 270
SYS_PROCESS_VM_WRITEV = 271
SYS_KCMP = 272
SYS_PRCTL = 167

class Iovec(ctypes.Structure):
    _fields_ = [("base", ctypes.c_uint64), ("len", ctypes.c_uint64)]

# 1. process_vm_readv / process_vm_writev on self + bad address EFAULT check.
src = ctypes.create_string_buffer(b"HELLO_PROTON_VM!")
dst = ctypes.create_string_buffer(16)
liov = Iovec(ctypes.addressof(dst), 16)
riov = Iovec(ctypes.addressof(src), 16)
n = syscall(ctypes.c_long(SYS_PROCESS_VM_READV), ctypes.c_int(os.getpid()), ctypes.byref(liov), ctypes.c_ulong(1), ctypes.byref(riov), ctypes.c_ulong(1), ctypes.c_ulong(0))
assert n == 16 and dst.raw == b"HELLO_PROTON_VM!", f"vm_readv failed: n={n} dst={dst.raw!r}"

patch = ctypes.create_string_buffer(b"PATCHED_BY_WINE!")
liov2 = Iovec(ctypes.addressof(patch), 16)
n = syscall(ctypes.c_long(SYS_PROCESS_VM_WRITEV), ctypes.c_int(os.getpid()), ctypes.byref(liov2), ctypes.c_ulong(1), ctypes.byref(riov), ctypes.c_ulong(1), ctypes.c_ulong(0))
assert n == 16 and src.raw[:16] == b"PATCHED_BY_WINE!", f"vm_writev failed: n={n} src={src.raw!r}"

bad = Iovec(0x1000, 16)
ctypes.set_errno(0)
n = syscall(ctypes.c_long(SYS_PROCESS_VM_READV), ctypes.c_int(os.getpid()), ctypes.byref(liov), ctypes.c_ulong(1), ctypes.byref(bad), ctypes.c_ulong(1), ctypes.c_ulong(0))
assert n == -1 and ctypes.get_errno() == errno.EFAULT, f"expected EFAULT, got n={n} err={ctypes.get_errno()}"

# 2. kcmp(KCMP_FILE).
fd1 = os.open("/tmp/test_kcmp", os.O_RDWR | os.O_CREAT | os.O_TRUNC, 0o600)
fd2 = os.dup(fd1)
fd3 = os.open("/tmp/test_kcmp", os.O_RDONLY)
pid = os.getpid()
assert syscall(ctypes.c_long(SYS_KCMP), ctypes.c_int(pid), ctypes.c_int(pid), ctypes.c_int(0), ctypes.c_ulong(fd1), ctypes.c_ulong(fd2)) == 0
assert syscall(ctypes.c_long(SYS_KCMP), ctypes.c_int(pid), ctypes.c_int(pid), ctypes.c_int(0), ctypes.c_ulong(fd1), ctypes.c_ulong(fd3)) != 0

# 3. preadv / pwritev.
os.pwritev(fd1, [b"ABCD", b"EFGH"], 4)
b1, b2 = bytearray(4), bytearray(4)
assert os.preadv(fd1, [b1, b2], 4) == 8
assert bytes(b1) == b"ABCD" and bytes(b2) == b"EFGH"
os.close(fd3); os.close(fd2); os.close(fd1); os.unlink("/tmp/test_kcmp")

# 4. prctl(PR_SET_TIMERSLACK / PR_GET_TIMERSLACK / PR_SET_VMA) and RLIMIT_NOFILE >= 4096.
assert syscall(ctypes.c_long(SYS_PRCTL), ctypes.c_ulong(29), ctypes.c_ulong(1), ctypes.c_ulong(0), ctypes.c_ulong(0), ctypes.c_ulong(0)) == 0
assert syscall(ctypes.c_long(SYS_PRCTL), ctypes.c_ulong(30), ctypes.c_ulong(0), ctypes.c_ulong(0), ctypes.c_ulong(0), ctypes.c_ulong(0)) > 0
assert syscall(ctypes.c_long(SYS_PRCTL), ctypes.c_ulong(0x53564d41), ctypes.c_ulong(0), ctypes.c_ulong(0), ctypes.c_ulong(0), ctypes.c_ulong(0)) == 0
soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
assert soft >= 4096 and hard >= 4096, f"NOFILE={soft},{hard}"
print("VM_AND_MISC_OK")
"""


class ProtonPrimitiveTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build()

    def test_futex_waitv_and_shared_wakeup(self):
        result = run_guest(["/usr/bin/python3", "-c", FUTEX_WAITV_SCRIPT], timeout=120)
        self.assertEqual(result.returncode, 0, result.stderr.decode() + result.stdout.decode())
        self.assertIn(b"FUTEX_WAITV_OK", result.stdout)

    def test_scm_rights_eventfd_esync(self):
        result = run_guest(["/usr/bin/python3", "-c", ESYNC_SCM_RIGHTS_SCRIPT], timeout=120)
        self.assertEqual(result.returncode, 0, result.stderr.decode() + result.stdout.decode())
        self.assertIn(b"ESYNC_SCM_RIGHTS_OK", result.stdout)

    def test_process_vm_kcmp_preadv_prctl(self):
        result = run_guest(["/usr/bin/python3", "-c", VM_AND_MISC_SCRIPT], timeout=120)
        self.assertEqual(result.returncode, 0, result.stderr.decode() + result.stdout.decode())
        self.assertIn(b"VM_AND_MISC_OK", result.stdout)

    def test_compat_exec_unwraps_proton_sniper(self):
        dst = ROOT / "opt/pinguin/steam-bin/compat-exec"
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_bytes((NATIVE / "steam/compat-exec").read_bytes())
        dst.chmod(0o755)
        result = run_guest(
            [
                "/opt/pinguin/steam-bin/compat-exec",
                "/home/deck/.local/share/Steam/steamapps/common/SteamLinuxRuntime_sniper/_v2-entry-point",
                "--verb=waitforexitandrun",
                "--bus-name",
                "org.freedesktop.portal",
                "--env=PROTON_TEST_ENV=sniper_ok",
                "--",
                "/bin/bash",
                "-c",
                "printf '%s\\n' \"$PROTON_TEST_ENV\"",
            ],
            timeout=120,
        )
        self.assertEqual(result.returncode, 0, result.stderr.decode() + result.stdout.decode())
        self.assertEqual(result.stdout.strip(), b"sniper_ok")


if __name__ == "__main__":
    unittest.main()
