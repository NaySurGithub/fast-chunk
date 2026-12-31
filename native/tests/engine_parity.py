"""Compare the compiled Chunker engine with the reference release running on a JVM.

With --trace, run the same conversions on a GraalVM JVM instead and update the reflection metadata of the engine."""
import argparse
import gzip
import json
import os
from pathlib import Path
import re
import struct
import subprocess
from tempfile import TemporaryDirectory
from zipfile import ZipFile
import zlib

from preview_parity import Backend, read_map, read_png, read_settings
from world_parity import ROOT, assert_matching_records, read_records


METADATA = ROOT / "cli/src/native-image/reachability-metadata.json"
CASES = [("BEDROCK_R20_80", "JAVA_1_20_5"), ("BEDROCK_R12", "JAVA_1_12_2"), ("BEDROCK_R18_30", "JAVA_26_4"),
         ("BEDROCK_R19_30", "JAVA_1_8_8"), ("JAVA_1_19_4", "JAVA_26_4"), ("JAVA_1_12_2", "JAVA_1_21_4"),
         ("JAVA_1_20_5", "JAVA_1_16_5"), ("JAVA_1_16_5", "JAVA_1_17_1"), ("BEDROCK_R12", "BEDROCK_1_20_80"),
         ("BEDROCK_R20_80", "BEDROCK_1_12_0"), ("BEDROCK_R18_30", "BEDROCK_1_26_70"), ("JAVA_1_19_4", "BEDROCK_1_20_80")]
SETTINGS = {
    "nbtSettings": {"LevelName": "Café 世界"},
    "mappings": {"identifiers": [{"old_identifier": "minecraft:dirt", "new_identifier": "minecraft:stone"}]},
    "biomeMappings": {"minecraft:plains": "minecraft:desert"},
    "inputToOutputDimension": {"minecraft:overworld": "minecraft:overworld", "minecraft:the_nether": "example:deep"},
    "customDimensions": {"dimensions": [{"identifier": "example:deep", "biomeHeight": 24}]},
    "pruningList": {"configs": {"minecraft:overworld": {"include": True, "regions": [
        {"minChunkX": -8, "minChunkZ": -8, "maxChunkX": 8, "maxChunkZ": 8}]}}},
}


def decode(data):
    """Decode big-endian NBT to nested values which do not depend on the order of tags."""
    def value(kind, position):
        if kind <= 6:
            layout = ">" + "_bhiqfd"[kind]
            size = struct.calcsize(layout)
            return (kind, data[position:position + size]), position + size
        if kind == 8:
            size = struct.unpack_from(">H", data, position)[0]
            return (kind, data[position + 2:position + 2 + size]), position + 2 + size
        if kind in (7, 11, 12):
            size = struct.unpack_from(">i", data, position)[0] * {7: 1, 11: 4, 12: 8}[kind]
            return (kind, data[position + 4:position + 4 + size]), position + 4 + size
        if kind == 9:
            element, count = struct.unpack_from(">bi", data, position)
            position += 5
            entries = []
            for _ in range(count):
                entry, position = value(element, position)
                entries.append(entry)
            return (kind, entries), position
        entries = {}
        while data[position]:
            child, size = struct.unpack_from(">bH", data, position)
            name = data[position + 3:position + 3 + size]
            entries[name], position = value(child, position + 3 + size)
        return (kind, entries), position + 1

    return value(data[0], 3 + struct.unpack_from(">H", data, 1)[0])[0]


def read_java_world(world):
    entries = {}
    for path in world.rglob("*"):
        if not path.is_file():
            continue
        name, data = path.relative_to(world).as_posix(), path.read_bytes()
        if path.suffix == ".mca":
            for index in range(1024):
                offset = int.from_bytes(data[index * 4:index * 4 + 3], "big") * 4096
                if offset:
                    size = int.from_bytes(data[offset:offset + 4], "big")
                    entries[name, index] = decode(zlib.decompress(data[offset + 5:offset + 4 + size]))
        elif data.startswith(b"\x1f\x8b"):
            entries[name] = decode(gzip.decompress(data))
        else:
            entries[name] = data
    level = entries["level.dat"][1]
    level.get(b"Data", level.get(b"data", (10, {})))[1].pop(b"LastPlayed", None)
    return entries


