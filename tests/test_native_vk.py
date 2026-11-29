import ctypes as C
import json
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
from test_native_x11 import CALLBACK, HEIGHT, WIDTH, mdlinux

LIBS = ROOT / "usr/lib/aarch64-linux-gnu"
VKCUBE = Path.home() / ".cache/pinguin-native/vulkan-tools/usr/bin/vkcube"


def install():
    build()
    (ROOT / "opt/pinguin/vk").mkdir(parents=True, exist_ok=True)
    for source in (BUILD / "vk/libvulkan.so.1", BUILD / "vk/vkprobe", BUILD / "vk/gldepth", VKCUBE):
        shutil.copy2(source, ROOT / "opt/pinguin/vk" / source.name)


def host_vulkan(tmp):
    """The host environment that serves the guest libvulkan from Mesa's lavapipe."""
    driver = Path(tmp) / "lvp.json"
    driver.write_text(json.dumps({"file_format_version": "1.0.0",
                                  "ICD": {"library_path": str(LIBS / "libvulkan_lvp.so"), "api_version": "1.3.0"}}))
    return {"MD_TEST_VK": str(LIBS / "libvulkan.so.1"), "VK_DRIVER_FILES": str(driver)}


def colourful_pixels(data):
    """Pixels of strong colour, as the cube's texture has and the X screen and vkcube's background do not."""
    count = 0
    for i in range(0, len(data), 4 * 7):
        b, g, r = data[i], data[i + 1], data[i + 2]
        count += max(b, g, r) - min(b, g, r) > 60
    return count


