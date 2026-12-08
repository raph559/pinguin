"""Build NativeRoot.tar, the guest programs the self-test and the X sessions run with their libraries, and
NativeExtras.tar, what Pinguin itself builds, unpacked over it."""

from pathlib import Path
import io
import os
import struct
import tarfile

PROGRAMS = ["/usr/bin/bash", "/usr/bin/python3", "/usr/bin/grep", "/usr/bin/date", "/usr/bin/sh", "/usr/bin/dash",
            "/usr/bin/xkbcomp", "/opt/pinguin/Xtigervnc", "/opt/pinguin/xdemineur",
            # The desktop session: a window manager and small X tools.
            "/usr/bin/matchbox-window-manager", "/usr/bin/xsetroot", "/usr/bin/xmessage", "/usr/bin/xdpyinfo",
            "/usr/bin/xrandr",  # the session selects a mode at the display's refresh rate (PinguinEngine setScreenRefresh)
            # Commands Steam's scripts run.
            "/usr/bin/sed", "/usr/bin/awk", "/usr/bin/mawk", "/usr/bin/find", "/usr/bin/xargs", "/usr/bin/which",
            "/usr/bin/taskset", "/usr/bin/getopt", "/usr/bin/tar", "/usr/bin/gzip", "/usr/bin/xz", "/usr/bin/ps",
            "/usr/bin/pgrep", "/usr/bin/pidof", "/usr/bin/setsid", "/usr/bin/file", "/usr/bin/lsof"]
COREUTILS = ["ls", "cat", "mkdir", "touch", "mv", "rm", "mkfifo", "sleep", "yes", "head", "readlink", "true",
             "false", "echo", "uname", "basename", "dirname", "cut", "tr", "wc", "sort", "uniq", "tail", "tee", "env",
             "id", "printenv", "whoami", "ln", "cp", "chmod", "stat", "df", "du", "expr", "printf", "realpath", "mktemp", "nproc",
             "test", "[", "md5sum", "sha256sum", "timeout", "kill", "seq"]
TREES = ["/usr/lib/cargo/bin/coreutils", "/usr/share/X11", "/usr/share/xkeyboard-config-2", "/var/lib/xkb",
         # Fonts for Xft/pango clients (DejaVu only: Noto is most of Ubuntu's 57 MiB), and matchbox's themes.
         "/etc/fonts", "/usr/share/fonts/truetype/dejavu", "/usr/share/matchbox", "/usr/share/themes", "/etc/matchbox"]
FILES = ["/etc/os-release", "/usr/lib/os-release", "/etc/passwd", "/etc/group", "/etc/ld.so.cache",
         "/usr/lib/ld-linux-aarch64.so.1", "/lib", "/bin", "/sbin", "/lib64", "/etc/nsswitch.conf", "/etc/hosts"]
# Network trust for TLS clients (curl, NSS, Chromium). The app writes /etc/resolv.conf from iOS's resolver per run.
TREES += ["/etc/ssl", "/usr/share/ca-certificates"]
# Mesa's DRI loader and its software driver names (the rest of dri/ are hardware drivers); the collector follows
# libdril_dri.so to libgallium and LLVM.
FILES += ["/usr/lib/aarch64-linux-gnu/dri/swrast_dri.so", "/usr/lib/aarch64-linux-gnu/dri/kms_swrast_dri.so",
          "/usr/lib/aarch64-linux-gnu/dri/libdril_dri.so", "/usr/share/glvnd", "/usr/share/drirc.d"]