def compare_worlds(reference, expected, actual, target, name):
    if target.startswith("JAVA"):
        stock, engine = read_java_world(expected), read_java_world(actual)
        assert stock.keys() == engine.keys(), (name, stock.keys() ^ engine.keys())
        different = [key for key in stock if stock[key] != engine[key]]
        assert not different, (name, different[:10])
        return len(stock)
    records = []
    for world in (expected, actual):
        subprocess.run([*reference, "WorldReference", "dump", world / "db", world / "records.bin"], check=True)
        # Entities receive their number in the order in which threads finish.
        records.append({key: value for key, value in read_records(world / "records.bin").items()
                        if not key.startswith((b"actorprefix", b"digp"))})
    assert_matching_records(*records, name)
    return len(records[0])


def warnings(output):
    return sorted(re.sub(r"@[0-9a-f]+\b", "@", line) for line in output.splitlines() if line.startswith("Missing "))


def run_cases(engine, stock, reference, worlds, work):
    for source, target in CASES:
        case = work / f"{source} {target}"
        outputs = []
        # Chunker's own launcher on Windows only accepts paths in the system encoding.
        for side, command in (("stock", stock), ("engine é世", engine)):
            result = subprocess.run([*command, "-i", worlds / source, "-f", target, "-o", case / side],
                                    capture_output=True, text=True, encoding="utf-8", errors="replace")
            assert result.returncode == 0 and (case / side / "level.dat").is_file(), (source, target, result.stdout[-500:], result.stderr[-2000:])
            outputs.append(warnings(result.stderr + result.stdout))
        assert outputs[0] == outputs[1], (source, target)
        count = compare_worlds(reference, case / "stock", (case / "engine é世").rename(case / "engine"), target, f"{source} to {target}")
        print(f"{source} to {target}: {count} entries and {len(outputs[0])} warnings matched Chunker", flush=True)

    # Every option of the command line, keeping the original NBT.
    options = ["-i", worlds / "JAVA_1_20_5", "-f", "JAVA_1_20_5", "-k",
               "-m", json.dumps(SETTINGS["mappings"]), "-b", json.dumps(SETTINGS["biomeMappings"]),
               "-s", json.dumps({"LevelName": "Options", "Difficulty": 3}), "-p", json.dumps(SETTINGS["pruningList"]),
               "-r", json.dumps(SETTINGS["customDimensions"]), "-d", json.dumps(SETTINGS["inputToOutputDimension"]),
               "-c", json.dumps({"itemConversion": False, "discardEmptyChunks": True})]
    case = work / "options"
    for side, command in (("stock", stock), ("engine", engine)):
        subprocess.run([*command, *options, "-o", case / side], check=True, capture_output=True)
    compare_worlds(reference, case / "stock", case / "engine", "JAVA", "options")
    for option in ("--help", "--version"):
        subprocess.run([*engine, option], check=True, stdout=subprocess.DEVNULL)
    print("All command-line options matched Chunker", flush=True)

    with Backend(stock) as expected, Backend(engine) as actual:
        for source in ("BEDROCK_R12", "BEDROCK_R20_80", "JAVA_1_19_4"):
            case = work / f"{source} app"
            for side, backend in (("stock", expected), ("engine", actual)):
                backend.request("settings", worlds / source, case / side / "settings")
                backend.request("preview", worlds / source, case / side / "preview")
                backend.request("convert", worlds / source, case / side / "world", outputType="JAVA_1_20_5", **SETTINGS)
            left, right = case / "stock", case / "engine"
            assert read_settings(left / "settings") == read_settings(right / "settings"), source
            for image in (left / "settings").glob("*.png"):
                assert read_png(image) == read_png(right / "settings" / image.name), (source, image.name)
            assert read_map(left / "preview/map.bin") == read_map(right / "preview/map.bin"), source
            for image in (left / "preview").glob("*.png"):
                assert read_png(image) == read_png(right / "preview" / image.name), (source, image.name)
            compare_worlds(reference, left / "world", right / "world", "JAVA", source)
            biomes = [backend.request("biomes", worlds / source, case / side / "biomes", outputType="JAVA_1_20_5")["output"]
                      for side, backend in (("stock", expected), ("engine", actual))]
            assert biomes[0] == biomes[1] and biomes[0], source
            actual.request("kill", worlds / source, case / "kill")
            print(f"{source}: settings, preview and a customized conversion for the app matched Chunker", flush=True)


