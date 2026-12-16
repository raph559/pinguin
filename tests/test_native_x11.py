import ctypes as C
import os
import re
import socket
import subprocess
import tempfile
import threading
import time
import unittest
from pathlib import Path

from native_helpers import BUILD, NATIVE, ROOT, build, host_command, rfb_library

CALLBACK = C.CFUNCTYPE(None, C.c_void_p, C.c_uint, C.c_uint, C.c_void_p)
WIDTH, HEIGHT = 854, 480
# An X11 connection setup (little endian, protocol 11.0, no authorization), tried on both transports.
PROBE = """import socket
for address in ('\\0/tmp/.X11-unix/X0', '/tmp/.X11-unix/X0'):
    s = socket.socket(socket.AF_UNIX)
    s.connect(address)
    s.sendall(b'l\\x00\\x0b\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x00')
    print('X11 setup', s.recv(1)[0], flush=True)
"""


def pinguin_linux(programs, env=(), options=(), host_env=None, host_libs=None):
    """One pinguin-linux process running `programs` concurrently, as an app does. `host_libs` replaces the sysroot as
    pinguin-linux's own library root, for host libraries that need their whole distribution (Mesa)."""
    command = [*host_command(host_libs), str(BUILD / "pinguin-linux"), "--root", str(ROOT)]
    for item in env:
        command += ["--env", item]
    command += list(options) + ["--"]
    for i, argv in enumerate(programs):
        command += ([":::"] if i else []) + list(argv)
    return subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            env={**os.environ, **(host_env or {})})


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
        cls.rfb = C.CDLL(str(rfb_library()))
        cls.rfb.pinguin_rfb_new.argtypes, cls.rfb.pinguin_rfb_new.restype = [C.c_int], C.c_void_p
        cls.rfb.pinguin_rfb_pointer.argtypes = [C.c_void_p, C.c_uint16, C.c_uint16, C.c_uint8]
        cls.rfb.pinguin_rfb_run.argtypes = [C.c_void_p, CALLBACK, C.c_void_p, C.c_char_p, C.c_size_t]
        for stale in ("tmp/screen", "tmp/.X0-lock", "tmp/.X11-unix/X0"):
            try:
                (ROOT / stale).unlink()
            except FileNotFoundError:
                pass
        (ROOT / "tmp/.X11-unix").mkdir(parents=True, exist_ok=True)
        exported = Path(tempfile.mkdtemp(prefix="pinguin-x11-")) / "screen"
        cls.session = pinguin_linux(
            [["/opt/pinguin/Xtigervnc", ":0", "-geometry", f"{WIDTH}x{HEIGHT}", "-depth", "24", "-fp", "built-ins",
              "-SecurityTypes", "None", "-rfbport", "-1", "-rfbunixpath", "/tmp/screen", "-nolisten", "tcp",
              "-AlwaysShared", "-nocursor"],
             ["/opt/pinguin/xdemineur", "-geometry", "24x14+135+50", "-m", "45"],
             ["/usr/bin/python3", "-c", PROBE]],
            env=["DISPLAY=:0"], options=["--wait-unix", "/tmp/.X11-unix/X0", "--export-unix", f"/tmp/screen={exported}"])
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
        cls.frame_count = 0

        def frame(_, w, h, pixels):
            # A static screen sends no further updates: keep the latest frame for every test to look at.
            cls.latest = (w, h, C.string_at(pixels, w * h * 4))
            cls.frame_count += 1

        cls.callback = CALLBACK(frame)
        cls.viewer = threading.Thread(
            target=lambda: cls.rfb.pinguin_rfb_run(cls.client, cls.callback, None, C.create_string_buffer(256), 256),
            daemon=True)
        cls.viewer.start()

    @classmethod
    def tearDownClass(cls):
        cls.session.terminate()
        cls.session.wait(timeout=30)
        cls.sock.close()

    def log(self):
        return b"".join(self.output).decode(errors="replace")

    def get_frame(self, predicate, timeout=120):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if self.latest and predicate(self.latest[2]):
                return self.latest
            if self.session.poll() is not None:
                self.fail("the X session exited: " + self.log())
            time.sleep(0.5)
        self.fail(f"no matching frame after {self.frame_count} frames")

    def test_xvnc_serves_rfb(self):
        w, h, _ = self.get_frame(lambda d: True)
        self.assertEqual((w, h), (WIDTH, HEIGHT))

    def test_xdpyinfo_abstract_and_path(self):
        deadline = time.monotonic() + 300
        while time.monotonic() < deadline and self.log().count("X11 setup 1") < 2:
            time.sleep(0.5)
        self.assertEqual(self.log().count("X11 setup 1"), 2, self.log())

    def test_mines_flag(self):
        _, _, game = self.get_frame(lambda d: covered_tile(d) is not None, timeout=600)
        x, y = covered_tile(game)
        for mask in (4, 0):
            self.rfb.pinguin_rfb_pointer(self.client, x, y, mask)
        self.rfb.pinguin_rfb_pointer(self.client, 0, 0, 0)
        self.get_frame(lambda d: tile_pixels(d, x, y).count(b"\x00\x00\xff") >= 3, timeout=120)


