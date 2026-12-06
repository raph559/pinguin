import ctypes as C
import os
import shutil
import socket
import subprocess
import tempfile
import threading
import time
import unittest
from pathlib import Path

from native_helpers import BUILD, NATIVE, ROOT, build
from test_native_x11 import CALLBACK, HEIGHT, WIDTH, pinguin_linux

LIBS = ROOT / "usr/lib/aarch64-linux-gnu"
ES2GEARS = Path.home() / ".cache/pinguin/x11-debs/mesa-utils-bin/usr/bin/es2gears_x11.aarch64-linux-gnu"


def red_pixels(data):
    count = 0
    for i in range(0, len(data), 4 * 7):
        b, g, r = data[i], data[i + 1], data[i + 2]
        count += r > 120 and g < 90 and b < 90
    return count


class GLTests(unittest.TestCase):
    """es2gears_x11 through the guest libEGL/libGLESv2, rendered by the host's GLES (Mesa here, ANGLE on iOS)."""

    @classmethod
    def setUpClass(cls):
        build()
        (ROOT / "opt/pinguin/gl").mkdir(parents=True, exist_ok=True)
        for lib in ("libEGL.so.1", "libGLESv2.so.2"):
            shutil.copy2(BUILD / "gl" / lib, ROOT / "opt/pinguin/gl" / lib)
        shutil.copy2(ES2GEARS, ROOT / "opt/pinguin/es2gears_x11")
        library = BUILD / "librfb-host.so"
        subprocess.run(["cc", "-O2", "-shared", "-fPIC", "-pthread", str(NATIVE / "ios/Engine/RFB.c"), "-o", str(library)], check=True)
        cls.rfb = C.CDLL(str(library))
        cls.rfb.pinguin_rfb_new.argtypes, cls.rfb.pinguin_rfb_new.restype = [C.c_int], C.c_void_p
        cls.rfb.pinguin_rfb_run.argtypes = [C.c_void_p, CALLBACK, C.c_void_p, C.c_char_p, C.c_size_t]
        for stale in ("tmp/screen", "tmp/.X0-lock", "tmp/.X11-unix/X0"):
            try:
                (ROOT / stale).unlink()
            except FileNotFoundError:
                pass
        exported = Path(tempfile.mkdtemp(prefix="pinguin-gl-")) / "screen"
        cls.session = pinguin_linux(
            [["/opt/pinguin/Xtigervnc", ":0", "-geometry", f"{WIDTH}x{HEIGHT}", "-depth", "24", "-fp", "built-ins",
              "-SecurityTypes", "None", "-rfbport", "-1", "-rfbunixpath", "/tmp/screen", "-nolisten", "tcp",
              "-AlwaysShared", "-nocursor"],
             ["/usr/bin/env", "LD_LIBRARY_PATH=/opt/pinguin/gl", "/opt/pinguin/es2gears_x11", "-geometry",
              "300x300+50+50"]],
            env=["DISPLAY=:0"],
            options=["--wait-unix", "/tmp/.X11-unix/X0", "--export-unix", f"/tmp/screen={exported}"],
            host_libs=ROOT,
            host_env={"PINGUIN_TEST_GL": os.environ.get("PINGUIN_TEST_GL_OVERRIDE", str(LIBS)),
                      "__EGL_VENDOR_LIBRARY_DIRS": str(ROOT / "usr/share/glvnd/egl_vendor.d"),
                      "LIBGL_ALWAYS_SOFTWARE": "1", "GALLIUM_DRIVER": "softpipe"})
        cls.output = []
        threading.Thread(target=lambda: cls.output.extend(cls.session.stdout), daemon=True).start()
        deadline = time.monotonic() + 120
        while not exported.is_socket():
            if time.monotonic() > deadline or cls.session.poll() is not None:
                raise RuntimeError("Xtigervnc did not start: " + b"".join(cls.output).decode(errors="replace"))
            time.sleep(0.5)
        cls.sock = socket.socket(socket.AF_UNIX)
        cls.sock.connect(str(exported))
        cls.client = cls.rfb.pinguin_rfb_new(cls.sock.fileno())
        cls.latest = None

        def frame(_, w, h, pixels):
            cls.latest = C.string_at(pixels, w * h * 4)

        cls.callback = CALLBACK(frame)
        threading.Thread(
            target=lambda: cls.rfb.pinguin_rfb_run(cls.client, cls.callback, None, C.create_string_buffer(256), 256),
            daemon=True).start()

    @classmethod
    def tearDownClass(cls):
        cls.session.terminate()
        cls.session.wait(timeout=30)
        cls.sock.close()

    def test_es2gears_draws(self):
        deadline = time.monotonic() + 900
        while time.monotonic() < deadline:
            if self.latest and red_pixels(self.latest) > 100:
                if os.environ.get("PINGUIN_GL_FRAME"):
                    Path(os.environ["PINGUIN_GL_FRAME"]).write_bytes(self.latest)
                return
            if self.session.poll() is not None:
                break
            time.sleep(1)
        self.fail("no gears on screen: " + b"".join(self.output).decode(errors="replace")[-3000:])


if __name__ == "__main__":
    unittest.main()
