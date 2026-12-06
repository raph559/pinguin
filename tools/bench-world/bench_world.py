"""Write Pinguin Port, a purpose-built Minecraft 1.7.10 Anvil save, to a tar archive."""

import argparse
import gzip
import io
import os
import struct
import tarfile
import zlib
from collections import defaultdict
from pathlib import Path


NAME = "Pinguin Port"
SPAWN = (0, 65, -113)
# The playable route plus a border that covers the eight-chunk render distance.
CHUNKS_X = range(-14, 14)
CHUNKS_Z = range(-22, 50)
AIR = 0
STONE = 1
GRASS = 2
PLANKS = 5
BEDROCK = 7
WATER = 9
SAND = 12
LOG = 17
LEAVES = 18
GLASS = 20
WOOL = 35
IRON = 42
RAIL = 66
FENCE = 85
STAINED_GLASS = 95
STONE_BRICK = 98
GLASS_PANE = 102
TERRACOTTA = 159
BASE_LAYERS = bytes([BEDROCK] + [STONE] * 49 + [SAND] * 6 + [WATER] * 7 + [AIR])

END, BYTE, SHORT, INT, LONG, FLOAT, DOUBLE, BYTES, STRING, LIST, COMPOUND, INTS = range(12)
SCALARS = {BYTE: ">b", SHORT: ">h", INT: ">i", LONG: ">q", FLOAT: ">f", DOUBLE: ">d"}


def write_string(out, value):
    data = value.encode("utf-8")
    out.write(struct.pack(">H", len(data)))
    out.write(data)


def write_tag(out, kind, value):
    if kind in SCALARS:
        out.write(struct.pack(SCALARS[kind], value))
    elif kind == BYTES:
        out.write(struct.pack(">i", len(value)))
        out.write(value)
    elif kind == INTS:
        out.write(struct.pack(f">i{len(value)}i", len(value), *value))
    elif kind == STRING:
        write_string(out, value)
    elif kind == LIST:
        item, values = value
        out.write(struct.pack(">Bi", item, len(values)))
        for child in values:
            write_tag(out, item, child)
    elif kind == COMPOUND:
        for name, (item, child) in value.items():
            out.write(bytes([item]))
            write_string(out, name)
            write_tag(out, item, child)
        out.write(bytes([END]))
    else:
        raise ValueError(f"Unsupported NBT tag {kind}")


def nbt(fields):
    out = io.BytesIO()
    out.write(bytes([COMPOUND, 0, 0]))
    write_tag(out, COMPOUND, fields)
    return out.getvalue()


def set_nibble(data, index, value):
    shift = 4 * (index & 1)
    slot = index >> 1
    data[slot] = (data[slot] & ~(15 << shift)) | (value << shift)


def base_section(section_y):
    # Block arrays are indexed y, z, x in each 16-block-high section.
    start = section_y * 16
    return bytearray(b"".join(bytes([block]) * 256 for block in BASE_LAYERS[start:start + 16]))