class WindowTitleTests(unittest.TestCase):
    """pinguin_native_x11_window_titles (core/xinput.c), which the app's sessions use to log each window that
    appears, against matchbox's client list."""

    def test_titles_of_managed_windows(self):
        build()
        work = Path(tempfile.mkdtemp(prefix="pinguin-titles-"))
        # The engine's pinguin_native_connect_unix is not called here: the test connects the socket itself.
        (work / "stub.c").write_text("int pinguin_native_connect_unix(const char *path) { (void)path; return -1; }\n")
        library = work / "libxinput-host.so"
        subprocess.run(["cc", "-O2", "-shared", "-fPIC", "-pthread", "-I", str(NATIVE / "include"),
                        "-I", str(NATIVE / "core"), "-I", str(NATIVE / "host"), str(NATIVE / "core/xinput.c"),
                        str(work / "stub.c"), "-o", str(library)], check=True)
        xinput = C.CDLL(str(library))
        xinput.pinguin_native_x11_window_titles.argtypes = [C.c_int, C.c_char_p, C.c_size_t]
        for stale in ("tmp/screen", "tmp/.X0-lock", "tmp/.X11-unix/X0"):
            try:
                (ROOT / stale).unlink()
            except FileNotFoundError:
                pass
        (ROOT / "tmp/.X11-unix").mkdir(parents=True, exist_ok=True)
        exported = work / "X0"
        session = pinguin_linux(
            [["/opt/pinguin/Xtigervnc", ":0", "-geometry", f"{WIDTH}x{HEIGHT}", "-depth", "24", "-fp", "built-ins",
              "-SecurityTypes", "None", "-rfbport", "-1", "-rfbunixpath", "/tmp/screen", "-nolisten", "tcp"],
             ["/usr/bin/matchbox-window-manager", "-use_titlebar", "no"],
             ["/usr/bin/xmessage", "-title", "Pinguin title test", "hello"]],
            env=["DISPLAY=:0"],
            options=["--wait-unix", "/tmp/.X11-unix/X0", "--export-unix", f"/tmp/.X11-unix/X0={exported}"])
        output = []
        threading.Thread(target=lambda: output.extend(session.stdout), daemon=True).start()
        try:
            titles = b""
            deadline = time.monotonic() + 300
            while time.monotonic() < deadline and b"Pinguin title test\n" not in titles:
                if session.poll() is not None:
                    self.fail("the X session exited: " + b"".join(output).decode(errors="replace"))
                if exported.is_socket():
                    with socket.socket(socket.AF_UNIX) as s:
                        s.connect(str(exported))
                        out = C.create_string_buffer(4096)
                        if xinput.pinguin_native_x11_window_titles(s.fileno(), out, len(out)) > 0:
                            titles = out.value
                time.sleep(1)
            self.assertIn(b"Pinguin title test\n", titles, b"".join(output).decode(errors="replace"))
        finally:
            session.terminate()
            session.wait(timeout=30)


