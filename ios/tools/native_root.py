"""Build NativeRoot.tar: the guest programs the self-test and the X sessions run, with their libraries."""

from pathlib import Path
import io
import os
import struct
import tarfile

PROGRAMS = ["/usr/bin/bash", "/usr/bin/python3", "/usr/bin/grep", "/usr/bin/date", "/usr/bin/sh", "/usr/bin/dash",
            "/usr/bin/xkbcomp", "/opt/pinguin/Xtigervnc", "/opt/pinguin/xdemineur",
            # The desktop session: a window manager and small X tools.
            "/usr/bin/matchbox-window-manager", "/usr/bin/xsetroot", "/usr/bin/xmessage", "/usr/bin/xdpyinfo"]
COREUTILS = ["ls", "cat", "mkdir", "touch", "mv", "rm", "mkfifo", "sleep", "yes", "head", "readlink", "true",
             "false", "echo"]
TREES = ["/usr/lib/cargo/bin/coreutils", "/usr/share/X11", "/usr/share/xkeyboard-config-2", "/var/lib/xkb",
         # Fonts for Xft/pango clients (DejaVu only: Noto is most of Ubuntu's 57 MiB), and matchbox's themes.
         "/etc/fonts", "/usr/share/fonts/truetype/dejavu", "/usr/share/matchbox", "/usr/share/themes", "/etc/matchbox"]
FILES = ["/etc/os-release", "/usr/lib/os-release", "/etc/passwd", "/etc/group", "/etc/ld.so.cache",
         "/usr/lib/ld-linux-aarch64.so.1", "/lib", "/bin", "/sbin", "/lib64"]
PYTHON_SKIP = {"test", "idlelib", "tkinter", "turtledemo", "ensurepip", "lib2to3", "pydoc_data", "__pycache__"}
LIB_DIRS = ["/usr/lib/aarch64-linux-gnu", "/lib/aarch64-linux-gnu", "/usr/lib"]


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


def native_root(root, extras, output, python=None):
    """Writes output from the guest root directory plus extras, a map of guest path to host file. With `python`, a
    standalone CPython directory, that replaces the root's Python: iOS cannot load Ubuntu's, a fixed-address
    (ET_EXEC) program linked at 0x400000, inside the 4 GiB the host keeps unmapped."""
    with tarfile.open(output, "w", format=tarfile.GNU_FORMAT) as tar:
        if python:
            python_tree(tar, Path(python))
        libraries = python_libraries(Path(python)) if python else ()
        for guest in collect(root, ubuntu_python=python is None, libraries=libraries):
            info = tar.gettarinfo(str(root / guest.lstrip("/")), arcname=guest.lstrip("/"))
            info.uid = info.gid = 1000
            info.uname = info.gname = "deck"
            if info.isfile():
                with open(root / guest.lstrip("/"), "rb") as f:
                    tar.addfile(info, f)
            else:
                tar.addfile(info)
        for arcname, source in extras.items():
            data = Path(source).read_bytes()
            info = tarfile.TarInfo(arcname.lstrip("/"))
            info.size = len(data)
            info.mode = 0o755
            info.uid = info.gid = 1000
            tar.addfile(info, io.BytesIO(data))
    return output