class Port:
    def __init__(self):
        self.blocks = {}
        self.metadata = {}

    def fill(self, x, y, z, width, height, depth, block, variant=0):
        """Place an axis-aligned volume using a vanilla 1.7 block ID and metadata."""
        for cx in range(x >> 4, ((x + width - 1) >> 4) + 1):
            left = max(x - cx * 16, 0)
            right = min(x + width - cx * 16, 16)
            row = bytes([block]) * (right - left)
            for cz in range(z >> 4, ((z + depth - 1) >> 4) + 1):
                front = max(z - cz * 16, 0)
                back = min(z + depth - cz * 16, 16)
                chunk = (cx, cz)
                for ly in range(y, y + height):
                    sy = ly >> 4
                    key = (*chunk, sy)
                    if key not in self.blocks:
                        self.blocks[key] = base_section(sy) if sy < 4 else bytearray(4096)
                    blocks = self.blocks[key]
                    if variant and key not in self.metadata:
                        self.metadata[key] = bytearray(2048)
                    metadata = self.metadata.get(key)
                    for lz in range(front, back):
                        index = ((ly & 15) * 16 + lz) * 16
                        blocks[index + left:index + right] = row
                        if metadata is not None:
                            for offset in range(index + left, index + right):
                                set_nibble(metadata, offset, variant)

    def building(self, x, z, width, depth, height, color):
        f = self.fill
        f(x, 65, z, width, height, depth, TERRACOTTA, color)
        f(x + 1, 66, z + 1, width - 2, height - 2, depth - 2, AIR)
        f(x, 65 + height - 1, z, width, 1, depth, STONE_BRICK)
        f(x + 1, 66, z + 1, width - 2, 1, depth - 2, PLANKS, 1)
        # Separate windows leave columns and wall corners visible from the street.
        for level in range(68, 64 + height - 2, 5):
            for offset in range(3, depth - 3, 5):
                f(x, level, z + offset, 1, 2, 2, STAINED_GLASS, 3)
                f(x + width - 1, level, z + offset, 1, 2, 2, STAINED_GLASS, 3)
            for offset in range(3, width - 3, 5):
                f(x + offset, level, z, 2, 2, 1, STAINED_GLASS, 3)
                f(x + offset, level, z + depth - 1, 2, 2, 1, STAINED_GLASS, 3)
        f(x + width // 2, 65, z, 2, 3, 1, AIR)

    def tree(self, x, z):
        self.fill(x, 65, z, 1, 6, 1, LOG)
        self.fill(x - 2, 69, z - 2, 5, 2, 5, LEAVES, 4)
        self.fill(x - 1, 71, z - 1, 3, 2, 3, LEAVES, 4)

    def gantry(self, x, z, width):
        f = self.fill
        for leg in (x, x + width - 2):
            f(leg, 65, z, 2, 24, 2, TERRACOTTA, 4)
            f(leg, 65, z + 9, 2, 24, 2, TERRACOTTA, 4)
            f(leg, 83, z, 2, 2, 11, IRON)
        f(x, 88, z, width, 2, 2, TERRACOTTA, 4)
        f(x, 88, z + 9, width, 2, 2, TERRACOTTA, 4)
        for beam in range(x + 2, x + width - 2, 4):
            f(beam, 88, z + 2, 1, 1, 7, IRON)
        f(x + width // 2, 82, z + 3, 1, 7, 5, IRON)

    def container(self, x, y, z, color):
        self.fill(x, y, z, 4, 3, 10, TERRACOTTA, color)
        for corner in (x, x + 3):
            self.fill(corner, y, z, 1, 3, 1, IRON)
            self.fill(corner, y, z + 9, 1, 3, 1, IRON)
        self.fill(x + 1, y + 1, z, 2, 1, 1, WOOL, color)


def build_port():
    port = Port()
    f = port.fill
    # The town occupies the west bank; the staggered east bank leaves open water by the quay.
    f(-93, 60, -148, 106, 5, 292, STONE_BRICK)
    f(-89, 64, -144, 78, 1, 282, STONE)
    f(-8, 64, -137, 17, 1, 294, STONE_BRICK)
    f(15, 60, -123, 80, 5, 70, STONE_BRICK)
    f(19, 60, -28, 63, 5, 74, STONE_BRICK)
    f(15, 60, 72, 81, 5, 60, STONE_BRICK)
    for z, width in ((-92, 82), (6, 69), (103, 80)):
        f(9, 63, z, width, 2, 7, PLANKS, 1)
    for z in range(-132, 155, 12):
        f(0, 64, z, 1, 1, 4, WOOL, 0)
        f(10, 65, z, 1, 2, 1, FENCE)
    # Gate over the walking route. Letters are built into the north face of the crossbeam.
    for x in (-8, 7):
        f(x, 65, -77, 2, 11, 3, STONE_BRICK)
        f(x, 72, -77, 2, 2, 3, TERRACOTTA, 9)
    f(-8, 76, -77, 17, 7, 3, TERRACOTTA, 9)
    letters = (('110', '101', '110', '100', '100'), ('111', '101', '101', '101', '111'),
               ('110', '101', '110', '101', '101'), ('111', '010', '010', '010', '010'))
    for start, letter in zip((-7, -3, 1, 5), letters):
        for row, pattern in enumerate(letter):
            for col, cell in enumerate(pattern):
                if cell == '1':
                    f(-(start + col), 81 - row, -77, 1, 1, 1, WOOL)
    for x, z, width, depth, height, color in (
        (-49, -133, 26, 22, 16, 1), (-56, -100, 32, 24, 20, 14),
        (-45, -64, 21, 28, 13, 9), (-63, -24, 37, 22, 24, 0),
        (-47, 21, 23, 30, 18, 1), (-80, 61, 43, 26, 31, 9),
        (-46, 99, 22, 26, 17, 14), (28, -117, 41, 18, 17, 3),
        (48, -83, 37, 24, 13, 9), (34, 17, 39, 20, 27, 1),
        (33, 79, 28, 21, 20, 3), (59, 104, 29, 22, 15, 14),
    ):
        port.building(x, z, width, depth, height, color)
    f(-23, 64, -37, 13, 1, 99, GRASS)
    for z in (-33, -19, 9, 24, 53):
        port.tree(-17, z)
    # Three moored boats, with tiered hulls, colored decks, masts and sails.
    for x, z, color in ((25, -46, 11), (56, -42, 14), (39, 53, 12)):
        f(x + 1, 62, z + 2, 5, 2, 18, TERRACOTTA, color)
        f(x, 64, z, 7, 1, 22, TERRACOTTA, color)
        f(x + 1, 65, z + 1, 5, 1, 20, PLANKS, 1)
        f(x + 3, 65, z + 8, 1, 14, 1, LOG)
        f(x + 1, 70, z + 8, 5, 7, 1, WOOL, 0)
    # Glass deck below the camera perch keeps the full sweep clear of railings.
    for x in (-2, 1):
        for z in (78, 81):
            f(x, 65, z, 2, 50, 2, STONE_BRICK)
    for y in range(70, 114, 8):
        f(-2, y, 78, 5, 1, 2, TERRACOTTA, 14)
        f(-2, y, 81, 5, 1, 2, TERRACOTTA, 14)
    f(-2, 115, 78, 5, 1, 5, STONE_BRICK)
    for x in (-2, 2):
        f(x, 116, 78, 1, 1, 5, GLASS_PANE)
    for z in (78, 82):
        f(-1, 116, z, 3, 1, 1, GLASS_PANE)
    f(0, 116, 80, 1, 7, 1, STONE_BRICK)
    # A freight basin with two rail yards, low warehouses and four bridge cranes.
    f(-102, 59, 139, 94, 6, 485, STONE_BRICK)
    f(9, 59, 139, 94, 6, 485, STONE_BRICK)
    for z in (148, 261, 377, 489, 604):
        f(-21, 63, z, 44, 2, 9, STONE_BRICK)
        f(-4, 64, z, 9, 1, 9, STONE)
    for x in (-12, 12):
        f(x, 65, 143, 1, 1, 477, RAIL)
    for x, z, width in ((-78, 188, 55), (24, 290, 58), (-71, 410, 52), (20, 519, 69)):
        port.gantry(x, z, width)
    for x, z, color in ((-93, 218, 9), (65, 154, 1), (-91, 341, 14), (64, 360, 3),
                        (-95, 464, 3), (65, 450, 9), (-94, 566, 1), (64, 573, 14)):
        port.building(x, z, 29, 29, 15, color)
    colors = (14, 11, 4, 9, 1, 13, 3)
    for bay, start in enumerate((158, 218, 279, 341, 401, 461, 522, 582)):
        for row, x in enumerate((-56, -47, -38, -29, 26, 35, 44, 53)):
            for col in range(3):
                z = start + col * 12
                color = (bay + row * 2 + col) % len(colors)
                port.container(x, 65, z, colors[color])
                if (bay + row + col) % 3 != 0:
                    port.container(x, 68, z, colors[(color + 2) % len(colors)])
    return port


def light_opacity(block):
    if block in (AIR, GLASS, RAIL, FENCE, STAINED_GLASS, GLASS_PANE):
        return 0
    if block == LEAVES:
        return 1
    if block == WATER:
        return 3
    return 15


def chunk_terrain(blocks, metadata):
    highest = max(blocks)
    heights = [0] * 256
    sky = {y: bytearray(2048) for y in blocks}
    for column in range(256):
        light = 15
        for y in range((highest + 1) * 16 - 1, -1, -1):
            sy, ly = divmod(y, 16)
            if sy not in blocks:
                continue
            index = ly * 256 + column
            opacity = light_opacity(blocks[sy][index])
            if opacity and not heights[column]:
                heights[column] = y + 1
            light = max(0, light - opacity)
            set_nibble(sky[sy], index, light)
    sections = []
    dark = bytes(2048)
    for y, data in sorted(blocks.items()):
        sections.append({"Y": (BYTE, y), "Blocks": (BYTES, data), "Data": (BYTES, metadata.get(y, dark)),
                         "SkyLight": (BYTES, sky[y]), "BlockLight": (BYTES, dark)})
    return sections, heights


def make_regions(port):
    base = {y: base_section(y) for y in range(4)}
    sea = chunk_terrain(base, {})
    overrides = defaultdict(dict)
    variants = defaultdict(dict)
    for (cx, cz, sy), data in port.blocks.items():
        overrides[cx, cz][sy] = data
    for (cx, cz, sy), data in port.metadata.items():
        variants[cx, cz][sy] = data
    regions = defaultdict(dict)
    for cx in CHUNKS_X:
        for cz in CHUNKS_Z:
            chunk = (cx, cz)
            if chunk in overrides:
                sections, heights = chunk_terrain(base | overrides[chunk], variants[chunk])
            else:
                sections, heights = sea
            level = {"xPos": (INT, cx), "zPos": (INT, cz), "LastUpdate": (LONG, 0),
                     "InhabitedTime": (LONG, 0), "TerrainPopulated": (BYTE, 1), "LightPopulated": (BYTE, 1),
                     "Biomes": (BYTES, bytes(256)), "HeightMap": (INTS, heights),
                     "Sections": (LIST, (COMPOUND, sections)), "Entities": (LIST, (COMPOUND, [])),
                     "TileEntities": (LIST, (COMPOUND, []))}
            data = zlib.compress(nbt({"Level": (COMPOUND, level)}))
            index = (cx & 31) + 32 * (cz & 31)
            regions[cx >> 5, cz >> 5][index] = struct.pack(">IB", len(data) + 1, 2) + data
    for (rx, rz), chunks in sorted(regions.items()):
        header = bytearray(8192)
        body = bytearray()
        for index, chunk in sorted(chunks.items()):
            offset = 2 + len(body) // 4096
            sectors = (len(chunk) + 4095) // 4096
            struct.pack_into(">I", header, index * 4, (offset << 8) | sectors)
            body.extend(chunk.ljust(sectors * 4096, b"\0"))
        yield f"region/r.{rx}.{rz}.mca", header + body


def level_dat():
    x, y, z = SPAWN
    rules = {name: (STRING, "false") for name in (
        "doDaylightCycle", "doMobSpawning", "doFireTick", "mobGriefing", "doTileDrops")}
    data = {"version": (INT, 19133), "initialized": (BYTE, 1), "LevelName": (STRING, NAME),
            "generatorName": (STRING, "flat"), "generatorVersion": (INT, 0),
            "generatorOptions": (STRING, "2;7,49x1,6x12,7x9;0;"), "RandomSeed": (LONG, 0),
            "MapFeatures": (BYTE, 0), "allowCommands": (BYTE, 1), "GameType": (INT, 1),
            "SpawnX": (INT, x), "SpawnY": (INT, y), "SpawnZ": (INT, z), "LastPlayed": (LONG, 0),
            "Time": (LONG, 6000), "DayTime": (LONG, 6000), "raining": (BYTE, 0), "thundering": (BYTE, 0),
            "rainTime": (INT, 1_000_000_000), "thunderTime": (INT, 1_000_000_000),
            "GameRules": (COMPOUND, rules)}
    data["Player"] = (COMPOUND, {
        "Pos": (LIST, (DOUBLE, [x + 0.5, float(y), z + 0.5])),
        "Motion": (LIST, (DOUBLE, [0.0, 0.0, 0.0])), "Rotation": (LIST, (FLOAT, [0.0, 0.0])),
        "OnGround": (BYTE, 1), "FallDistance": (FLOAT, 0.0), "Dimension": (INT, 0), "playerGameType": (INT, 1),
        "abilities": (COMPOUND, {"flying": (BYTE, 0), "mayfly": (BYTE, 1), "instabuild": (BYTE, 1),
                                 "invulnerable": (BYTE, 1), "mayBuild": (BYTE, 1), "flySpeed": (FLOAT, 0.05),
                                 "walkSpeed": (FLOAT, 0.1)}),
    })
    return gzip.compress(nbt({"Data": (COMPOUND, data)}), mtime=0)


def add_file(tar, name, data):
    info = tarfile.TarInfo(name)
    info.size = len(data)
    tar.addfile(info, io.BytesIO(data))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    cache = Path(os.environ.get("MD_NATIVE_CACHE", Path.home() / ".cache/pinguin-native"))
    parser.add_argument("output", type=Path, nargs="?", default=cache / "pinguin-port-v1.tar",
                        help="destination .tar (default: where ios/tools/package.py looks for it)")
    args = parser.parse_args()
    port = build_port()
    with tarfile.open(args.output, "w") as tar:
        add_file(tar, "level.dat", level_dat())
        for name, data in make_regions(port):
            add_file(tar, name, data)
    print(f"{NAME}: {len(CHUNKS_X) * len(CHUNKS_Z)} chunks, spawn {SPAWN}, {args.output}")


if __name__ == "__main__":
    main()