class VulkanTests(unittest.TestCase):
    """The guest libvulkan served by the host's Vulkan (Mesa's lavapipe here, MoltenVK on iOS). This covers the
    generated stubs, signatures and window system, not MoltenVK or Darwin's calling convention."""

    @classmethod
    def setUpClass(cls):
        install()

    def test_lists_and_uses_a_gpu(self):
        with tempfile.TemporaryDirectory(prefix="md-vk-") as tmp:
            session = mdlinux(
                [["/usr/bin/env", "LD_LIBRARY_PATH=/opt/pinguin/vk", "/opt/pinguin/vk/vkprobe"]],
                env=[], options=[], host_libs=ROOT, host_env=host_vulkan(tmp))
            try:
                output = session.communicate(timeout=300)[0].decode(errors="replace")
            finally:
                session.kill()
        self.assertIn("vkprobe: passed", output, output[-3000:])
        self.assertIn("filled 16384 of 16384 words", output)
        self.assertEqual(session.returncode, 0, output[-3000:])

    def test_vkcube_draws_in_a_window(self):
        self.draw(["/opt/pinguin/vk/vkcube", "--wsi", os.environ.get("MD_VK_WSI", "xcb"), "--width", "300",
                   "--height", "300"])

    def test_opengl_gears_draw_in_a_window(self):
        # OpenGL through Mesa's zink, which draws with the guest libvulkan. LIBGL_ALWAYS_SOFTWARE is only for the PC:
        # zink otherwise refuses a GPU that is a CPU, as lavapipe is.
        self.draw(["MESA_LOADER_DRIVER_OVERRIDE=zink", "GALLIUM_DRIVER=zink", "LIBGL_ALWAYS_SOFTWARE=1",
                   "/opt/pinguin/glxgears", "-geometry", "300x300"])

    def test_opengl_depth_test_works(self):
        with tempfile.TemporaryDirectory(prefix="md-vk-") as tmp:
            for stale in ("tmp/screen", "tmp/.X0-lock", "tmp/.X11-unix/X0"):
                (ROOT / stale).unlink(missing_ok=True)
            session = mdlinux(
                [["/opt/pinguin/Xtigervnc", ":0", "-geometry", f"{WIDTH}x{HEIGHT}", "-depth", "24", "-fp",
                  "built-ins", "-SecurityTypes", "None", "-rfbport", "-1", "-rfbunixpath", "/tmp/screen", "-nolisten",
                  "tcp"],
                 ["/usr/bin/env", "LD_LIBRARY_PATH=/opt/pinguin/vk", "MESA_LOADER_DRIVER_OVERRIDE=zink",
                  "GALLIUM_DRIVER=zink", "LIBGL_ALWAYS_SOFTWARE=1", "/opt/pinguin/vk/gldepth"]],
                env=["DISPLAY=:0"], options=["--wait-unix", "/tmp/.X11-unix/X0"], host_libs=ROOT,
                host_env=host_vulkan(tmp))
            output = []
            reader = threading.Thread(target=lambda: output.extend(iter(session.stdout.readline, b"")), daemon=True)
            reader.start()
            try:
                deadline = time.monotonic() + 240
                while not any(b"gldepth: offscreen" in line for line in output):
                    self.assertTrue(time.monotonic() < deadline and session.poll() is None,
                                    b"".join(output).decode(errors="replace")[-3000:])
                    time.sleep(1)
            finally:
                session.terminate()
                session.wait(timeout=30)
                reader.join(timeout=5)
        said = b"".join(line for line in output if b"gldepth:" in line).decode()
        self.assertEqual(said.count("depth test works"), 2, said)

    def draw(self, command):
        """Runs `command` (environment settings, then a program) on an X screen until it has drawn in colour."""
        library = BUILD / "librfb-host.so"
        subprocess.run(["cc", "-O2", "-shared", "-fPIC", "-pthread", str(NATIVE / "ios/App/RFB.c"), "-o", str(library)],
                       check=True)
        rfb = C.CDLL(str(library))
        rfb.md_rfb_new.argtypes, rfb.md_rfb_new.restype = [C.c_int], C.c_void_p
        rfb.md_rfb_run.argtypes = [C.c_void_p, CALLBACK, C.c_void_p, C.c_char_p, C.c_size_t]
        for stale in ("tmp/screen", "tmp/.X0-lock", "tmp/.X11-unix/X0"):
            (ROOT / stale).unlink(missing_ok=True)
        latest, output = [None], []
        with tempfile.TemporaryDirectory(prefix="md-vk-") as tmp:
            exported = Path(tmp) / "screen"
            session = mdlinux(
                [["/opt/pinguin/Xtigervnc", ":0", "-geometry", f"{WIDTH}x{HEIGHT}", "-depth", "24", "-fp",
                  "built-ins", "-SecurityTypes", "None", "-rfbport", "-1", "-rfbunixpath", "/tmp/screen", "-nolisten",
                  "tcp", "-AlwaysShared", "-nocursor"],
                 ["/usr/bin/env", "LD_LIBRARY_PATH=/opt/pinguin/vk", "MD_VK_STATS=1", *command]],
                env=["DISPLAY=:0"],
                options=["--wait-unix", "/tmp/.X11-unix/X0", "--export-unix", f"/tmp/screen={exported}"],
                host_libs=ROOT, host_env=host_vulkan(tmp))
            reader = threading.Thread(target=lambda: output.extend(session.stdout), daemon=True)
            reader.start()
            try:
                deadline = time.monotonic() + 120
                while not exported.is_socket():
                    self.assertTrue(time.monotonic() < deadline and session.poll() is None,
                                    "Xtigervnc did not start: " + b"".join(output).decode(errors="replace"))
                    time.sleep(0.5)
                sock = socket.socket(socket.AF_UNIX)
                sock.connect(str(exported))
                client = rfb.md_rfb_new(sock.fileno())

                def frame(_, w, h, pixels):
                    latest[0] = C.string_at(pixels, w * h * 4)

                callback = CALLBACK(frame)
                threading.Thread(
                    target=lambda: rfb.md_rfb_run(client, callback, None, C.create_string_buffer(256), 256),
                    daemon=True).start()
                deadline = time.monotonic() + 180
                while not (latest[0] and colourful_pixels(latest[0]) > 200):
                    self.assertTrue(time.monotonic() < deadline and session.poll() is None,
                                    "nothing drawn: " + b"".join(output).decode(errors="replace")[-3000:])
                    time.sleep(1)
                if os.environ.get("MD_VK_FRAME"):
                    Path(os.environ["MD_VK_FRAME"]).write_bytes(latest[0])
            finally:
                session.terminate()
                session.wait(timeout=30)
                reader.join(timeout=5)
                if os.environ.get("MD_VK_OUTPUT"):
                    Path(os.environ["MD_VK_OUTPUT"]).write_bytes(b"".join(output))


if __name__ == "__main__":
    unittest.main()