class ShownAreaTests(unittest.TestCase):
    """pinguin_native_x11_shown_area (core/xinput.c): the app shows only the box around the windows when they leave
    part of the screen empty (a game's 512x512 splash), and the whole screen once a window covers it."""

    def test_box_around_a_small_window_then_the_whole_screen(self):
        build()
        work = Path(tempfile.mkdtemp(prefix="pinguin-area-"))
        (work / "stub.c").write_text("int pinguin_native_connect_unix(const char *path) { (void)path; return -1; }\n")
        library = work / "libxinput-host.so"
        subprocess.run(["cc", "-O2", "-shared", "-fPIC", "-pthread", "-I", str(NATIVE / "include"),
                        "-I", str(NATIVE / "core"), "-I", str(NATIVE / "host"), str(NATIVE / "core/xinput.c"),
                        str(work / "stub.c"), "-o", str(library)], check=True)
        xinput = C.CDLL(str(library))
        xinput.pinguin_native_x11_shown_area.argtypes = [C.c_int] + [C.POINTER(C.c_int)] * 4
        for stale in ("tmp/screen", "tmp/.X0-lock", "tmp/.X11-unix/X0", "tmp/pinguin-area-second"):
            try:
                (ROOT / stale).unlink()
            except FileNotFoundError:
                pass
        (ROOT / "tmp/.X11-unix").mkdir(parents=True, exist_ok=True)
        exported = work / "X0"
        # No window manager: each window stays where and as big as its program asks.
        script = ("while [ ! -e /tmp/.X11-unix/X0 ]; do sleep 1; done; "
                  "xmessage -geometry 300x200+40+30 small & "
                  "while [ ! -e /tmp/pinguin-area-second ]; do sleep 1; done; "
                  f"xmessage -geometry {WIDTH}x{HEIGHT}+0+0 whole")
        session = pinguin_linux(
            [["/opt/pinguin/Xtigervnc", ":0", "-geometry", f"{WIDTH}x{HEIGHT}", "-depth", "24", "-fp", "built-ins",
              "-SecurityTypes", "None", "-rfbport", "-1", "-rfbunixpath", "/tmp/screen", "-nolisten", "tcp"],
             ["/bin/sh", "-c", script]],
            env=["DISPLAY=:0"],
            options=["--export-unix", f"/tmp/.X11-unix/X0={exported}"])
        output = []
        threading.Thread(target=lambda: output.extend(session.stdout), daemon=True).start()

        def area():
            if not exported.is_socket():
                return None
            box = [C.c_int() for _ in range(4)]
            with socket.socket(socket.AF_UNIX) as s:
                s.connect(str(exported))
                found = xinput.pinguin_native_x11_shown_area(s.fileno(), *[C.byref(v) for v in box])
            return found, [v.value for v in box]

        def wait_for(predicate, what):
            deadline, seen = time.monotonic() + 300, None
            while time.monotonic() < deadline:
                if session.poll() is not None:
                    self.fail("the X session exited: " + b"".join(output).decode(errors="replace"))
                seen = area()
                if seen and predicate(seen):
                    return seen
                time.sleep(1)
            self.fail(f"{what}: last {seen}; " + b"".join(output).decode(errors="replace")[-3000:])

        try:
            found, (x, y, w, h) = wait_for(lambda a: a[0] == 1, "no box around the small window")
            self.assertEqual((x, y), (40, 30))
            self.assertGreaterEqual(w, 300)
            self.assertGreaterEqual(h, 200)
            self.assertLess(w, 320)
            self.assertLess(h, 220)
            (ROOT / "tmp/pinguin-area-second").touch()
            wait_for(lambda a: a[0] == 0, "the whole screen once a window covers it")
        finally:
            session.terminate()
            session.wait(timeout=30)
            (ROOT / "tmp/pinguin-area-second").unlink(missing_ok=True)

    def test_launcher_windows_under_matchbox(self):
        # The window manager the app runs (matchbox-window-manager -use_titlebar no) stretches every application
        # window to the screen, fixed-size launchers included (Tomb Raider's Feral launcher). A program that keeps
        # drawing at its own size is shown at that size; one that draws over all it is given fills the screen. An
        # override-redirect window stays where it is, a dialog is centred in a frame: both are shown at their size.
        build()
        work = Path(tempfile.mkdtemp(prefix="pinguin-launcher-"))
        (work / "stub.c").write_text("int pinguin_native_connect_unix(const char *path) { (void)path; return -1; }\n")
        library = work / "libxinput-host.so"
        subprocess.run(["cc", "-O2", "-shared", "-fPIC", "-pthread", "-I", str(NATIVE / "include"),
                        "-I", str(NATIVE / "core"), "-I", str(NATIVE / "host"), str(NATIVE / "core/xinput.c"),
                        str(work / "stub.c"), "-o", str(library)], check=True)
        xinput = C.CDLL(str(library))
        xinput.pinguin_native_x11_shown_area.argtypes = [C.c_int] + [C.POINTER(C.c_int)] * 4
        xinput.pinguin_native_x11_shown_area_why.argtypes = [C.c_int] + [C.POINTER(C.c_int)] * 4 + [C.c_char_p,
                                                                                                  C.c_size_t]
        modes = ("own", "follow", "override", "dialog", "pins")
        flags = [ROOT / f"tmp/pinguin-launcher-{m}" for m in modes]
        for stale in ["tmp/screen", "tmp/.X0-lock", "tmp/.X11-unix/X0"] + [str(f.relative_to(ROOT)) for f in flags]:
            (ROOT / stale).unlink(missing_ok=True)
        (ROOT / "tmp/.X11-unix").mkdir(parents=True, exist_ok=True)
        (ROOT / "opt/pinguin").mkdir(parents=True, exist_ok=True)
        (ROOT / "opt/pinguin/x11_fixed_window.py").write_bytes((NATIVE / "tests/x11_fixed_window.py").read_bytes())
        exported = work / "X0"
        # Each window in turn: the next once the test has seen the box of this one (its flag file).
        script = ("while [ ! -e /tmp/.X11-unix/X0 ]; do sleep 1; done; "
                  "/usr/bin/matchbox-window-manager -use_titlebar no & sleep 2; " +
                  "".join(f"/usr/bin/python3 /opt/pinguin/x11_fixed_window.py 400 300 {m} & window=$!; "
                          f"while [ ! -e /tmp/pinguin-launcher-{m} ]; do sleep 1; done; kill $window; wait $window; "
                          for m in modes) + "sleep 600")
        session = pinguin_linux(
            [["/opt/pinguin/Xtigervnc", ":0", "-geometry", f"{WIDTH}x{HEIGHT}", "-depth", "24", "-fp", "built-ins",
              "-SecurityTypes", "None", "-rfbport", "-1", "-rfbunixpath", "/tmp/screen", "-nolisten", "tcp"],
             ["/bin/sh", "-c", script]],
            env=["DISPLAY=:0"],
            options=["--export-unix", f"/tmp/.X11-unix/X0={exported}"])
        output = []
        threading.Thread(target=lambda: output.extend(session.stdout), daemon=True).start()

        def area():
            if not exported.is_socket():
                return None
            box = [C.c_int() for _ in range(4)]
            why = C.create_string_buffer(1024)
            with socket.socket(socket.AF_UNIX) as s:
                s.connect(str(exported))
                found = xinput.pinguin_native_x11_shown_area_why(s.fileno(), *[C.byref(v) for v in box], why, 1024)
            area.why = why.value.decode()  # what each window counted for, as the app logs it
            return found, tuple(v.value for v in box)

        def wait_for(mode, predicate, what):
            deadline, seen = time.monotonic() + 300, None
            while time.monotonic() < deadline:
                if session.poll() is not None:
                    self.fail("the X session exited: " + b"".join(output).decode(errors="replace"))
                said = b"".join(output)
                if f"{mode} mapped".encode() in said:
                    time.sleep(3)  # matchbox places it, the program draws
                    seen = area()
                    if seen and predicate(seen):
                        return seen
                time.sleep(1)
            self.fail(f"{mode}: {what}: last {seen}; " + b"".join(output).decode(errors="replace")[-3000:])

        def centred(a):
            found, (x, y, w, h) = a
            return found == 1 and x > 0 and y > 0 and 400 <= w <= 420 and 300 <= h <= 330

        expected = {"own": (lambda a: a == (1, (0, 0, 400, 300)), "its own size, from the top-left corner"),
                    "follow": (lambda a: a[0] == 0, "the whole screen"),
                    "override": (lambda a: a == (1, (0, 0, 400, 300)), "where and as big as it is"),
                    "dialog": (centred, "its frame, centred"),
                    # Tomb Raider's launcher: asked to be centred, was stretched, then pinned its size hints to the
                    # stretched size; its page stays 930x640 in the top-left corner over a white background.
                    "pins": (lambda a: a == (1, (0, 0, 400, 300)), "its own size, from where it asked to be centred")}
        reasons = {}
        try:
            for mode, flag in zip(modes, flags):
                wait_for(mode, *expected[mode])
                reasons[mode] = area.why
                flag.touch()
        finally:
            session.terminate()
            session.wait(timeout=30)
            for flag in flags:
                flag.unlink(missing_ok=True)
        self.assertRegex(reasons["own"], r"max 400x300: 400x300\+0\+0", reasons)
        self.assertRegex(reasons["follow"], r"no (max|hints)", reasons)
        self.assertRegex(reasons["pins"], r"placed at \d+,\d+: centred 400x300: 400x300\+0\+0", reasons)


