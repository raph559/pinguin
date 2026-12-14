"""A launcher's window, for the guest: an X client speaking the protocol itself (no Xlib in the guest root) that maps one
window of a fixed size (WM_NORMAL_HINTS minimum = maximum = the size, as Feral's launchers set), then stays.
    python3 x11_fixed_window.py WIDTH HEIGHT [MODE]
MODE:
    (none)    the window's background fills it, whatever size it is given
    own       draws its own size only (no background), as a program that ignores the size a window manager gives it
    follow    draws a checkerboard over any size it is given, as a program that follows it
    override  override-redirect, which no window manager places
    dialog    a dialog (_NET_WM_WINDOW_TYPE_DIALOG)
    pins      as Tomb Raider's launcher (CEF, a page of a fixed size): asks to be centred on the screen (PPosition)
              with no maximum, sets its minimum and maximum to whatever size it is given, and draws its own size
              in its top-left corner over a white background"""
import os
import socket
import struct
import sys

width, height = int(sys.argv[1]), int(sys.argv[2])
mode = sys.argv[3] if len(sys.argv) > 3 else ""
display = os.environ.get("DISPLAY", ":0").split(":")[1].split(".")[0]
s = socket.socket(socket.AF_UNIX)
s.connect(f"/tmp/.X11-unix/X{display}")


def read(n):
    data = b""
    while len(data) < n:
        chunk = s.recv(n - len(data))
        if not chunk:
            raise SystemExit("the X server closed the connection")
        data += chunk
    return data


s.sendall(struct.pack("<BxHHHHxx", 0x6C, 11, 0, 0, 0))
head = read(8)
if head[0] != 1:
    raise SystemExit("connection refused")
setup = read(struct.unpack("<H", head[6:8])[0] * 4)
id_base = struct.unpack("<I", setup[4:8])[0]
vendor_len = struct.unpack("<H", setup[16:18])[0]
formats = setup[21]
screen = 32 + (vendor_len + 3) // 4 * 4 + 8 * formats
root = struct.unpack("<I", setup[screen:screen + 4])[0]
screen_width, screen_height = struct.unpack("<HH", setup[screen + 20:screen + 24])
window, light, dark = id_base | 1, id_base | 2, id_base | 3


def request(opcode, data_byte, body):
    body += b"\0" * (-len(body) % 4)
    s.sendall(struct.pack("<BBH", opcode, data_byte, 1 + len(body) // 4) + body)


def atom(name):
    data = name.encode()
    request(16, 0, struct.pack("<HH", len(data), 0) + data)  # InternAtom, only_if_exists false
    while True:
        reply = read(32)
        if reply[0] == 1:
            return struct.unpack("<I", reply[8:12])[0]
        if reply[0] == 0:
            raise SystemExit(f"InternAtom {name}: error {reply[1]}")


# CreateWindow (InputOutput); values in mask order: CWBackPixel 0x2, CWOverrideRedirect 0x200, CWEventMask 0x800
# (Exposure 0x8000).
mask, values = 0x800, [0x8000 | (0x20000 if mode == "pins" else 0)]  # pins: StructureNotify too
if mode == "pins":
    mask, values = mask | 0x2, [0xFFFFFF] + values
elif mode not in ("own", "follow"):
    mask, values = mask | 0x2, [0x3366CC] + values
if mode == "override":
    mask, values = mask | 0x200, values[:-1] + [1, values[-1]]
request(1, 0, struct.pack("<IIhhHHHHII", window, root, 0, 0, width, height, 0, 1, 0, mask) +
        struct.pack(f"<{len(values)}I", *values))
for gc, colour in ((light, 0x3366CC), (dark, 0xCC6633)):
    request(55, 0, struct.pack("<IIII", gc, window, 0x4, colour))  # CreateGC, foreground
if mode == "dialog":
    request(18, 0, struct.pack("<IIIBxxxI", window, atom("_NET_WM_WINDOW_TYPE"), 4, 32, 1) +
            struct.pack("<I", atom("_NET_WM_WINDOW_TYPE_DIALOG")))  # ATOM
title = b"Launcher Options"
request(18, 0, struct.pack("<IIIBxxxI", window, 39, 31, 8, len(title)) + title)  # WM_NAME, STRING
# WM_NORMAL_HINTS (40), WM_SIZE_HINTS (41): PSize | PMinSize | PMaxSize, minimum = maximum = the size; pins: only
# PPosition, centred.
place = ((screen_width - width) // 2, (screen_height - height) // 2)
hints = [8 | 16 | 32, 0, 0, width, height, width, height, width, height] + [0] * 9
if mode == "pins":
    hints = [4, place[0], place[1]] + [0] * 15


def set_hints():
    request(18, 0, struct.pack("<IIIBxxxI", window, 40, 41, 32, len(hints)) + struct.pack("<18I", *hints))


set_hints()
request(8, 0, struct.pack("<I", window))  # MapWindow
print(f"fixed window 0x{window:x} {width}x{height}{' ' + mode if mode else ''} mapped", flush=True)


def fill(gc, rectangles):
    for start in range(0, len(rectangles), 4096):
        part = rectangles[start:start + 4096]
        request(70, 0, struct.pack("<II", window, gc) + b"".join(struct.pack("<hhHH", *r) for r in part))


def draw():
    if mode == "own":
        fill(light, [(0, 0, width, height)])
    elif mode == "pins":
        cells = [(x, y, 50, 50) for y in range(0, height, 50) for x in range(0, width, 50)]
        fill(light, [c for c in cells if (c[0] // 50 + c[1] // 50) % 2 == 0])
        fill(dark, [c for c in cells if (c[0] // 50 + c[1] // 50) % 2 == 1])
    elif mode == "follow":
        cells = [(x, y, 64, 64) for y in range(0, 4096, 64) for x in range(0, 4096, 64)]
        fill(light, [c for c in cells if (c[0] // 64 + c[1] // 64) % 2 == 0])
        fill(dark, [c for c in cells if (c[0] // 64 + c[1] // 64) % 2 == 1])


while True:
    event = read(32)
    if event[0] & 0x7F == 12:  # Expose: drawn again, as programs do
        draw()
    elif event[0] & 0x7F == 22 and mode == "pins":  # ConfigureNotify: the size it is given becomes its only size
        given = struct.unpack("<HH", event[20:24])
        if hints[5:9] != [given[0], given[1], given[0], given[1]]:
            hints = [4 | 16 | 32, place[0], place[1], 0, 0, given[0], given[1], given[0], given[1]] + [0] * 9
            set_hints()
