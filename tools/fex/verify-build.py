"""Verify the FEX source revision and the locally patched translation units."""
import argparse
import hashlib
import re
from pathlib import Path

HERE = Path(__file__).resolve().parent
PATCHES = ("code-cache-192.patch", "sysv32.patch", "guard4k.patch", "forkbuffer.patch")
COMMIT = re.search(r"^COMMIT=([0-9a-f]{40})$", (HERE / "build-fex.sh").read_text(), re.M)[1]


def marker(name):
    patch = (HERE / name).read_bytes().replace(b"\r\n", b"\n")
    return f"PINGUIN_FEX:{COMMIT}:{name}:{hashlib.sha256(patch).hexdigest()}"


def verify(folder):
    revision = folder / "COMMIT"
    if not revision.is_file() or revision.read_text().strip() != COMMIT:
        raise SystemExit(f"Expected FEX source {COMMIT} in {folder}")
    # FEXServer links the backend but never runs the i386 allocator.
    for binary, patches in (("FEX", PATCHES), ("FEXServer", ("code-cache-192.patch", "guard4k.patch"))):
        exe = folder / binary
        if not exe.is_file():
            raise SystemExit(f"Missing {exe}")
        data = exe.read_bytes()
        for name in patches:
            if marker(name).encode() + b"\0" not in data:
                raise SystemExit(f"{exe} lacks the current {name} marker. Rebuild with tools/fex/build-fex.sh")
        print(f"{hashlib.sha256(data).hexdigest()}  {exe}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("folder", nargs="?", type=Path)
    mode.add_argument("--emit", choices=PATCHES, help="emit a marker for the patched C++ file")
    args = parser.parse_args()
    if args.emit:
        # One marker per patch, so a translation unit can hold several.
        name = re.sub(r"\W", "_", args.emit.removesuffix(".patch"))
        print(f'\n[[gnu::used, gnu::retain]] static const char PinguinPatch_{name}[] = "{marker(args.emit)}";')
    else:
        verify(args.folder)
