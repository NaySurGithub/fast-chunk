"""Compare native terrain records to Chunker using original and mixed-version Anvil regions."""

import argparse
from pathlib import Path
import struct
import subprocess
from tempfile import TemporaryDirectory
from zipfile import ZipFile
import zlib


ROOT = Path(__file__).resolve().parents[2]


def extract_chunks(region, data, output):
    _, region_x, region_z, _ = region.name.split(".")
    for slot, (locator,) in enumerate(struct.iter_unpack(">I", data[:4096])):
        if not locator:
            continue
        chunk_x = int(region_x) * 32 + slot % 32
        chunk_z = int(region_z) * 32 + slot // 32
        offset = (locator >> 8) * 4096
        length, compression = struct.unpack_from(">IB", data, offset)
        if compression != 2:
            raise ValueError(f"Unexpected compression in test region {region.name}")
        chunk = zlib.decompress(data[offset + 5:offset + 4 + length])
        (output / f"{chunk_x}.{chunk_z}.nbt").write_bytes(chunk)


def load_records(path):
    records = {}
    with path.open("rb") as stream:
        while header := stream.read(5):
            length, key_length = struct.unpack("<IB", header)
            key = stream.read(key_length)
            if len(key) != key_length or key_length not in (9, 10) or key in records:
                raise ValueError(f"Invalid or duplicate key in {path}")
            payload = stream.read(length)
            if len(payload) != length:
                raise ValueError(f"Truncated terrain record in {path}")
            records[key] = payload
    return records


def compare_region(native, java, mappings, region, data, temporary, versions=()):
    region.write_bytes(data)
    chunks = temporary / "chunks"
    chunks.mkdir()
    extract_chunks(region, data, chunks)

    actual = temporary / "actual.bin"
    expected = temporary / "expected.bin"
    with actual.open("wb") as stream:
        subprocess.run([native, "java-bedrock-terrain", region, mappings], stdout=stream, check=True)
    subprocess.run([*java, "records", chunks, expected, *versions], check=True)

    reference = load_records(expected)
    result = load_records(actual)
    if reference.keys() != result.keys():
        raise AssertionError(f"{region.name}: mismatched terrain keys")

    for key, payload in result.items():
        if reference[key] != payload:
            coordinate = struct.unpack("<iiB" + ("b" if len(key) == 10 else ""), key)
            raise AssertionError(f"{region.name}: mismatched terrain bytes at {coordinate}")
    return (len(result), sum(key[8] == 47 and payload[1] == 2 for key, payload in result.items()))


