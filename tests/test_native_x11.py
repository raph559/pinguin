import ctypes as C
import os
import socket
import subprocess
import threading
import time
import unittest
from pathlib import Path

from native_helpers import BUILD, NATIVE, QEMU, ROOT, SYSROOT, build

IOS = NATIVE.parent
CALLBACK = C.CFUNCTYPE(None, C.c_void_p, C.c_uint, C.c_uint, C.c_void_p)
WIDTH, HEIGHT = 854, 480


def mdlinux(argv, env=()):
    command = [QEMU, "-L", str(SYSROOT / "usr/aarch64-linux-gnu"), str(BUILD / "mdlinux"), "--root", str(ROOT)]
    for item in env:
        command += ["--env", item]
    return subprocess.Popen(command + ["--", *argv], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)


def tile_pixels(data, x, y):
    return [data[(row * WIDTH + col) * 4:(row * WIDTH + col) * 4 + 3]
            for row in range(y - 8, y + 9) for col in range(x - 8, x + 9)]


def covered_tile(data):
    for col in range(24):
        for row in range(14):
            x, y = 160 + 21 * col, 141 + 21 * row
            if tile_pixels(data, x, y).count(b"\xff\xff\xff") >= 12:
                return x, y
    return None


class X11Tests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build()
        library = BUILD / "librfb-host.so"
        subprocess.run(["cc", "-O2", "-shared", "-fPIC", "-pthread", str(IOS / "App/RFB.c"), "-o", str(library)], check=True)
        cls.rfb = C.CDLL(str(library))
        cls.rfb.md_rfb_new.argtypes, cls.rfb.md_rfb_new.restype = [C.c_int], C.c_void_p
        cls.rfb.md_rfb_pointer.argtypes = [C.c_void_p, C.c_uint16, C.c_uint16, C.c_uint8]
        cls.rfb.md_rfb_run.argtypes = [C.c_void_p, CALLBACK, C.c_void_p, C.c_char_p, C.c_size_t]
        for stale in ("tmp/screen", "tmp/.X0-lock", "tmp/.X11-unix/X0"):
            try:
                (ROOT / stale).unlink()
            except FileNotFoundError:
                pass
        (ROOT / "tmp/.X11-unix").mkdir(parents=True, exist_ok=True)
        cls.server = mdlinux(["/opt/pinguin/Xtigervnc", ":0", "-geometry", f"{WIDTH}x{HEIGHT}", "-depth", "24",
                              "-fp", "built-ins", "-SecurityTypes", "None", "-rfbport", "-1", "-rfbunixpath",
                              "/tmp/screen", "-nolisten", "tcp", "-AlwaysShared", "-nocursor"])
        screen = ROOT / "tmp/screen"
        deadline = time.monotonic() + 120
        while not screen.is_socket():
            if time.monotonic() > deadline or cls.server.poll() is not None:
                raise RuntimeError("Xtigervnc did not start: " + cls.server.stdout.read().decode(errors="replace"))
            time.sleep(0.5)
        cls.sock = socket.socket(socket.AF_UNIX)
        cls.sock.connect(str(screen))
        cls.client = cls.rfb.md_rfb_new(cls.sock.fileno())
        cls.latest = None
        cls.frame_count = 0

        def frame(_, w, h, pixels):
            # A static screen sends no further updates: keep the latest frame for every test to look at.
            cls.latest = (w, h, C.string_at(pixels, w * h * 4))
            cls.frame_count += 1

        cls.callback = CALLBACK(frame)
        cls.viewer = threading.Thread(
            target=lambda: cls.rfb.md_rfb_run(cls.client, cls.callback, None, C.create_string_buffer(256), 256),
            daemon=True)
        cls.viewer.start()

    @classmethod
    def tearDownClass(cls):
        cls.server.terminate()
        cls.server.wait(timeout=30)
        cls.sock.close()

    def get_frame(self, predicate, timeout=120, process=None):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if self.latest and predicate(self.latest[2]):
                return self.latest
            if process is not None and process.poll() is not None:
                self.fail("the X client exited: " + process.stdout.read().decode(errors="replace"))
            time.sleep(0.5)
        self.fail(f"no matching frame after {self.frame_count} frames")

    def test_xvnc_serves_rfb(self):
        w, h, _ = self.get_frame(lambda d: True)
        self.assertEqual((w, h), (WIDTH, HEIGHT))

    def test_xdpyinfo_abstract_and_path(self):
        # An X11 connection setup (little endian, protocol 11.0, no authorization) on both transports.
        setup = b"l\x00\x0b\x00\x00\x00\x00\x00\x00\x00\x00\x00"
        script = ("import socket\n"
                  f"setup = {setup!r}\n"
                  "for address in ('\\0/tmp/.X11-unix/X0', '/tmp/.X11-unix/X0'):\n"
                  "    s = socket.socket(socket.AF_UNIX)\n"
                  "    s.connect(address)\n"
                  "    s.sendall(setup)\n"
                  "    print(s.recv(1)[0])\n")
        process = mdlinux(["/usr/bin/python3", "-c", script])
        output = process.communicate(timeout=300)[0]
        self.assertEqual(output.split()[-2:], [b"1", b"1"], output)

    def test_mines_flag(self):
        mines = mdlinux(["/opt/pinguin/xdemineur", "-geometry", "24x14+135+50", "-m", "45"], env=["DISPLAY=:0"])
        try:
            _, _, game = self.get_frame(lambda d: covered_tile(d) is not None, timeout=600, process=mines)
            x, y = covered_tile(game)
            for mask in (4, 0):
                self.rfb.md_rfb_pointer(self.client, x, y, mask)
            self.rfb.md_rfb_pointer(self.client, 0, 0, 0)
            self.get_frame(lambda d: tile_pixels(d, x, y).count(b"\x00\x00\xff") >= 3, timeout=120)
        finally:
            mines.terminate()
            mines.wait(timeout=30)


if __name__ == "__main__":
    unittest.main()
