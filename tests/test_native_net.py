import os
from pathlib import Path
import socket
import tempfile
import threading
import time
import unittest

from native_helpers import ROOT, bash, build, run_guest

ECHO = """
import socket, threading
family = socket.{family}
server = socket.socket(family, socket.SOCK_STREAM)
server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
server.bind({address})
server.listen(1)
address = server.getsockname()
def serve():
    conn, _ = server.accept()
    conn.sendall(conn.recv(16))
    conn.close()
threading.Thread(target=serve).start()
client = socket.socket(family, socket.SOCK_STREAM)
client.connect(address)
client.sendall(b"ping")
print(client.recv(16).decode())
"""


class NetworkTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build()

    def python(self, script, timeout=300):
        return run_guest(["/usr/bin/python3", "-c", script], timeout=timeout)

    def test_unix_echo(self):
        result = self.python("import os\ntry: os.unlink('/tmp/s')\nexcept OSError: pass\n" +
                             ECHO.format(family="AF_UNIX", address="'/tmp/s'"))
        self.assertEqual(result.stdout, b"ping\n", result.stderr)

    def test_tcp_echo(self):
        result = self.python(ECHO.format(family="AF_INET", address="('127.0.0.1', 0)"))
        self.assertEqual(result.stdout, b"ping\n", result.stderr)

    def test_scm_rights(self):
        script = ("import socket, os\n"
                  "a, b = socket.socketpair()\n"
                  "fd = os.open('/etc/os-release', os.O_RDONLY)\n"
                  "socket.send_fds(a, [b'x'], [fd])\n"
                  "msg, fds, flags, addr = socket.recv_fds(b, 1, 1)\n"
                  "print(b'Ubuntu' in os.read(fds[0], 4096))\n")
        result = self.python(script)
        self.assertEqual(result.stdout, b"True\n", result.stderr)

    def test_sendmmsg(self):
        script = ("import ctypes, socket\n"
                  "libc = ctypes.CDLL(None, use_errno=True)\n"
                  "class iovec(ctypes.Structure): _fields_ = [('base', ctypes.c_void_p), ('len', ctypes.c_size_t)]\n"
                  "class msghdr(ctypes.Structure): _fields_ = [('name', ctypes.c_void_p), ('namelen', ctypes.c_uint),"
                  " ('iov', ctypes.POINTER(iovec)), ('iovlen', ctypes.c_size_t), ('control', ctypes.c_void_p),"
                  " ('controllen', ctypes.c_size_t), ('flags', ctypes.c_int)]\n"
                  "class mmsghdr(ctypes.Structure): _fields_ = [('hdr', msghdr), ('len', ctypes.c_uint)]\n"
                  "a, b = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)\n"
                  "bufs = [ctypes.create_string_buffer(b'one', 3), ctypes.create_string_buffer(b'two!', 4)]\n"
                  "iovs = [iovec(ctypes.cast(x, ctypes.c_void_p), len(x)) for x in bufs]\n"
                  "msgs = (mmsghdr * 2)()\n"
                  "for i in range(2): msgs[i].hdr.iov = ctypes.pointer(iovs[i]); msgs[i].hdr.iovlen = 1\n"
                  "print(libc.sendmmsg(a.fileno(), msgs, 2, 0), msgs[0].len, msgs[1].len)\n"
                  "print(b.recv(10).decode(), b.recv(10).decode())\n")
        result = self.python(script)
        self.assertEqual(result.stdout, b"2 3 4\none two!\n", result.stderr)

    def test_scm_rights_keeps_read_only(self):
        # Chromium checks the access mode of read-only shared memory it receives from another process.
        script = ("import fcntl, os, socket\n"
                  "fd = os.memfd_create('region')\n"
                  "ro = os.open(f'/proc/self/fd/{fd}', os.O_RDONLY)\n"
                  "a, b = socket.socketpair()\n"
                  "socket.send_fds(a, [b'x'], [ro])\n"
                  "_, fds, _, _ = socket.recv_fds(b, 1, 1)\n"
                  "print(fcntl.fcntl(fds[0], fcntl.F_GETFL) & 3)\n")
        result = self.python(script)
        self.assertEqual(result.stdout, b"0\n", result.stderr)

    def test_long_unix_path(self):
        # Fits in Linux's 108-byte sun_path, but not once prefixed with the host path of the root.
        name = "/tmp/" + "d" * 40 + "/" + "s" * 50
        script = (f"import os, socket\nos.makedirs('{os.path.dirname(name)}', exist_ok=True)\n"
                  f"try:\n    os.unlink('{name}')\nexcept FileNotFoundError:\n    pass\n"
                  f"s = socket.socket(socket.AF_UNIX)\ns.bind('{name}')\ns.listen(1)\n"
                  f"c = socket.socket(socket.AF_UNIX)\nc.connect('{name}')\nprint('connected')\n")
        result = self.python(script)
        self.assertEqual(result.stdout, b"connected\n", result.stderr)
        # The long path does not fit in sun_path: no host socket may land outside the root or the socket dir.
        self.assertFalse(os.path.exists("/" + "s" * 50))

    def test_unix_names_need_no_host_socket_files(self):
        # iOS container paths do not fit in sun_path: guest names live in the layer, not in host socket files.
        socket_dir = Path(f"/tmp/mds-{os.getuid()}")
        before = set(socket_dir.iterdir()) if socket_dir.exists() else set()
        name = "/tmp/" + "e" * 40 + "/" + "t" * 50
        script = (f"import os, socket\nos.makedirs('{os.path.dirname(name)}', exist_ok=True)\n"
                  "for address in ('" + name + "', '\\0pinguin-abstract-test'):\n"
                  "    if not address.startswith('\\0') and os.path.exists(address): os.unlink(address)\n"
                  "    s = socket.socket(socket.AF_UNIX)\n    s.bind(address)\n    s.listen(1)\n"
                  "    c = socket.socket(socket.AF_UNIX)\n    c.connect(address)\n"
                  "    a, _ = s.accept()\n    c.sendall(b'ok')\n    print(a.recv(2).decode())\n"
                  "    s.close()\n"
                  "os.unlink('" + name + "')\n"
                  "s = socket.socket(socket.AF_UNIX)\ns.bind('" + name + "')\nprint('rebound')\n")
        result = self.python(script)
        self.assertEqual(result.stdout, b"ok\nok\nrebound\n", result.stderr)
        after = set(socket_dir.iterdir()) if socket_dir.exists() else set()
        self.assertEqual(after - before, set())

    def test_host_served_unix_name(self):
        # A host program serves a guest path (pinguin_native_serve_unix): several guest connections at once, each
        # relayed by pinguin-linux to its own connection to a host socket, and no file at the guest path.
        host_path = tempfile.mktemp(prefix="pinguin-served-", dir="/tmp")
        server = socket.socket(socket.AF_UNIX)
        server.bind(host_path)
        server.listen(4)

        def answer():
            while True:
                try:
                    conn, _ = server.accept()
                except OSError:
                    return
                threading.Thread(target=lambda c=conn: (c.sendall(c.recv(16).upper()), c.close())).start()

        threading.Thread(target=answer, daemon=True).start()
        script = ("import os, socket\n"
                  "a = socket.socket(socket.AF_UNIX); a.connect('/tmp/host-served.sock')\n"
                  "b = socket.socket(socket.AF_UNIX); b.connect('/tmp/host-served.sock')\n"
                  "b.sendall(b'two'); a.sendall(b'one')\n"
                  "print(a.recv(16).decode(), b.recv(16).decode(), os.path.exists('/tmp/host-served.sock'))\n"
                  "try:\n    socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM).connect('/tmp/host-served.sock')\n"
                  "except OSError as e:\n    print('dgram', e.errno)\n")
        try:
            result = run_guest(["/usr/bin/python3", "-c", script], timeout=300,
                               options=["--serve-unix", f"/tmp/host-served.sock={host_path}"])
        finally:
            server.close()
            os.unlink(host_path)
        self.assertEqual(result.stdout, b"ONE TWO False\ndgram 91\n", result.stderr)

    def test_fork_child_reports_its_pid_over_a_passed_socket(self):
        # The browser transfers a socket to the launcher. The renderer pings it before exec
        # and waits for the real PID. Neither the host PID nor the launcher's PID will do.
        script = """
import array, os, socket, struct
pair = lambda: socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
browser, launcher = pair()
receiver, sender = pair()
receiver.setsockopt(socket.SOL_SOCKET, socket.SO_PASSCRED, 1)
assert receiver.getsockopt(socket.SOL_SOCKET, socket.SO_PASSCRED) == 1
browser.sendmsg([b'f'], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array('i', [sender.fileno()]))])
sender.close()
_, anc, _, _ = launcher.recvmsg(1, socket.CMSG_SPACE(4))
passed = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET, 0, fileno=struct.unpack('i', anc[0][2])[0])
passed.send(b'old')
assert os.read(receiver.fileno(), 3) == b'old'
pid = os.fork()
if not pid:
    receiver.close()
    passed.sendmsg([b'ping'])
    data = passed.recvmsg(4)[0]
    os._exit(0 if struct.unpack('i', data)[0] == os.getpid() else 1)
passed.close()
for flags in (socket.MSG_PEEK, 0):
    data, anc, _, _ = receiver.recvmsg(4, socket.CMSG_SPACE(12), flags)
    assert data == b'ping' and len(anc) == 1
    assert anc[0][:2] == (socket.SOL_SOCKET, socket.SCM_CREDENTIALS)
    assert struct.unpack('3i', anc[0][2]) == (pid, os.getuid(), os.getgid())
receiver.send(struct.pack('i', pid))
assert os.waitpid(pid, 0)[1] == 0
print('ok')
"""
        result = run_guest(["/usr/bin/python3", "-c", script], timeout=30, host_env={"PINGUIN_EMULATE_SEQPACKET": "1"})
        self.assertEqual(result.stdout, b"ok\n", result.stderr)

    def test_packet_credentials_and_rights_survive_truncation_of_the_previous_message(self):
        script = """
import array, os, socket, struct
a, b = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
b.setsockopt(socket.SOL_SOCKET, socket.SO_PASSCRED, 1)
os.write(a.fileno(), b'x')
assert b.recvmsg(1, 4)[2] & socket.MSG_CTRUNC
fd = os.eventfd(3)
a.sendmsg([b'y'], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array('i', [fd]))])
os.close(fd)
data, anc, flags, _ = b.recvmsg(1, socket.CMSG_SPACE(12) + socket.CMSG_SPACE(4))
assert data == b'y' and not flags and len(anc) == 2
assert struct.unpack('3i', anc[0][2])[0] == os.getpid()
assert os.eventfd_read(struct.unpack('i', anc[1][2])[0]) == 3
print('ok')
"""
        result = self.python(script, timeout=30)
        self.assertEqual(result.stdout, b"ok\n", result.stderr)

    def test_passed_packet_socket_does_not_wait_when_nonblocking(self):
        script = """
import os, socket
control, other = socket.socketpair()
client, server = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
client.setblocking(False)
socket.send_fds(control, [b'x'], [client.fileno()])
client.close()
fd = socket.recv_fds(other, 1, 1)[1][0]
assert not os.get_blocking(fd)
sock = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET, 0, fileno=fd)
try:
    sock.recvmsg(1)
except BlockingIOError:
    print('would block')
"""
        result = self.python(script, timeout=30)
        self.assertEqual(result.stdout, b"would block\n", result.stderr)

    def test_seqpacket_pair_keeps_boundaries(self):
        # Forced emulation on the PC exercises the path iOS always takes.
        script = ("import socket\n"
                  "a, b = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)\n"
                  "a.send(b'first'); a.send(b'second message')\n"
                  "print(b.recv(100).decode(), b.recv(100).decode())\n")
        result = run_guest(["/usr/bin/python3", "-c", script], host_env={"PINGUIN_EMULATE_SEQPACKET": "1"})
        self.assertEqual(result.stdout, b"first second message\n", result.stderr)

    def test_nonblocking_recv(self):
        script = ("import socket, fcntl, os\n"
                  "a, b = socket.socketpair()\n"
                  "fcntl.fcntl(b.fileno(), fcntl.F_SETFL, fcntl.fcntl(b.fileno(), fcntl.F_GETFL) | os.O_NONBLOCK)\n"
                  "try:\n    b.recv(1)\nexcept BlockingIOError:\n    print('would block')\n")
        result = self.python(script, timeout=120)
        self.assertEqual(result.stdout, b"would block\n", result.stderr)

    def test_uevent_netlink_socket(self):
        # What libudev's monitor does (SDL's HIDAPI and libusb start one): a kernel device event socket, bound to the
        # udev group, its address read back, then polled. No device is plugged in, so it never has an event.
        script = ("import os, select, socket\n"
                  "s = socket.socket(socket.AF_NETLINK, socket.SOCK_RAW | socket.SOCK_NONBLOCK | socket.SOCK_CLOEXEC, 15)\n"
                  "s.setsockopt(socket.SOL_SOCKET, socket.SO_PASSCRED, 1)\n"
                  "s.setsockopt(socket.SOL_SOCKET, 26, b'\\0' * 16)\n"  # SO_ATTACH_FILTER, accepted without effect
                  "s.bind((0, 2))\n"
                  "port, groups = s.getsockname()\n"
                  "print(s.family == socket.AF_NETLINK, port == os.getpid(), groups)\n"
                  "print(select.select([s], [], [], 0.5)[0])\n"
                  "try:\n    s.recv(8192)\nexcept BlockingIOError:\n    print('no event')\n"
                  "try:\n    socket.socket(socket.AF_NETLINK, socket.SOCK_RAW, 0)\nexcept OSError as e:\n"
                  "    print('route', e.errno)\n")
        result = self.python(script, timeout=120)
        self.assertEqual(result.stdout, b"True True 2\n[]\nno event\nroute 97\n", result.stderr)

    def test_kill_blocked_accept(self):
        started = time.monotonic()
        script = ("python3 -c \"import socket; s=socket.socket(); s.bind(('127.0.0.1', 0)); s.listen(1); s.accept()\" & "
                  "pid=$!; sleep 2; kill $pid; wait $pid; echo $?")
        result = bash(script, timeout=120)
        self.assertEqual(result.stdout, b"143\n", result.stderr)
        self.assertLess(time.monotonic() - started, 60)


if __name__ == "__main__":
    unittest.main()