def synthetic_region(data_version=3337):
    def text(value):
        return struct.pack(">H", len(value)) + value.encode("ascii")

    def tag(kind, name, payload):
        return bytes([kind]) + text(name) + payload

    def block(name, properties):
        nbt = tag(8, "Name", text("minecraft:" + name))
        if properties:
            nbt += tag(10, "Properties",
                       b"".join(tag(8, key, text(value)) for key, value in properties.items()) + b"\0")
        return nbt + b"\0"

    def section(y, keys, values):
        palette = tag(9, "palette", struct.pack(">BI", 10, len(keys)) + b"".join(keys))
        if values:
            bits = max(4, (len(keys) - 1).bit_length())
            packed = sum(key << (bits * i) for i, key in enumerate(values))
            word_mask = (1 << 64) - 1
            words = [(packed >> bit) & word_mask for bit in range(0, len(values) * bits, 64)]
            palette += tag(12, "data", struct.pack(">I", len(words))
                           + b"".join(struct.pack(">Q", word) for word in words))
        biome_palette = tag(9, "palette", struct.pack(">BI", 8, 2)
                            + text("minecraft:plains") + text("minecraft:forest"))
        climate = tag(10, "biomes", biome_palette + tag(12, "data", struct.pack(">IQ", 1, 0x0080A01111233555)) + b"\0")
        sky_light = tag(7, "SkyLight", struct.pack(">I", 2048) + bytes([0x0F]) * 2048)
        return tag(1, "Y", struct.pack(">b", y)) + tag(10, "block_states", palette + b"\0") + climate + sky_light + b"\0"

    air = block("air", {})
    wet = block("oak_slab", {"waterlogged": "true", "type": "bottom"})
    dry = block("oak_slab", {"type": "top", "waterlogged": "false"})
    old_palette = [block(name, {}) for name in (
        "air", "stone", "bedrock", "dirt", "andesite", "basalt", "blackstone", "calcite",
        "clay", "coal_ore", "coarse_dirt", "cobblestone", "copper_ore", "deepslate",
        "diamond_ore", "diorite", "end_stone",
    )]
    sections = [
        section(-4, [air, dry, wet, wet], [(i + i // 32 + i // 256) % 4 for i in range(4096)]),
        section(-3, old_palette, [(i + i // 32 + i // 256) % len(old_palette) for i in range(4096)]),
        section(0, [wet], []),
    ]
    nbt = tag(10, "", tag(3, "DataVersion", struct.pack(">I", data_version))
              + tag(9, "sections", struct.pack(">BI", 10, len(sections)) + b"".join(sections)) + b"\0")

    compressed = zlib.compress(nbt)
    data = struct.pack(">IB", len(compressed) + 1, 2) + compressed
    sectors = (len(data) + 4095) // 4096
    return struct.pack(">I", (2 << 8) | sectors) + bytes(8188) + data.ljust(sectors * 4096, b"\0")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("native", type=lambda p: Path(p).resolve())
    parser.add_argument("reference_jar", type=lambda p: Path(p).resolve())
    parser.add_argument("--java", default="java")
    args = parser.parse_args()
    java = [args.java, "-Xmx384M", "-cp", args.reference_jar, ROOT / "native/tests/TerrainReference.java"]
    fixtures = ROOT / "cli/src/test/resources/integration/worlds"
    fixture = fixtures / "JAVA_1_19_4.zip"

    with TemporaryDirectory() as work, ZipFile(fixture) as archive:
        work = Path(work)
        mappings = work / "blocks.fcb"
        subprocess.run([*java, "mappings", ROOT / "cli/data/java/1.19.4/blocks.json", mappings], check=True)

        names = [name for name in archive.namelist() if name.startswith("region/") and name.endswith(".mca")]
        count, waterlogged = 0, 0
        for name in [*names, "synthetic/r.-1.1.mca"]:
            with TemporaryDirectory(dir=work) as temporary:
                temp = Path(temporary)
                region = temp / Path(name).name
                data = synthetic_region() if name.startswith("synthetic/") else archive.read(name)
                region_count, wet_count = compare_region(args.native, java, mappings, region, data, temp)
                count += region_count
                waterlogged += wet_count

        regions = work / "region"
        regions.mkdir()
        (regions / "r.-1.1.mca").write_bytes(synthetic_region())
        (regions / "r.0.0.mca").write_bytes(synthetic_region())
        directory_records = work / "directory.bin"
        with directory_records.open("wb") as stream:
            subprocess.run([args.native, "java-bedrock-terrain", work, mappings], stdout=stream, check=True)
        assert len(load_records(directory_records)) == 8, "Expected three terrain sections and one column per region"

        wrong_version = work / "r.0.0.mca"
        wrong_version.write_bytes(synthetic_region(3700))
        result = subprocess.run([args.native, "java-bedrock-terrain", wrong_version, mappings],
                                capture_output=True, check=False)
        assert result.returncode == 1 and not result.stdout
        assert b"does not match the terrain mappings" in result.stderr

        assert waterlogged >= 2, "Synthetic test must include waterlogged subchunks"
        print(f"{count:,} terrain keys and payloads matched byte for byte ({waterlogged:,} with liquid layers)")

    count, waterlogged = 0, 0
    versions = "3837", "671"
    with TemporaryDirectory() as work, ZipFile(fixtures / "JAVA_1_20_5.zip") as archive:
        work = Path(work)
        mappings = work / "blocks.fcb"
        subprocess.run([*java, "mappings", ROOT / "cli/data/java/1.20.5/blocks.json", mappings, *versions], check=True)
        for name in archive.namelist():
            if not name.startswith("region/") or not name.endswith(".mca"):
                continue
            with TemporaryDirectory(dir=work) as temporary:
                temp = Path(temporary)
                region_count, wet_count = compare_region(args.native, java, mappings, temp / Path(name).name,
                                                          archive.read(name), temp, versions)
                count += region_count
                waterlogged += wet_count
    print(f"{count:,} mixed Java 1.20.4 / 1.20.5 terrain records matched byte for byte ({waterlogged:,} with liquid layers)")


if __name__ == "__main__":
    main()
