"""Exercise Sponge and MCEdit schematic imports through the portable world's CLI."""
import gzip
import json
from pathlib import Path
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory
import zlib
from uuid import uuid4

from world_parity import compound, integer, item, sequence, tag, text


def schematic(layout, truncated=False, size=(17, 18, 19)):
    width, height, length = size
    count = width * height * length
    blocks = b"\x82\x01" + bytes(count - 2) + b"\x03"
    if truncated:
        blocks = blocks[:-1]
    palette = compound("Palette", integer("minecraft:air", 0), integer("minecraft:diamond_block", 130),
                       integer("minecraft:chest[facing=west,type=single,waterlogged=false]", 3))
    contents = sequence("Items", 10, item(3337, "apple", 3, 0))
    chest = (text("Id", "minecraft:chest")
             + tag(11, "Pos", struct.pack(">Iiii", 3, width - 1, height - 1, length - 1))
             + (compound("Data", contents) if layout == 3 else contents) + b"\0")
    block_entities = sequence("BlockEntities", 10, chest)
    facing = tag(1, "Facing", b"\x02")
    frame = (text("Id", "minecraft:item_frame")
             + sequence("Pos", 6, *(struct.pack(">d", value) for value in (4.5, 2.5, 7.5)))
             + (compound("Data", facing) if layout == 3 else facing) + b"\0")
    common = [integer("Version", layout), integer("DataVersion", 3337),
              tag(2, "Width", struct.pack(">h", width)), tag(2, "Height", struct.pack(">h", height)),
              tag(2, "Length", struct.pack(">h", length)), compound("Metadata", text("Name", "Schematic test")),
              tag(11, "Offset", struct.pack(">Iiii", 3, -18, 33, -5)),
              sequence("Entities", 10, frame)]
    if layout == 3:
        data = (compound("Blocks", palette, tag(7, "Data", struct.pack(">I", len(blocks)) + blocks), block_entities),
                compound("Biomes", compound("Palette", integer("minecraft:desert", 0)),
                         tag(7, "Data", struct.pack(">I", count) + bytes(count))))
        return compound("", compound("Schematic", *common, *data))
    area = width * length
    return compound("Schematic", *common, palette, tag(7, "BlockData", struct.pack(">I", len(blocks)) + blocks),
                    block_entities, compound("BiomePalette", integer("minecraft:desert", 0)),
                    tag(7, "BiomeData", struct.pack(">I", area) + bytes(area)))


def mcedit_schematic(size, relative):
    """Build an MCEdit file with the names used before Java 1.11 and WorldEdit's entity positions."""
    width, height, length = size
    count = width * height * length
    blocks = b"\x39" + bytes(count - 2) + b"\x36"
    states = bytes(count - 1) + b"\x04"
    chest = (text("id", "Chest") + integer("x", width - 1) + integer("y", height - 1) + integer("z", length - 1)
             + sequence("Items", 10, item(1343, "apple", 3, 0)) + b"\0")
    origin = (0, 0, 0) if relative else (-1000, 64, 2000)
    frame = (text("id", "ItemFrame") + tag(1, "Facing", b"\x02")
             + sequence("Pos", 6, *(struct.pack(">d", start + value) for start, value in zip(origin, (4.5, 2.5, 7.5))))
             + b"".join(integer(f"Tile{axis}", start + value) for axis, start, value in zip("XYZ", origin, (4, 2, 7)))
             + b"\0")
    return compound("Schematic", tag(2, "Width", struct.pack(">h", width)), tag(2, "Height", struct.pack(">h", height)),
                    tag(2, "Length", struct.pack(">h", length)), text("Materials", "Alpha"),
                    tag(7, "Blocks", struct.pack(">I", count) + blocks), tag(7, "Data", struct.pack(">I", count) + states),
                    tag(7, "Biomes", struct.pack(">I", width * length) + b"\x02" * (width * length)),
                    *(integer(f"WEOrigin{axis}", value) for axis, value in zip("XYZ", origin)),
                    sequence("TileEntities", 10, chest), sequence("Entities", 10, frame))


def anvil_chunk(world, x, z, directory="region"):
    with (world / directory / "r.0.0.mca").open("rb") as region:
        region.seek((x + 32 * z) * 4)
        location = struct.unpack(">I", region.read(4))[0]
        assert location
        region.seek((location >> 8) * 4096)
        size, encoding = struct.unpack(">IB", region.read(5))
        data = region.read(size - 1)
    if encoding == 2:
        return zlib.decompress(data)
    if encoding == 1:
        return gzip.decompress(data)
    raise AssertionError(f"Unexpected Anvil compression {encoding}")


# Real builds exceed the 65,536-entry limit that applies to arrays in chunk data.
LARGE = (100, 60, 90)


