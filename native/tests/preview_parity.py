"""Compare the native world preview and settings with the reference Chunker backend."""
import argparse
import gzip
import json
from pathlib import Path
import struct
import subprocess
from tempfile import TemporaryDirectory
from uuid import uuid4
from zipfile import ZipFile
import zlib

from schematic_test import LARGE, mcedit_schematic, schematic
from world_parity import MODERN_SOURCES, compound, create_numeric_world, create_world, integer, tag, text


ROOT = Path(__file__).resolve().parents[2]


class Backend:
    """The JSON protocol which the desktop app uses to talk to Chunker."""

    def __init__(self, command):
        self.process = subprocess.Popen([*command, "messenger"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                        stderr=subprocess.DEVNULL, text=True, encoding="utf-8")
        self.session = str(uuid4())

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.process.stdin.close()
        self.process.wait(timeout=30)

    def request(self, kind, world, output, **options):
        output.mkdir(parents=True)
        request_id = str(uuid4())
        self.process.stdin.write(json.dumps({"type": kind, "requestId": request_id, "anonymousId": self.session,
                                             "inputPath": str(world), "outputPath": str(output), **options}) + "\n")
        self.process.stdin.flush()
        for line in self.process.stdout:
            message = json.loads(line)
            if message.get("requestId") == request_id and message["type"] in ("response", "error"):
                assert message["type"] == "response", message
                return message
        raise RuntimeError("Chunker stopped before it answered")


def read_png(path):
    data = path.read_bytes()
    assert data.startswith(b"\x89PNG\r\n\x1a\n")
    position, packed = 8, b""
    while position < len(data):
        size, kind = struct.unpack_from(">I4s", data, position)
        body = data[position + 8:position + 8 + size]
        if kind == b"IHDR":
            width, height, depth, color, _, _, interlace = struct.unpack(">IIBBBBB", body)
            assert (depth, color, interlace) == (8, 6, 0)
        elif kind == b"IDAT":
            packed += body
        position += size + 12
    raw = zlib.decompress(packed)
    stride = width * 4
    rows, previous = [], bytearray(stride)
    for y in range(height):
        start = y * (stride + 1)
        mode, row = raw[start], bytearray(raw[start + 1:start + 1 + stride])
        if mode == 2:
            row = bytearray((a + b) & 255 for a, b in zip(row, previous))
        elif mode:
            for i in range(stride):
                left = row[i - 4] if i >= 4 else 0
                up, corner = previous[i], previous[i - 4] if i >= 4 else 0
                if mode == 1:
                    predicted = left
                elif mode == 3:
                    predicted = (left + up) // 2
                else:
                    estimate = left + up - corner
                    predicted = min((left, up, corner), key=lambda value: abs(estimate - value))
                row[i] = (row[i] + predicted) & 255
        rows.append(bytes(row))
        previous = row
    return b"".join(rows)


def read_map(path):
    data, position, worlds = path.read_bytes(), 4, {}
    for _ in range(struct.unpack_from("<i", data)[0]):
        size = struct.unpack_from("<H", data, position)[0]
        name = data[position + 2:position + 2 + size].decode()
        position += 2 + size
        *bounds, count = struct.unpack_from("<5i", data, position)
        position += 20
        regions = {}
        for _ in range(count):
            regions[struct.unpack_from("<2i", data, position)] = data[position + 8:position + 136]
            position += 136
        worlds[name] = (bounds, regions)
    assert position == len(data)
    return worlds


def read_settings(path):
    data = json.loads((path / "data.json").read_text(encoding="utf-8"))
    return data["settings"], {name: {tuple(region) for region in regions} for name, regions in data["dimensions"].items()}


def compare(native, backend, world, work, name):
    for kind in ("settings", "preview"):
        backend.request(kind, world, work / f"{kind}-stock")
        subprocess.run([native, kind, world, work / f"{kind}-native"], check=True, stdout=subprocess.DEVNULL)
    stock, actual = (read_settings(work / f"settings-{side}") for side in ("stock", "native"))
    assert list(stock[0]) == list(actual[0]), name
    for category, settings in stock[0].items():
        for left, right in zip(settings, actual[0][category], strict=True):
            assert left == right, (name, left, right)
    assert stock[1] == actual[1], (name, stock[1], actual[1])

    stock, actual = work / "preview-stock", work / "preview-native"
    assert read_map(stock / "map.bin") == read_map(actual / "map.bin"), (name, read_map(stock / "map.bin"), read_map(actual / "map.bin"))
    # Chunker writes transparent images for some regions, which look the same as a missing one.
    images = sorted(path.name for path in stock.glob("*.png") if any(read_png(path)))
    assert images == sorted(path.name for path in actual.glob("*.png")), name
    for image in images:
        left, right = read_png(stock / image), read_png(actual / image)
        if left != right:
            pixel = next(i for i in range(0, len(left), 4) if left[i:i + 4] != right[i:i + 4])
            raise AssertionError((name, image, pixel // 4 % 512, pixel // 2048, left[pixel:pixel + 4], right[pixel:pixel + 4]))
    print(f"{name}: settings, {len(images)} preview images and their index matched Chunker")


def level(version, *tags):
    return gzip.compress(compound("", compound("Data", integer("version", 19133), integer("DataVersion", version),
                                               compound("Version", integer("Id", version)), *tags)))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("native", type=lambda p: Path(p).resolve())
    parser.add_argument("reference_jar", type=lambda p: Path(p).resolve())
    parser.add_argument("--java", default="java")
    args = parser.parse_args()
    with TemporaryDirectory(prefix="Fast-chunk preview ") as directory, \
            Backend([args.java, "-Xmx1G", "-jar", args.reference_jar]) as backend:
        work = Path(directory)

        def check(name, create):
            case = work / name
            world = case / "world"
            create(world)
            compare(args.native, backend, world, case, name)

        def extract(world, name):
            with ZipFile(ROOT / f"cli/src/test/resources/integration/worlds/{name}.zip") as archive:
                archive.extractall(world)

        for name in ("JAVA_1_12_2", "JAVA_1_15_2", "JAVA_1_16_5", "JAVA_1_19_4", "JAVA_1_20_5"):
            check(name, lambda world, name=name: extract(world, name))
        for source, version in MODERN_SOURCES:
            check(source, lambda world, version=version: create_world(world, version=version))
        for version in (0, 1343):
            check(f"numeric-{version}", lambda world, version=version: create_numeric_world(world, version))
        for name, contents in (("sponge", schematic(3, size=LARGE)), ("mcedit", mcedit_schematic(LARGE, relative=True))):
            def unpack(world, name=name, contents=contents):
                source = work / (name + ".schem")
                source.write_bytes(gzip.compress(contents))
                subprocess.run([args.native, "schematic", source, world], check=True, stdout=subprocess.DEVNULL)
            check(name, unpack)

        def edited(version, *tags):
            def create(world):
                if version < 2724:
                    extract(world, "JAVA_1_12_2" if version < 1519 else "JAVA_1_16_5")
                else:
                    create_world(world, version=version)
                (world / "level.dat").write_bytes(level(version, *tags))
            return create
        rules = compound("GameRules", text("doFireTick", "false"), text("randomTickSpeed", "7"), text("keepInventory", "true"),
                         text("maxEntityCramming", "invalid"), text("gameLoopFunction", "a:b"))
        flat = compound("generator", text("type", "minecraft:flat"), compound("settings"))
        overworld = compound("dimensions", compound("minecraft:overworld", flat))
        border = [tag(6, "BorderSize", struct.pack(">d", 1234.5)), tag(4, "BorderSizeLerpTime", struct.pack(">q", 1 << 40))]
        check("edited-1.12", edited(1343, rules, *border, text("LevelName", "Café §c<b>"), text("generatorName", "flat"),
                                    text("generatorOptions", ""), tag(1, "Difficulty", b"\x03"), tag(1, "MapFeatures", b"\0"),
                                    tag(4, "RandomSeed", struct.pack(">q", -5))))
        check("edited-1.16", edited(2586, rules, *border, tag(1, "hardcore", b"\1"), compound(
            "WorldGenSettings", tag(4, "seed", struct.pack(">q", 77)), tag(1, "bonus_chest", b"\1"), overworld)))
        new_rules = compound("game_rules", tag(1, "minecraft:keep_inventory", b"\1"), tag(1, "minecraft:elytra_movement_check", b"\0"),
                             integer("minecraft:fire_spread_radius_around_player", 0), integer("minecraft:random_tick_speed", 9))
        spawn = compound("spawn", tag(11, "pos", struct.pack(">4i", 3, 10, -4, 30)))
        check("edited-1.21.11", edited(4671, new_rules, spawn, compound(
            "world_border", tag(6, "size", struct.pack(">d", 50)), integer("warning_time", 3))))
        check("edited-26.4", edited(5128, new_rules, spawn, compound("weather_data", integer("rain_time", 12), tag(1, "raining", b"\1")),
                                    compound("difficulty_settings", text("difficulty", "hard"), tag(1, "hardcore", b"\1")),
                                    compound("world_gen_settings", tag(1, "generate_structures", b"\1"), overworld)))


if __name__ == "__main__":
    main()
