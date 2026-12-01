"""Makes the bench's Minecraft 1.7.10 world (Pinguin's Bench button): the official server generates it from a fixed
seed, the area around its spawn included, with no daylight cycle, no mob spawning, noon and clear weather; then
level.dat names it "Pinguin Bench", allows commands, sets creative mode and puts the player at the spawn, looking
north (without a player of its own, Minecraft places one anywhere within 10 blocks of the spawn, at random). The world
is the same on every device, so benches compare. Running the server means accepting Minecraft's EULA (eula.txt), as
anyone running Mojang's server does.

usage: bench_world.py <minecraft_server.1.7.10.jar> <java> <output .tar>"""
import gzip
import zlib
import hashlib
import io
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import time
from pathlib import Path

SERVER_SHA1 = "952438ac4e01b4d115c5fc38f891710c4941df29"  # Mojang's minecraft_server.1.7.10.jar
SEED = 20261202
NAME = "Pinguin Bench"
COMMANDS = ["gamerule doDaylightCycle false", "gamerule doMobSpawning false", "gamerule doFireTick false",
            "gamerule mobGriefing false", "time set 6000", "weather clear 1000000", "save-all"]

# NBT, Minecraft's tagged binary format (big-endian): values keep their tag type, so a file reads back as written.
END, BYTE, SHORT, INT, LONG, FLOAT, DOUBLE, BYTES, STRING, LIST, COMPOUND, INTS = range(12)
SIMPLE = {BYTE: ">b", SHORT: ">h", INT: ">i", LONG: ">q", FLOAT: ">f", DOUBLE: ">d"}


def read_tag(data, at, kind):
    if kind in SIMPLE:
        size = struct.calcsize(SIMPLE[kind])
        return (kind, struct.unpack_from(SIMPLE[kind], data, at)[0]), at + size
    if kind in (BYTES, INTS):
        n = struct.unpack_from(">i", data, at)[0]
        width = 1 if kind == BYTES else 4
        return (kind, data[at + 4:at + 4 + n * width]), at + 4 + n * width
    if kind == STRING:
        n = struct.unpack_from(">H", data, at)[0]
        return (kind, data[at + 2:at + 2 + n].decode("utf-8")), at + 2 + n
    if kind == LIST:
        item, n = data[at], struct.unpack_from(">i", data, at + 1)[0]
        at += 5
        items = []
        for _ in range(n):
            value, at = read_tag(data, at, item)
            items.append(value)
        return (kind, (item, items)), at
    if kind == COMPOUND:
        fields = {}
        while data[at] != END:
            child = data[at]
            n = struct.unpack_from(">H", data, at + 1)[0]
            name = data[at + 3:at + 3 + n].decode("utf-8")
            fields[name], at = read_tag(data, at + 3 + n, child)
        return (kind, fields), at + 1
    raise ValueError(f"NBT tag type {kind}")