def verify_java(world, size=(17, 18, 19)):
    x, y, z = (value - 1 for value in size)
    origin = anvil_chunk(world, 0, 0)
    corner = anvil_chunk(world, x >> 4, z >> 4)
    assert b"minecraft:diamond_block" in origin
    assert b"minecraft:desert" in origin
    assert b"minecraft:chest" in corner and b"minecraft:apple" in corner
    assert integer("x", x) in corner and integer("y", y) in corner and integer("z", z) in corner
    assert b"minecraft:item_frame" in anvil_chunk(world, 0, 0, directory="entities")


def verify_schematics(command, environment=None):
    with TemporaryDirectory(prefix="Fast-chunk schematic ") as directory:
        work = Path(directory)
        small = (17, 18, 19)
        inputs = [(f"{layout} {size[0]}.schem", schematic(layout, size=size), size)
                  for layout in (2, 3) for size in (small, LARGE)]
        inputs += [("MCEdit.schematic", mcedit_schematic(small, relative=True), small),
                   ("WorldEdit.schematic", mcedit_schematic(LARGE, relative=False), LARGE)]
        for name, contents, size in inputs:
            source = work / f"Selection {name}"
            source.write_bytes(gzip.compress(contents))
            java = work / f"Java {name}"
            bedrock = work / f"Bedrock {name}"
            roundtrip = work / f"Bedrock blocks {name}"
            for original, target, output in (
                (source, "JAVA_1_19_4", java),
                (source, "BEDROCK_1_20_80", bedrock),
                (bedrock, "JAVA_1_19_4", roundtrip),
            ):
                result = subprocess.run([*command, "-i", original, "-f", target, "-o", output],
                                        env=environment, capture_output=True)
                if result.returncode:
                    raise RuntimeError((result.stdout + result.stderr).decode("utf-8", errors="replace"))
            verify_java(java, size)
            assert (bedrock / "db/CURRENT").is_file()
            verify_java(roundtrip, size)

        malformed = work / "Truncated.schem"
        malformed.write_bytes(gzip.compress(schematic(3, truncated=True)))
        rejected = work / "Rejected"
        result = subprocess.run([*command, "-i", malformed, "-f", "JAVA_1_19_4", "-o", rejected],
                                env=environment, capture_output=True)
        assert result.returncode != 0 and not rejected.exists()
    print("Sponge .schem versions 2 and 3 and MCEdit .schematic converted to Java and Bedrock successfully")


def verify_schematic_messenger(command, environment=None):
    verify_messenger_import(command, environment, "Selection.schem", schematic(3, size=LARGE), "JAVA_1_19_4")
    verify_messenger_import(command, environment, "Selection.schematic", mcedit_schematic(LARGE, relative=False),
                            "JAVA_1_12_2")
    print("Schematic detection, preview, settings, and both exports passed through the desktop backend")


def verify_messenger_import(command, environment, filename, contents, version):
    with TemporaryDirectory(prefix="Fast-chunk desktop schematic ") as directory:
        work = Path(directory)
        source = work / filename
        source.write_bytes(gzip.compress(contents))
        malformed = work / "Truncated.schem"
        malformed.write_bytes(gzip.compress(schematic(3, truncated=True)))
        with subprocess.Popen([*command, "messenger"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              text=True, encoding="utf-8", env=environment) as process:
            anonymous_id = str(uuid4())

            def request(kind, **fields):
                request_id = str(uuid4())
                payload = {"type": kind, "requestId": request_id, "anonymousId": anonymous_id,
                           "inputPath": str(source), **fields}
                process.stdin.write(json.dumps(payload) + "\n")
                process.stdin.flush()
                for line in process.stdout:
                    message = json.loads(line)
                    if message["requestId"] != request_id:
                        continue
                    if message["type"] == "error":
                        raise RuntimeError(message)
                    if message["type"] == "response":
                        return message["output"]
                raise RuntimeError(f"The desktop backend stopped during {kind}")

            try:
                request("detect_version", inputPath=str(malformed))
            except RuntimeError as error:
                assert "Could not read Truncated.schem" in str(error)
            else:
                raise AssertionError("A truncated schematic was accepted")

            detected = request("detect_version")
            assert detected["input"]["id"] == version
            assert {writer["id"] for writer in detected["writers"]} >= {"JAVA_1_19_4", "BEDROCK_R20_80"}
            for kind, file in (("settings", "data.json"), ("preview", "map.bin")):
                output = work / kind
                output.mkdir()
                request(kind, outputPath=str(output))
                assert (output / file).is_file()
            java, bedrock = work / "Java", work / "Bedrock"
            for target, output in (("JAVA_1_19_4", java), ("BEDROCK_R20_80", bedrock)):
                output.mkdir()
                request("convert", outputType=target, outputPath=str(output))
            verify_java(java, LARGE)
            assert (bedrock / "db/CURRENT").is_file()
            process.stdin.close()
            assert process.wait(timeout=15) == 0


if __name__ == "__main__":
    verify_schematics(sys.argv[1:])
    verify_schematic_messenger(sys.argv[1:])
