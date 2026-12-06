"""Runs an X session under pinguin-linux on the PC and records what it shows, for bring-up of large programs.

    python3 tools/session.py --seconds 600 --out /tmp/steam -- /path/in/root/program args...

Starts Xtigervnc and the program in one pinguin-linux process (as an app does), saves a PNG of the screen every
--every seconds to OUT/screen-NNN.png, and writes the whole log to OUT/log.txt. Extra guest environment comes from
--env K=V; GL clients get the guest GLES/EGL libraries and Mesa on the host with --gl.
"""

import argparse
import ctypes as C
import os
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zlib
from pathlib import Path

TESTS = Path(__file__).resolve().parents[1] / "tests"
sys.path.insert(0, str(TESTS))
from native_helpers import BUILD, NATIVE, ROOT, build  # noqa: E402
from test_native_x11 import CALLBACK, pinguin_linux  # noqa: E402


def png(path, w, h, bgra):
    rows = b"".join(b"\0" + bytes(x for i in range(w) for x in (bgra[(r * w + i) * 4 + 2], bgra[(r * w + i) * 4 + 1],
                                                              bgra[(r * w + i) * 4]))
                    for r in range(h))

    def chunk(kind, body):
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))

    path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) +
                     chunk(b"IDAT", zlib.compress(rows, 1)) + chunk(b"IEND", b""))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--seconds", type=int, default=300)
    parser.add_argument("--every", type=int, default=60)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--env", action="append", default=[])
    parser.add_argument("--geometry", default="1280x800")
    parser.add_argument("--gl", action="store_true")
    parser.add_argument("program", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    program = args.program[1:] if args.program[:1] == ["--"] else args.program
    args.out.mkdir(parents=True, exist_ok=True)
    build()
    width, height = (int(v) for v in args.geometry.split("x"))
    library = BUILD / "librfb-host.so"
    subprocess.run(["cc", "-O2", "-shared", "-fPIC", "-pthread", str(NATIVE / "ios/Engine/RFB.c"), "-o", str(library)],
                   check=True)
    rfb = C.CDLL(str(library))
    rfb.pinguin_rfb_new.argtypes, rfb.pinguin_rfb_new.restype = [C.c_int], C.c_void_p
    rfb.pinguin_rfb_run.argtypes = [C.c_void_p, CALLBACK, C.c_void_p, C.c_char_p, C.c_size_t]
    for stale in ("tmp/screen", "tmp/.X0-lock", "tmp/.X11-unix/X0"):
        try:
            (ROOT / stale).unlink()
        except FileNotFoundError:
            pass
    (ROOT / "dev/shm").mkdir(parents=True, exist_ok=True)  # POSIX shared memory (shm_open)
    exported = Path(tempfile.mkdtemp(prefix="pinguin-session-")) / "screen"
    host_env, host_libs = {}, None
    if args.gl:
        libs = ROOT / "usr/lib/aarch64-linux-gnu"
        host_libs = ROOT
        host_env = {"PINGUIN_TEST_GL": str(libs), "__EGL_VENDOR_LIBRARY_DIRS": str(ROOT / "usr/share/glvnd/egl_vendor.d"),
                    "LIBGL_ALWAYS_SOFTWARE": "1", "GALLIUM_DRIVER": "softpipe"}
    host_env["PINGUIN_NATIVE_STATS"] = "1"
    session = pinguin_linux(
        [["/opt/pinguin/Xtigervnc", ":0", "-geometry", args.geometry, "-depth", "24", "-fp", "built-ins",
          "-SecurityTypes", "None", "-rfbport", "-1", "-rfbunixpath", "/tmp/screen", "-nolisten", "tcp",
          "-AlwaysShared", "-nocursor"], program],
        env=["DISPLAY=:0", "HOME=/home/deck"] + args.env,
        options=["--cwd", "/home/deck", "--wait-unix", "/tmp/.X11-unix/X0", "--export-unix", f"/tmp/screen={exported}"],
        host_env=host_env, host_libs=host_libs)
    log = open(args.out / "log.txt", "wb")
    def copy_log():
        for line in session.stdout:
            log.write(line)
            log.flush()

    threading.Thread(target=copy_log, daemon=True).start()
    deadline = time.monotonic() + 120
    while not exported.is_socket():
        if time.monotonic() > deadline or session.poll() is not None:
            sys.exit("the X server did not start; see " + str(args.out / "log.txt"))
        time.sleep(0.5)
    sock = socket.socket(socket.AF_UNIX)
    sock.connect(str(exported))
    client = rfb.pinguin_rfb_new(sock.fileno())
    latest = {}

    def frame(_, w, h, pixels):
        latest["frame"] = (w, h, C.string_at(pixels, w * h * 4))

    callback = CALLBACK(frame)
    threading.Thread(target=lambda: rfb.pinguin_rfb_run(client, callback, None, C.create_string_buffer(256), 256),
                     daemon=True).start()
    started = time.monotonic()
    shot = 0
    while time.monotonic() - started < args.seconds and session.poll() is None:
        time.sleep(min(args.every, args.seconds))
        if "frame" in latest:
            w, h, data = latest["frame"]
            png(args.out / f"screen-{shot:03d}.png", w, h, data)
            print(f"{time.monotonic() - started:.0f} s: screen-{shot:03d}.png", flush=True)
            shot += 1
    session.terminate()
    try:
        session.wait(timeout=30)
    except subprocess.TimeoutExpired:
        session.kill()
    log.close()


if __name__ == "__main__":
    main()
