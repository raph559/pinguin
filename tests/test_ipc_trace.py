"""Optional host diagnostics on guest Unix sockets."""
import os
import unittest
from unittest.mock import patch

from native_helpers import build, run_guest


class TraceTests(unittest.TestCase):
    def test_ppoll_watch_lists_survive_the_fork_exchange(self):
        build()
        # A sibling sends to the frozen parent while a child polls both
        # the parent's socket and a separate channel to the sibling.
        code = """
import os, select, socket
child, parent = socket.socketpair()
other, sibling = socket.socketpair()
ask, reply = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
sibling.set_inheritable(True)
reply.set_inheritable(True)
first = os.fork()
if not first:
    parent.close()
    sibling.close()
    ask.close()
    reply.close()
    poll = select.poll()
    poll.register(child, select.POLLIN)
    poll.register(other, select.POLLIN)
    assert poll.poll() and other.recv(1) == b'r'
    os._exit(0)
child.close()
other.close()
second = os.fork()
if not second:
    script = f'sleep 3 && printf private >&{reply.fileno()} && sleep 12 && printf r >&{sibling.fileno()}'
    os.execv('/usr/bin/bash', ['bash', '-c', script])
sibling.close()
reply.close()
poll = select.poll()
poll.register(ask, select.POLLIN)
assert poll.poll() and ask.recv(7) == b'private'
assert os.waitpid(first, 0)[1] == os.waitpid(second, 0)[1] == 0
"""
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=90,
                           host_env={"PINGUIN_NATIVE_PROFILE": "1", "PINGUIN_NATIVE_IPC_TRACE": "1"})
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(b"can receive from pid", result.stderr)
        self.assertRegex(result.stderr, rb"frozen syscall 73 nfds 1 watch \d+ mask 1 socket \d+/0 packet ready 1 queued 7")
        self.assertRegex(result.stderr, rb"running syscall 73 nfds 2 watch .* stream .* watch .* stream ")
        self.assertNotIn(b"private", result.stderr)

    def test_x11_trace_is_opt_in_and_counts_server_reads_once(self):
        build()
        # Feed a setup and MapWindow across several buffers without starting a display.
        code = r"""
import socket, struct
address = b'\0/tmp/.X11-unix/X0'
listener = socket.socket(socket.AF_UNIX)
listener.bind(address)
listener.listen(1)
client = socket.socket(socket.AF_UNIX)
client.connect(address)
server, _ = listener.accept()
setup = struct.pack('<BB5H', ord('l'), 0, 11, 0, 0, 0, 0)
request = struct.pack('<BBHI', 8, 0, 2, 0x123456)
client.sendall(setup + request)
assert server.recv(12, socket.MSG_PEEK) == setup
parts = [bytearray(n) for n in (5, 9, 6)]
assert server.recvmsg_into(parts)[0] == 20
assert b''.join(parts) == setup + request
server.shutdown(socket.SHUT_RDWR)
server.close()
client.close()
"""
        with patch.dict(os.environ):
            os.environ.pop("PINGUIN_NATIVE_IPC_TRACE", None)
            quiet = run_guest(["/usr/bin/python3", "-c", code])
        self.assertEqual(quiet.returncode, 0, quiet.stderr)
        self.assertNotIn(b"ipc trace:", quiet.stderr)
        self.assertNotIn(b"PINGUIN x11 ", quiet.stderr)
        traced = run_guest(["/usr/bin/python3", "-c", code], host_env={"PINGUIN_NATIVE_IPC_TRACE": "1"})
        self.assertEqual(traced.returncode, 0, traced.stderr)
        self.assertEqual(traced.stderr.count(b"request 1 MapWindow xid 0x123456"), 1, traced.stderr)
        self.assertIn(b"side 1 how 2 result 0", traced.stderr)
        self.assertRegex(traced.stderr, rb"end server, client pid \d+ rx 20 tx 0")

    def test_wait_report_does_not_consume_a_frozen_parents_packet(self):
        build()
        # The browser sends the packet after the launcher yields its reply turn.
        # Keep the renderer waiting across a complete ten-second reporting interval.
        code = """
import os, select, socket
renderer, browser = socket.socketpair()
control, ack = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
browser.set_inheritable(True)
ack.set_inheritable(True)
server = os.fork()
if not server:
    script = (f'read -r -n1 <&{browser.fileno()} && sleep 4 && printf private >&{ack.fileno()}'
              f' && sleep 12 && printf z >&{browser.fileno()}')
    os.execv('/usr/bin/bash', ['bash', '-c', script, 'helper', '--type=utility'])
browser.close()
ack.close()
reader, writer = socket.socketpair()
r, w = os.pipe()
pid = os.fork()
if not pid:
    os.close(w)
    control.close()
    writer.close()
    assert os.read(r, 1) == b'x'
    with select.epoll() as ep:
        ep.register(renderer, select.EPOLLIN)
        ep.register(reader, select.EPOLLIN)
        renderer.sendall(b'r')
        assert ep.poll() and renderer.recv(1) == b'z'
    os._exit(0)
renderer.close()
reader.close()
os.close(r)
os.write(w, b'x')
assert control.recvmsg(16)[0] == b'private'
assert os.waitpid(pid, 0) == (pid, 0)
assert os.waitpid(server, 0) == (server, 0)
"""
        result = run_guest(["/usr/bin/python3", "-c", code], timeout=90,
                           host_env={"PINGUIN_NATIVE_PROFILE": "1", "PINGUIN_NATIVE_IPC_TRACE": "1"})
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(b"ipc trace: enabled", result.stderr)
        self.assertIn(b"role utility", result.stderr)
        self.assertRegex(result.stderr, rb"frozen syscall 212 fd \d+ socket \d+/0 packet ready 1 queued 7 rx 0")
        self.assertRegex(result.stderr, rb"syscall 22 fd \d+ watch \d+ mask 1 socket \d+/0 stream")
        self.assertNotIn(b"private", result.stderr)