def write_tag(out, tag):
    kind, value = tag
    if kind in SIMPLE:
        out.write(struct.pack(SIMPLE[kind], value))
    elif kind in (BYTES, INTS):
        out.write(struct.pack(">i", len(value) // (1 if kind == BYTES else 4)) + value)
    elif kind == STRING:
        raw = value.encode("utf-8")
        out.write(struct.pack(">H", len(raw)) + raw)
    elif kind == LIST:
        item, items = value
        out.write(struct.pack(">bi", item, len(items)))
        for child in items:
            write_tag(out, child)
    elif kind == COMPOUND:
        for name, child in value.items():
            raw = name.encode("utf-8")
            out.write(struct.pack(">bH", child[0], len(raw)) + raw)
            write_tag(out, child)
        out.write(b"\0")


def load(path):
    data = gzip.decompress(path.read_bytes())
    n = struct.unpack_from(">H", data, 1)[0]
    root, _ = read_tag(data, 3 + n, data[0])
    return root


def save(path, root):
    out = io.BytesIO()
    out.write(struct.pack(">bH", COMPOUND, 0))
    write_tag(out, root)
    path.write_bytes(gzip.compress(out.getvalue(), mtime=0))


def generate(server, java, world_dir):
    """Runs the server until it has made the world and saved it with the bench's rules."""
    work = world_dir.parent
    (work / "eula.txt").write_text("eula=true\n")
    (work / "server.properties").write_text(
        f"level-name={world_dir.name}\nlevel-seed={SEED}\ngamemode=1\ndifficulty=0\nspawn-monsters=false\n"
        "online-mode=false\nlevel-type=DEFAULT\ngenerate-structures=true\nmax-build-height=256\n"
        "server-port=25599\nview-distance=8\n")
    proc = subprocess.Popen([java, "-Xmx1G", "-jar", str(server), "nogui"], cwd=work, stdin=subprocess.PIPE,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, bufsize=1)

    def wait_for(text, seconds):
        end = time.time() + seconds
        for line in proc.stdout:
            print("  server:", line.rstrip(), flush=True)
            if text in line:
                return
            if time.time() > end:
                break
        proc.kill()
        raise RuntimeError(f"the server did not say {text!r}")

    wait_for("Done (", 600)
    for command in COMMANDS:
        proc.stdin.write(command + "\n")
        proc.stdin.flush()
    wait_for("Saved the world", 120)
    proc.stdin.write("stop\n")
    proc.stdin.flush()
    proc.wait(120)


def ground(world_dir, x, z):
    """The height the player stands at on column (x, z): the chunk's height map, from its region file."""
    region = (world_dir / "region" / f"r.{x >> 9}.{z >> 9}.mca").read_bytes()
    index = ((x >> 4) & 31) + ((z >> 4) & 31) * 32
    offset = (struct.unpack_from(">I", region, index * 4)[0] >> 8) * 4096
    length, compression = struct.unpack_from(">Ib", region, offset)
    if compression != 2:
        raise RuntimeError(f"chunk compression {compression}")

    data = zlib.decompress(region[offset + 5:offset + 4 + length])
    n = struct.unpack_from(">H", data, 1)[0]
    chunk, _ = read_tag(data, 3 + n, data[0])
    heights = chunk[1]["Level"][1]["HeightMap"][1]
    return struct.unpack_from(">i", heights, ((z & 15) * 16 + (x & 15)) * 4)[0]


def finish(world_dir):
    """level.dat: the bench's name, commands, creative mode, and the player standing at the spawn, looking north."""
    path = world_dir / "level.dat"
    root = load(path)
    data = root[1]["Data"][1]
    x, z = data["SpawnX"][1], data["SpawnZ"][1]
    y = ground(world_dir, x, z)
    data["LevelName"] = (STRING, NAME)
    data["allowCommands"] = (BYTE, 1)
    data["GameType"] = (INT, 1)
    data["LastPlayed"] = (LONG, 0)
    # No rain nor thunder for a billion ticks (the server's "weather clear" left about 20 minutes).
    for kind in ("rain", "thunder"):
        data[kind + "ing"] = (BYTE, 0)
        data[kind + "Time"] = (INT, 1_000_000_000)
    data["Player"] = (COMPOUND, {
        "Pos": (LIST, (DOUBLE, [(DOUBLE, x + 0.5), (DOUBLE, float(y)), (DOUBLE, z + 0.5)])),
        "Motion": (LIST, (DOUBLE, [(DOUBLE, 0.0)] * 3)),
        "Rotation": (LIST, (FLOAT, [(FLOAT, 180.0), (FLOAT, 0.0)])),
        "OnGround": (BYTE, 0), "FallDistance": (FLOAT, 0.0), "Dimension": (INT, 0), "playerGameType": (INT, 1),
        "abilities": (COMPOUND, {"flying": (BYTE, 0), "mayfly": (BYTE, 1), "instabuild": (BYTE, 1),
                                 "invulnerable": (BYTE, 1), "mayBuild": (BYTE, 1), "flySpeed": (FLOAT, 0.05),
                                 "walkSpeed": (FLOAT, 0.1)}),
    })
    save(path, root)
    for name in ("session.lock", "level.dat_old"):
        (world_dir / name).unlink(missing_ok=True)
    shutil.rmtree(world_dir / "playerdata", ignore_errors=True)
    print(f"world: seed {SEED}, spawn {x} {y} {z}, {sum(1 for _ in world_dir.rglob('*.mca'))} region files")


def main():
    server, java, output = Path(sys.argv[1]), sys.argv[2], Path(sys.argv[3])
    if hashlib.sha1(server.read_bytes()).hexdigest() != SERVER_SHA1:
        raise SystemExit(f"{server} is not Mojang's minecraft_server.1.7.10.jar")
    with tempfile.TemporaryDirectory(prefix="bench-world-") as tmp:
        world_dir = Path(tmp) / "world"
        generate(server, java, world_dir)
        finish(world_dir)
        with tarfile.open(output, "w") as tar:
            for path in sorted(world_dir.rglob("*")):
                info = tar.gettarinfo(str(path), arcname=str(path.relative_to(world_dir)))
                info.mtime = 0
                info.uid = info.gid = 0
                info.uname = info.gname = ""
                if info.isfile():
                    with open(path, "rb") as f:
                        tar.addfile(info, f)
                else:
                    tar.addfile(info)
    print(output)


if __name__ == "__main__":
    main()
