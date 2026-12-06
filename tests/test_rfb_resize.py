"""RFB DesktopSize (-223) pseudo-encoding: live X11/RANDR resizes (changing Render scale during a session) update the
client's buffers and request a fresh full frame instead of Xtigervnc closing /tmp/screen. Runs natively on the PC."""

import ctypes as C
import shutil
import socket
import struct
import subprocess
import tempfile
import threading
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
CB = C.CFUNCTYPE(None, C.c_void_p, C.c_uint, C.c_uint, C.c_void_p)


def recvall(sock, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise EOFError("unexpected EOF")
        buf.extend(chunk)
    return bytes(buf)


@unittest.skipUnless(shutil.which("cc"), "needs a C compiler")
class RFBResizeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.dir = Path(tempfile.mkdtemp())
        so = cls.dir / "librfb.so"
        subprocess.run(["cc", "-O2", "-Wall", "-Wextra", "-Werror", "-shared", "-fPIC", "-pthread",
                        str(REPO / "ios/Engine/RFB.c"), "-o", str(so)], check=True)
        cls.lib = C.CDLL(str(so))
        cls.lib.pinguin_rfb_new.argtypes, cls.lib.pinguin_rfb_new.restype = [C.c_int], C.c_void_p
        cls.lib.pinguin_rfb_free.argtypes = [C.c_void_p]
        cls.lib.pinguin_rfb_pointer.argtypes = [C.c_void_p, C.c_uint16, C.c_uint16, C.c_uint8]
        cls.lib.pinguin_rfb_run.argtypes = [C.c_void_p, CB, C.c_void_p, C.c_char_p, C.c_size_t]

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.dir)

    def _start(self, init_w, init_h):
        s_srv, s_cli = socket.socketpair()
        frames = []

        def on_frame(_, w, h, ptr):
            frames.append((w, h, C.string_at(ptr, 4)))

        cb = CB(on_frame)
        cli = self.lib.pinguin_rfb_new(s_cli.fileno())
        err = C.create_string_buffer(256)
        thread = threading.Thread(target=lambda: self.lib.pinguin_rfb_run(cli, cb, None, err, 256), daemon=True)
        thread.start()

        s_srv.sendall(b"RFB 003.008\n")
        self.assertEqual(recvall(s_srv, 12), b"RFB 003.008\n")
        s_srv.sendall(b"\x01\x01")
        self.assertEqual(recvall(s_srv, 1), b"\x01")
        s_srv.sendall(struct.pack("!I", 0))
        self.assertEqual(recvall(s_srv, 1), b"\x01")
        s_srv.sendall(struct.pack("!HH16sI", init_w, init_h, b"\x00" * 16, 0))
        self.assertEqual(recvall(s_srv, 20)[0], 0)
        se = recvall(s_srv, 4)
        self.assertEqual(se[0], 2)
        n_enc = struct.unpack("!H", se[2:4])[0]
        encs = struct.unpack(f"!{n_enc}i", recvall(s_srv, 4 * n_enc))
        return s_srv, s_cli, cli, thread, frames, encs, cb

    def test_grow_shrink_and_pointer_after_resize(self):
        s_srv, s_cli, cli, thread, frames, encs, _cb = self._start(874, 402)
        try:
            self.assertIn(0, encs)
            self.assertIn(-223, encs)

            # Initial frame at 874x402.
            self.assertEqual(struct.unpack("!BBHHHH", recvall(s_srv, 10)), (3, 0, 0, 0, 874, 402))
            s_srv.sendall(struct.pack("!BBH", 0, 0, 1) + struct.pack("!HHHHI", 0, 0, 1, 1, 0) + b"\x00\xf8")
            self.assertEqual(struct.unpack("!BBHHHH", recvall(s_srv, 10)), (3, 1, 0, 0, 874, 402))
            self.assertEqual(frames[-1], (874, 402, b"\x00\x00\xff\x00"))

            # Grow to 1310x602: pure DesktopSize requests full update without flashing black.
            s_srv.sendall(struct.pack("!BBH", 0, 0, 1) + struct.pack("!HHHHi", 0, 0, 1310, 602, -223))
            self.assertEqual(struct.unpack("!BBHHHH", recvall(s_srv, 10)), (3, 0, 0, 0, 1310, 602))
            self.assertEqual(len(frames), 1)
            s_srv.sendall(struct.pack("!BBH", 0, 0, 1) + struct.pack("!HHHHI", 0, 0, 1, 1, 0) + b"\xe0\x07")
            self.assertEqual(struct.unpack("!BBHHHH", recvall(s_srv, 10)), (3, 1, 0, 0, 1310, 602))
            self.assertEqual(frames[-1], (1310, 602, b"\x00\xff\x00\x00"))

            # Grow past 4 MP (iPad Pro 13" native 2752x2064), then shrink to 800x400 and send pointer input.
            s_srv.sendall(struct.pack("!BBH", 0, 0, 1) + struct.pack("!HHHHi", 0, 0, 2752, 2064, -223))
            self.assertEqual(struct.unpack("!BBHHHH", recvall(s_srv, 10)), (3, 0, 0, 0, 2752, 2064))

            s_srv.sendall(struct.pack("!BBH", 0, 0, 1) + struct.pack("!HHHHi", 0, 0, 800, 400, -223))
            self.assertEqual(struct.unpack("!BBHHHH", recvall(s_srv, 10)), (3, 0, 0, 0, 800, 400))
            self.assertEqual(self.lib.pinguin_rfb_pointer(cli, 400, 200, 1), 0)
            self.assertEqual(struct.unpack("!BBHH", recvall(s_srv, 6)), (5, 1, 400, 200))
            s_srv.sendall(struct.pack("!BBH", 0, 0, 1) + struct.pack("!HHHHI", 0, 0, 1, 1, 0) + b"\x1f\x00")
            self.assertEqual(struct.unpack("!BBHHHH", recvall(s_srv, 10)), (3, 1, 0, 0, 800, 400))
            self.assertEqual(frames[-1], (800, 400, b"\xff\x00\x00\x00"))
        finally:
            s_srv.close()
            thread.join(timeout=5)
            self.assertFalse(thread.is_alive())
            s_cli.close()
            self.lib.pinguin_rfb_free(cli)

    def test_rejects_invalid_desktop_size(self):
        s_srv, s_cli, cli, thread, _frames, _encs, _cb = self._start(800, 600)
        try:
            self.assertEqual(struct.unpack("!BBHHHH", recvall(s_srv, 10)), (3, 0, 0, 0, 800, 600))
            s_srv.sendall(struct.pack("!BBH", 0, 0, 1) + struct.pack("!HHHHi", 0, 0, 0, 600, -223))
            thread.join(timeout=5)
            self.assertFalse(thread.is_alive())
        finally:
            s_srv.close()
            s_cli.close()
            self.lib.pinguin_rfb_free(cli)


if __name__ == "__main__":
    unittest.main()
