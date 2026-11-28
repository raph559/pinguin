"""Build NativeRoot.tar: the guest programs the self-test and the X sessions run, with their libraries."""

from pathlib import Path
import io
import os
import struct
import tarfile

PROGRAMS = ["/usr/bin/bash", "/usr/bin/python3", "/usr/bin/grep", "/usr/bin/date", "/usr/bin/sh", "/usr/bin/dash",
            "/usr/bin/xkbcomp", "/opt/pinguin/Xtigervnc", "/opt/pinguin/xdemineur"]
COREUTILS = ["ls", "cat", "mkdir", "touch", "mv", "rm", "mkfifo", "sleep", "yes", "head", "readlink", "true",
             "false", "echo"]
TREES = ["/usr/lib/cargo/bin/coreutils", "/usr/share/X11", "/usr/share/xkeyboard-config-2", "/var/lib/xkb"]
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


def collect(root):
    wanted, queue = set(), list(PROGRAMS + FILES + [f"/usr/bin/{name}" for name in COREUTILS])
    for tree in TREES:
        for dirpath, dirnames, names in os.walk(root / tree.lstrip("/")):
            queue += [guest_of(root, Path(dirpath) / n) for n in names + dirnames]
    for lib in sorted((root / "usr/lib").glob("python3.*")):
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


def native_root(root, extras, output):
    """Writes output from the guest root directory plus extras, a map of guest path to host file."""
    with tarfile.open(output, "w", format=tarfile.GNU_FORMAT) as tar:
        for guest in collect(root):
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
