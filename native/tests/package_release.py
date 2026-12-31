"""Verify and archive the command-line release on its target platform."""
import argparse
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import tarfile
import tempfile
import zipfile

from schematic_test import verify_huge_schematic, verify_schematic_messenger, verify_schematics


ROOT = Path(__file__).resolve().parents[2]


def verify_package(launcher, version):
    output = subprocess.check_output([launcher, "--version"], text=True).strip()
    if output != f"Fast-chunk {version}":
        raise RuntimeError(f"Unexpected launcher version: {output}")

    # The archive has to work without any Java installation.
    environment = os.environ.copy()
    environment.pop("JAVA_HOME", None)
    if os.name == "nt":
        system = Path(environment["SYSTEMROOT"])
        environment["PATH"] = os.pathsep.join(map(str, (system / "System32", system)))
    else:
        environment["PATH"] = ""
    with tempfile.TemporaryDirectory(prefix="Fast-chunk é世 release ") as scratch:
        work = Path(scratch)
        fixtures = ROOT / "cli/src/test/resources/integration/worlds"
        for fixture, target in (("JAVA_1_12_2", "BEDROCK_1_20_80"), ("BEDROCK_R12", "JAVA_1_19_4")):
            source = work / fixture
            destination = work / target
            source.mkdir()
            subprocess.run([launcher, "extract", fixtures / (fixture + ".zip"), source], check=True)
            result = subprocess.run([launcher, "-i", source, "-f", target, "-o", destination],
                                    check=True, capture_output=True, text=True, env=environment)
            print(result.stdout, end="")
            if target.startswith("BEDROCK"):
                if not (destination / "db/CURRENT").is_file() or not re.search(
                        r"^Conversion complete! Took \d+ms$", result.stdout, re.MULTILINE):
                    raise RuntimeError("The launcher did not create a Bedrock world through the native converter.")
            elif not (destination / "level.dat").is_file():
                raise RuntimeError("The compiled engine did not create a Java world.")

    verify_schematics([launcher], environment=environment)
    verify_schematic_messenger([launcher], environment=environment)
    verify_huge_schematic([launcher], environment=environment)

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--version", required=True)
    parser.add_argument("--platform", required=True)
    args = parser.parse_args()
    stage = ROOT / "native/build/package"
    windows = args.platform == "windows-x64"
    extension = ".exe" if windows else ""
    launcher = (stage / f"fast-chunk-native{extension}").rename(stage / f"fast-chunk{extension}")
    # Headers and libraries of the dependencies, and the graphical application, which has its own package.
    for directory in ("bin", "desktop", "include", "lib", "share"):
        shutil.rmtree(stage / directory, ignore_errors=True)
    shutil.copytree(ROOT / "cli/build/libs/packaged/chunker-cli", stage / "chunker-cli")
    shutil.copyfile(ROOT / "README.md", stage / "README.md")
    shutil.copyfile(ROOT / "LICENSE", stage / "LICENSE-Chunker.txt")
    if not (stage / "conversion-tables.bin").is_file():
        raise RuntimeError("The conversion tables are missing.")
    verify_package(launcher, args.version)

    artifacts = ROOT / "build/artifacts"
    artifacts.mkdir(parents=True, exist_ok=True)
    name = f"fast-chunk-{args.version}-{args.platform}"
    if windows:
        archive = artifacts / f"{name}.zip"
        with zipfile.ZipFile(archive, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as output:
            for path in sorted(stage.rglob("*")):
                if path.is_file():
                    output.write(path, name + "/" + path.relative_to(stage).as_posix())
    else:
        archive = artifacts / f"{name}.tar.gz"
        with tarfile.open(archive, "w:gz", compresslevel=6) as output:
            output.add(stage, arcname=name)

    with archive.open("rb") as stream:
        checksum = hashlib.file_digest(stream, "sha256").hexdigest()
    archive.with_name(archive.name + ".sha256").write_text(f"{checksum}  {archive.name}\n", encoding="ascii")


if __name__ == "__main__":
    main()