# System libraries the ARM64 Steam client (steamrtarm64, linuxarm64) loads from the root rather than ships; their own
# dependencies follow. Steam itself is downloaded on the device. From DT_NEEDED of Valve's client build 1793740892.
STEAM_LIBRARIES = ["libEGL.so.1", "libGL.so.1", "libICE.so.6", "libSDL2-2.0.so.0", "libSM.so.6", "libX11-xcb.so.1",
                   "libX11.so.6", "libXcomposite.so.1", "libXdamage.so.1", "libXext.so.6", "libXfixes.so.3",
                   "libXi.so.6", "libXinerama.so.1", "libXrandr.so.2", "libXrender.so.1", "libXtst.so.6",
                   "libasound.so.2", "libasyncns.so.0", "libatk-1.0.so.0", "libatk-bridge-2.0.so.0", "libatspi.so.0",
                   "libbrotlidec.so.1", "libbz2.so.1.0", "libcairo.so.2", "libcrypto.so.3", "libcups.so.2",
                   "libdbus-1.so.3", "libdrm.so.2", "libexpat.so.1", "libfontconfig.so.1", "libfreetype.so.6",
                   "libgbm.so.1", "libgcc_s.so.1", "libgdk_pixbuf-2.0.so.0", "libgio-2.0.so.0", "libglib-2.0.so.0",
                   "libgobject-2.0.so.0", "libgtk-x11-2.0.so.0", "libibus-1.0.so.5", "libnm.so.0", "libnspr4.so",
                   "libnss3.so", "libnssutil3.so", "libopenal.so.1", "libpango-1.0.so.0", "libpipewire-0.3.so.0",
                   "libpulse.so.0", "libsmime3.so", "libsndfile.so.1", "libssh2.so.1", "libssl.so.3", "libstdc++.so.6",
                   "libsystemd.so.0", "libudev.so.1", "libva.so.2", "libvdpau.so.1", "libxcb.so.1",
                   "libxkbcommon.so.0", "libz.so.1", "libzstd.so.1",
                   # GLX through Mesa's software renderer: Steam's client asserts without a GLX visual, and the X server
                   # loads the same DRI driver for its GLX extension.
                   "libGLX.so.0", "libGLX_mesa.so.0", "libGLdispatch.so.0",
                   # Steam's controller code loads libusb with dlopen, and tried again 600 times a second without it.
                   "libusb-1.0.so.0",
                   # NSS loads these with dlopen.
                   "libsoftokn3.so", "libfreebl3.so", "libfreeblpriv3.so", "libnssckbi.so", "libnssdbm3.so"]
PYTHON_SKIP = {"test", "idlelib", "tkinter", "turtledemo", "ensurepip", "lib2to3", "pydoc_data", "__pycache__"}
# The last one is libpulse's RUNPATH: libpulsecommon lives there (Steam's steamui.so loads libpulse).
LIB_DIRS = ["/usr/lib/aarch64-linux-gnu", "/lib/aarch64-linux-gnu", "/usr/lib", "/usr/lib/aarch64-linux-gnu/pulseaudio"]


def needed(path):
    """DT_NEEDED names of an ELF64 little-endian file, or [] when it is not one."""
    data = path.read_bytes()
    if data[:4] != b"\x7fELF" or data[4] != 2:
        return []
    phoff, = struct.unpack_from("<Q", data, 0x20)
    phentsize, phnum = struct.unpack_from("<HH", data, 0x36)
    loads, dynamic = [], None
    for i in range(phnum):
        p_type, _, p_offset, p_vaddr, _, p_filesz, _, _ = struct.unpack_from("<IIQQQQQQ", data, phoff + i * phentsize)
        if p_type == 1:
            loads.append((p_vaddr, p_offset, p_filesz))
        elif p_type == 2:
            dynamic = (p_offset, p_filesz)
    if not dynamic:
        return []

    def offset_of(vaddr):
        for start, off, size in loads:
            if start <= vaddr < start + size:
                return off + vaddr - start
        return None

    entries, strtab = [], None
    for k in range(dynamic[0], dynamic[0] + dynamic[1], 16):
        tag, value = struct.unpack_from("<qQ", data, k)
        if tag == 0:
            break
        if tag == 1:
            entries.append(value)
        elif tag == 5:
            strtab = offset_of(value)
    if strtab is None:
        return []
    return [data[strtab + v:data.index(b"\0", strtab + v)].decode() for v in entries]


def guest_of(root, host):
    return "/" + str(host.relative_to(root))


# Parts of the standalone CPython the guest does not need.
PYTHON_TREE_SKIP = ("bin/idle", "bin/pip", "bin/pydoc", "lib/libpython", "include/", "share/", "lib/pkgconfig/", "lib/libtcl", "lib/libtk",
                    "lib/itcl", "lib/tcl", "lib/tk", "lib/thread", "lib/sqlite", "lib/python3.14/config-")