class ResizeTests(unittest.TestCase):
    """pinguin_native_x11_resize (core/xinput.c), which an app calls to change the X screen's shape, keeps the refresh
    rate of the mode shown: the session selects one at the display's rate, and Xtigervnc's own modes are 60 Hz. Guest
    programs are offered the screen's size alone."""

    def app(self):
        """core/xinput.c built for this machine, as the app calls it, and the host path the guest's X socket is exported
        at (--export-unix)."""
        build()
        work = Path(tempfile.mkdtemp(prefix="pinguin-resize-"))
        (work / "stub.c").write_text(r"""#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
int pinguin_native_connect_unix(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    strncpy(a.sun_path, path, sizeof(a.sun_path) - 1);
    if (fd >= 0 && connect(fd, (struct sockaddr *)&a, sizeof(a))) { close(fd); fd = -1; }
    return fd;
}
""")
        library = work / "libxinput-host.so"
        subprocess.run(["cc", "-O2", "-shared", "-fPIC", "-pthread", "-I", str(NATIVE / "include"),
                        "-I", str(NATIVE / "core"), "-I", str(NATIVE / "host"), str(NATIVE / "core/xinput.c"),
                        str(work / "stub.c"), "-o", str(library)], check=True)
        xinput = C.CDLL(str(library))
        xinput.pinguin_native_x11_input_open.argtypes = [C.c_char_p]
        xinput.pinguin_native_x11_resize.argtypes = [C.c_int, C.c_int]
        for stale in ("tmp/screen", "tmp/.X0-lock", "tmp/.X11-unix/X0", "tmp/list-modes"):
            try:
                (ROOT / stale).unlink()
            except FileNotFoundError:
                pass
        (ROOT / "tmp/.X11-unix").mkdir(parents=True, exist_ok=True)
        return xinput, work / "X0"

    def test_resize_keeps_refresh_rate(self):
        xinput, exported = self.app()
        # The session's mode at 120 Hz, as PinguinEngine setScreenRefresh makes it, then the shown mode every second.
        script = ("xrandr --newmode 640x480_120 48.768 640 688 720 800 480 483 488 508 -hsync +vsync && "
                  "xrandr --addmode VNC-0 640x480_120 && xrandr --output VNC-0 --mode 640x480_120 && echo RATE-SET; "
                  "while :; do xrandr | grep '[*]' | sed 's/^ */MODE /'; sleep 1; done")
        session = pinguin_linux(
            [["/opt/pinguin/Xtigervnc", ":0", "-geometry", "640x480", "-depth", "24", "-fp", "built-ins",
              "-SecurityTypes", "None", "-rfbport", "-1", "-rfbunixpath", "/tmp/screen", "-nolisten", "tcp"],
             ["/bin/sh", "-c", "while [ ! -e /tmp/.X11-unix/X0 ]; do sleep 1; done; " + script]],
            env=["DISPLAY=:0"],
            options=["--export-unix", f"/tmp/.X11-unix/X0={exported}"])
        output = []
        threading.Thread(target=lambda: output.extend(session.stdout), daemon=True).start()

        def text():
            return b"".join(output).decode(errors="replace")

        def wait_for(predicate, what):
            deadline = time.monotonic() + 300
            while time.monotonic() < deadline:
                if predicate(text()):
                    return
                if session.poll() is not None:
                    self.fail("the X session exited: " + text())
                time.sleep(0.5)
            self.fail(f"no {what}: " + text())

        try:
            wait_for(lambda s: "RATE-SET" in s, "120 Hz mode")
            self.assertEqual(xinput.pinguin_native_x11_input_open(str(exported).encode()), 0, text())
            for width, name in ((600, "600x480_120"), (640, "640x480_120")):
                start = len(text())
                self.assertEqual(xinput.pinguin_native_x11_resize(width, 480), 0, text())
                wait_for(lambda s: any(line.startswith("MODE ") and line.split()[1:2] == [name] and "*" in line
                                       for line in s[start:].splitlines()), f"{name} shown")
        finally:
            session.terminate()
            session.wait(timeout=30)


    def test_programs_are_offered_the_screens_size_alone(self):
        # Tomb Raider's menu offered 2360x1640, the size the session started at, under a screen the app had made 1368x950
        # (iPad build 346), and the game rendered at it. Xtigervnc keeps that size and its common ones (up to 1920x1200)
        # among its output's modes, and the sizes the app made before stay there: RandR lists a guest program the
        # screen's size alone (core/x11_modes.c), as gamescope does, while the app still finds every mode.
        xinput, exported = self.app()
        script = ("while :; do while [ ! -e /tmp/list-modes ]; do sleep 0.2; done; rm /tmp/list-modes; echo LIST; xrandr; "
                  "echo END; done")
        session = pinguin_linux(
            [["/opt/pinguin/Xtigervnc", ":0", "-geometry", f"{WIDTH}x{HEIGHT}", "-depth", "24", "-fp", "built-ins",
              "-SecurityTypes", "None", "-rfbport", "-1", "-rfbunixpath", "/tmp/screen", "-nolisten", "tcp"],
             ["/bin/sh", "-c", "while [ ! -e /tmp/.X11-unix/X0 ]; do sleep 1; done; " + script]],
            env=["DISPLAY=:0"],
            options=["--export-unix", f"/tmp/.X11-unix/X0={exported}"])
        output = []
        threading.Thread(target=lambda: output.extend(session.stdout), daemon=True).start()

        def text():
            return b"".join(output).decode(errors="replace")

        def offered():
            """The sizes of the output's modes in a new listing by xrandr, a guest program."""
            start = len(text())
            (ROOT / "tmp/list-modes").write_text("")
            deadline = time.monotonic() + 120
            while "END" not in text()[start:]:
                self.assertTrue(time.monotonic() < deadline and session.poll() is None, text()[-3000:])
                time.sleep(0.2)
            sizes, listing = [], False
            for line in text()[start:].splitlines():
                if line.startswith("VNC-0 "):
                    listing = True
                elif listing and re.match(r"   \d+x\d+", line):
                    sizes.append(re.match(r"   (\d+x\d+)", line)[1])
                else:
                    listing = False
            return sizes

        try:
            deadline = time.monotonic() + 120
            while not (ROOT / "tmp/.X11-unix/X0").exists():
                self.assertTrue(time.monotonic() < deadline and session.poll() is None, text()[-3000:])
                time.sleep(0.5)
            self.assertEqual(set(offered()), {f"{WIDTH}x{HEIGHT}"}, text()[-3000:])
            self.assertEqual(xinput.pinguin_native_x11_input_open(str(exported).encode()), 0, text())
            # Smaller than the session's start, one of Xtigervnc's own sizes, then the start again: the app finds them.
            for width, height in ((640, 480), (1024, 768), (WIDTH, HEIGHT)):
                self.assertEqual(xinput.pinguin_native_x11_resize(width, height), 0, text()[-3000:])
                self.assertEqual(set(offered()), {f"{width}x{height}"}, text()[-3000:])
            self.assertRegex(text(), r"x11: pid \d+ is offered the X screen's \d+x\d+ alone among RandR's modes "
                                     r"\(\d+ others hidden\)")
        finally:
            session.terminate()
            session.wait(timeout=30)



