"""Archive the graphical Fast-chunk build without depending on an installer."""
import argparse
import hashlib
from pathlib import Path
import tarfile
import zipfile


ROOT = Path(__file__).resolve().parents[2]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--version", required=True)
    parser.add_argument("--platform", required=True)
    args = parser.parse_args()
    dist = ROOT / "app/electron/dist"
    platform = args.platform
    windows = platform == "windows-x64"
    if windows:
        stage = dist / "win-unpacked"
        executable = stage / "Fast-chunk.exe"
    elif platform == "linux-x64":
        stage = dist / "linux-unpacked"
        executable = stage / "fast-chunk"
    else:
        applications = list(dist.glob("mac*/Fast-chunk.app"))
        if len(applications) != 1:
            raise RuntimeError(f"Expected one macOS application, found {applications}")
        stage = applications[0].parent
        executable = applications[0] / "Contents/MacOS/Fast-chunk"
    if not executable.is_file():
        raise RuntimeError(f"The graphical launcher is missing: {executable}")
    resources = executable.parent / "resources" if not platform.startswith("macos-") else executable.parent.parent / "Resources"
    if not (resources / "app.asar").is_file() or not (resources / "native/conversion-tables.bin").is_file():
        raise RuntimeError(f"The graphical package is missing its UI or conversion tables: {resources}")

    artifacts = ROOT / "build/desktop-artifacts"
    artifacts.mkdir(parents=True, exist_ok=True)
    name = f"fast-chunk-desktop-{args.version}-{platform}"
    if windows:
        archive = artifacts / f"{name}.zip"
        with zipfile.ZipFile(archive, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=1) as output:
            for path in sorted(stage.rglob("*")):
                if path.is_file():
                    output.write(path, name + "/" + path.relative_to(stage).as_posix())
    else:
        archive = artifacts / f"{name}.tar.gz"
        with tarfile.open(archive, "w:gz", compresslevel=1) as output:
            output.add(stage, arcname=name)
    with archive.open("rb") as stream:
        checksum = hashlib.file_digest(stream, "sha256").hexdigest()
    archive.with_name(archive.name + ".sha256").write_text(f"{checksum}  {archive.name}\n", encoding="ascii")


if __name__ == "__main__":
    main()