def collect(root, ubuntu_python=True, libraries=()):
    """Guest paths to take from root: the programs, files and trees above, every library they need, and the
    `libraries` (DT_NEEDED names of programs that come from elsewhere)."""
    programs = [x for x in PROGRAMS if ubuntu_python or not x.startswith("/usr/bin/python3")]
    wanted, queue = set(), list(programs + FILES + [f"/usr/bin/{name}" for name in COREUTILS])
    for name in libraries:
        queue += [f"{d}/{name}" for d in LIB_DIRS if (root / d.lstrip("/") / name).exists()][:1]
    for tree in TREES:
        for dirpath, dirnames, names in os.walk(root / tree.lstrip("/")):
            queue += [guest_of(root, Path(dirpath) / n) for n in names + dirnames]
    for lib in sorted((root / "usr/lib").glob("python3.*")) if ubuntu_python else []:
        for dirpath, dirnames, names in os.walk(lib):
            dirnames[:] = [d for d in dirnames if d not in PYTHON_SKIP]
            queue += [guest_of(root, Path(dirpath) / n) for n in names]
    while queue:
        guest = queue.pop()
        host = root / guest.lstrip("/")
        if guest in wanted or not (host.exists() or host.is_symlink()):
            continue
        wanted.add(guest)
        # Keep every symlink on the way, then the file it names.
        parts = Path(guest).parts
        for i in range(2, len(parts)):
            prefix = "/" + "/".join(parts[1:i])
            if (root / prefix.lstrip("/")).is_symlink():
                queue.append(prefix)
        if host.is_symlink():
            target = os.readlink(host)
            queue.append(target if target.startswith("/") else os.path.normpath(str(Path(guest).parent / target)))
            continue
        if host.is_file():
            for name in needed(host):
                for d in LIB_DIRS:
                    if (root / d.lstrip("/") / name).exists() or (root / d.lstrip("/") / name).is_symlink():
                        queue.append(f"{d}/{name}")
                        break
    return sorted(wanted)


def python_files(python):
    """The files of a standalone CPython directory that the guest keeps."""
    for path in sorted(python.rglob("*")):
        rel = path.relative_to(python).as_posix()
        parts = rel.split("/")
        if rel.startswith(PYTHON_TREE_SKIP) or any(p in PYTHON_SKIP - {"__pycache__"} for p in parts) or "_tkinter" in parts[-1]:
            continue
        yield path, rel


def python_libraries(python):
    """Libraries the kept CPython files need from the system (glibc's libpthread/libdl/libutil/librt stubs among
    them), excluding the ones it ships."""
    own = {path.name for path, _ in python_files(python)}
    names = set()
    for path, _ in python_files(python):
        if path.is_file() and not path.is_symlink():
            names.update(needed(path))
    return sorted(names - own)


def python_tree(tar, python):
    """Adds a standalone CPython (its `python` directory) at /opt/python, and points /usr/bin/python3 at it."""
    for path, rel in python_files(python):
        info = tar.gettarinfo(str(path), arcname="opt/python/" + rel)
        info.uid = info.gid = 1000
        info.uname = info.gname = "deck"
        if info.isfile():
            with open(path, "rb") as f:
                tar.addfile(info, f)
        else:
            tar.addfile(info)
    for name in ("usr/bin/python3", "usr/bin/python3.14"):
        link = tarfile.TarInfo(name)
        link.type = tarfile.SYMTYPE
        link.linkname = "/opt/python/bin/python3.14"
        link.uid = link.gid = 1000
        tar.addfile(link)


def native_extras(extras, output, trees=None):
    """Writes output from extras, a map of guest path to host file or bytes, all executable, and trees, a map of guest
    folder to a tar archive whose contents go under it as they are (links included)."""
    with tarfile.open(output, "w", format=tarfile.GNU_FORMAT) as tar:
        for arcname, source in extras.items():
            data = source if isinstance(source, bytes) else Path(source).read_bytes()
            info = tarfile.TarInfo(arcname.lstrip("/"))
            info.size = len(data)
            info.mode = 0o755
            info.uid = info.gid = 1000
            tar.addfile(info, io.BytesIO(data))
        for folder, archive in (trees or {}).items():
            with tarfile.open(archive) as tree:
                for member in tree.getmembers():
                    name = member.name.removeprefix("./").rstrip("/")
                    if not name or name == ".":
                        continue
                    member.name = folder.strip("/") + "/" + name
                    member.uid = member.gid = 1000
                    member.uname = member.gname = "deck"
                    tar.addfile(member, tree.extractfile(member) if member.isfile() else None)
    return output


def native_root(root, output, python=None):
    """Writes output from the guest root directory. It changes only when that root or Python does, so an install to
    the phone can keep it (ios/tools/device.py). With `python`, a
    standalone CPython directory, that replaces the root's Python: iOS cannot load Ubuntu's, a fixed-address
    (ET_EXEC) program linked at 0x400000, inside the 4 GiB the host keeps unmapped."""
    with tarfile.open(output, "w", format=tarfile.GNU_FORMAT) as tar:
        if python:
            python_tree(tar, Path(python))
        libraries = list(python_libraries(Path(python)) if python else ()) + STEAM_LIBRARIES
        for guest in collect(root, ubuntu_python=python is None, libraries=libraries):
            info = tar.gettarinfo(str(root / guest.lstrip("/")), arcname=guest.lstrip("/"))
            info.uid = info.gid = 1000
            info.uname = info.gname = "deck"
            if info.isfile():
                with open(root / guest.lstrip("/"), "rb") as f:
                    tar.addfile(info, f)
            else:
                tar.addfile(info)
    return output