class IdleTests(unittest.TestCase):
    """What an idle session costs the host: each guest thread blocked in poll, select or epoll on host fds alone wakes
    at most every 50 ms (core/sys_fs.c pinguin_poll_slice_ms), not every 2 ms."""

    def test_an_idle_x_session_rarely_wakes_the_host(self):
        # The X server, the window manager and an idle client: 1390 wakeups a second (three threads in ppoll, each
        # every 2.2 ms) and 3 % of a core under qemu before, 79 and 0.3 % since. On the phone every one of them is a
        # core woken, and Steam keeps dozens of threads in such waits.
        build()
        for stale in ("tmp/screen", "tmp/.X0-lock", "tmp/.X11-unix/X0"):
            (ROOT / stale).unlink(missing_ok=True)
        (ROOT / "tmp/.X11-unix").mkdir(parents=True, exist_ok=True)
        session = pinguin_linux(
            [["/opt/pinguin/Xtigervnc", ":0", "-geometry", f"{WIDTH}x{HEIGHT}", "-depth", "24", "-fp", "built-ins",
              "-SecurityTypes", "None", "-rfbport", "-1", "-rfbunixpath", "/tmp/screen", "-nolisten", "tcp"],
             ["/usr/bin/matchbox-window-manager", "-use_titlebar", "no"],
             ["/opt/pinguin/xdemineur"]],
            env=["DISPLAY=:0"], options=["--wait-unix", "/tmp/.X11-unix/X0"])
        output = []
        threading.Thread(target=lambda: output.extend(session.stdout), daemon=True).start()

        def switches():
            total = 0
            for tid in os.listdir(f"/proc/{session.pid}/task"):
                try:
                    status = open(f"/proc/{session.pid}/task/{tid}/status").read()
                except OSError:
                    continue
                total += sum(int(line.split()[1]) for line in status.splitlines() if "ctxt_switches" in line)
            return total

        try:
            time.sleep(20)  # started, drawn, then idle
            self.assertIsNone(session.poll(), b"".join(output).decode(errors="replace")[-3000:])
            before, start = switches(), time.monotonic()
            time.sleep(10)
            rate = (switches() - before) / (time.monotonic() - start)
        finally:
            session.terminate()
            session.wait(timeout=30)
        self.assertLess(rate, 300, f"{rate:.0f} wakeups a second: " + b"".join(output).decode(errors="replace")[-2000:])


if __name__ == "__main__":
    unittest.main()
