"""Archive the graphical Fast-chunk build without depending on an installer."""
import argparse
import hashlib
from pathlib import Path
import shutil
import subprocess
import tarfile
import time
import zipfile


ROOT = Path(__file__).resolve().parents[2]


def write_checksum(path):
    with path.open("rb") as stream:
        checksum = hashlib.file_digest(stream, "sha256").hexdigest()
    path.with_name(path.name + ".sha256").write_text(f"{checksum}  {path.name}\n", encoding="ascii")


def verify_window(executable):
    """Start the Windows application and wait until its window shows the interface."""
    query = "Get-Process | Where-Object { $_.MainWindowTitle } | ForEach-Object { $_.MainWindowTitle }"
    started = time.monotonic()
    process = subprocess.Popen([executable])
    try:
        while time.monotonic() - started < 180:
            titles = subprocess.run(["powershell", "-NoProfile", "-Command", query], capture_output=True, text=True).stdout
            # The page sets this title, the window has another one until then.
            if "Chunker" in titles and "Chunker..." not in titles:
                print(f"{executable.name} opened its window after {time.monotonic() - started:.1f} s")
                return
            time.sleep(0.5)
        raise RuntimeError(f"{executable.name} did not open its window. Open windows: {titles}")
    finally:
        subprocess.run(["taskkill", "/F", "/T", "/PID", str(process.pid)], capture_output=True)
        subprocess.run(["taskkill", "/F", "/IM", "Fast-chunk.exe"], capture_output=True)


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
        with zipfile.ZipFile(archive, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as output:
            for path in sorted(stage.rglob("*")):
                if path.is_file():
                    output.write(path, name + "/" + path.relative_to(stage).as_posix())
    else:
        archive = artifacts / f"{name}.tar.gz"
        with tarfile.open(archive, "w:gz", compresslevel=6) as output:
            output.add(stage, arcname=name)
    write_checksum(archive)
    if windows:
        verify_window(executable)
        portable = Path(shutil.copy(dist / f"Fast-chunk-{args.version}.exe", artifacts))
        write_checksum(portable)
        verify_window(portable)


if __name__ == "__main__":
    main()