def trace(graal, jar, worlds, work):
    configuration = work / "configuration"
    java = [Path(graal) / "bin/java", f"-agentlib:native-image-agent=config-merge-dir={configuration}", "-jar", jar]
    configuration.mkdir()
    (configuration / METADATA.name).write_text(METADATA.read_text(encoding="utf-8"), encoding="utf-8")
    for source, target in CASES:
        subprocess.run([*java, "-i", worlds / source, "-f", target, "-o", work / f"{source}-{target}"], check=True)
    with Backend(java) as backend:
        for source in ("BEDROCK_R12", "JAVA_1_19_4"):
            for kind in ("settings", "preview"):
                backend.request(kind, worlds / source, work / source / kind)
            backend.request("convert", worlds / source, work / source / "world", outputType="JAVA_1_20_5", **SETTINGS)
    metadata = json.loads((configuration / METADATA.name).read_text(encoding="utf-8"))
    # Libraries only check whether these exist, and work without them.
    optional = ("groovy.", "java.sql.", "sun.text.")
    entries = {json.dumps(entry["type"]): entry for entry in metadata["reflection"]
               if not str(entry["type"]).startswith(optional)}
    # The app protocol creates its messages through reflection, including those which no conversion above sends.
    with ZipFile(jar) as archive:
        for name in archive.namelist():
            if re.match(r"com/hivemc/chunker/(cli/messenger/messaging|mapping/Dimension|pruning)[^-]*\.class$", name):
                kind = name.removesuffix(".class").replace("/", ".")
                entries.setdefault(json.dumps(kind), {"type": kind})
    for entry in entries.values():
        # Gson creates these classes without calling a constructor.
        if str(entry["type"]).startswith("com.hivemc."):
            entry.update(unsafeAllocated=True, allDeclaredFields=True, allDeclaredConstructors=True)
    metadata["reflection"] = [entries[key] for key in sorted(entries)]
    METADATA.write_text(json.dumps(metadata, indent=2) + "\n", encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("engine", type=Path, help="The compiled engine, or the engine JAR with --trace")
    parser.add_argument("reference_jar", type=lambda p: Path(p).resolve())
    parser.add_argument("--java", default="java")
    parser.add_argument("--trace", metavar="GRAALVM_HOME")
    args = parser.parse_args()
    with TemporaryDirectory(prefix="Fast-chunk engine ") as directory:
        work = Path(directory)
        worlds = work / "worlds"
        for source in {source for source, _ in CASES}:
            with ZipFile(ROOT / f"cli/src/test/resources/integration/worlds/{source}.zip") as archive:
                archive.extractall(worlds / source)
        if args.trace:
            trace(args.trace, args.engine.resolve(), worlds, work)
            return
        java = Path(args.java)
        classes = work / "classes"
        compiler = java.with_name("javac.exe" if java.suffix == ".exe" else "javac")
        subprocess.run([str(compiler), "-cp", args.reference_jar, "-d", classes,
                        ROOT / "native/tests/TerrainReference.java", ROOT / "native/tests/WorldReference.java"], check=True)
        encoding = ["-Dfile.encoding=UTF-8", "-Dsun.stdout.encoding=UTF-8", "-Dsun.stderr.encoding=UTF-8"]
        run_cases([args.engine.resolve()], [args.java, "-Xmx2G", *encoding, "-jar", args.reference_jar],
                  [args.java, "-Xmx1G", "-cp", os.pathsep.join(map(str, (args.reference_jar, classes)))], worlds, work)


if __name__ == "__main__":
    main()
