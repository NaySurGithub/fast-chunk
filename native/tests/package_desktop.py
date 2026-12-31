"""Put the interface, the tables and the engine into the graphical application, and check the result."""
import hashlib
from pathlib import Path
import platform
import plistlib
import shutil
import subprocess
import sys
import tarfile


ROOT = Path(__file__).resolve().parents[2]
PACKAGE = ROOT / "native/build/package"
STAGE = ROOT / "native/build/desktop"
ARTIFACTS = ROOT / "build/desktop-artifacts"


def write_checksum(path):
    with path.open("rb") as stream:
        checksum = hashlib.file_digest(stream, "sha256").hexdigest()
    path.with_name(path.name + ".sha256").write_text(f"{checksum}  {path.name}\n", encoding="ascii")


def collect_resources(directory, extension):
    shutil.copytree(ROOT / "app/ui/build", directory / "ui", ignore=shutil.ignore_patterns("*.map"))
    shutil.copy(PACKAGE / "conversion-tables.bin", directory)
    shutil.copy(ROOT / f"cli/build/libs/packaged/chunker-cli/chunker-cli{extension}", directory / f"chunker-engine{extension}")
    (directory / "licenses").mkdir()
    shutil.copy(ROOT / "LICENSE", directory / "licenses/LICENSE-Chunker.txt")
    for notice in PACKAGE.glob("LICENSE-*.txt"):
        shutil.copy(notice, directory / "licenses")


def build_macos_icon(directory):
    icons = STAGE / "icon.iconset"
    icons.mkdir()
    for size in (16, 32, 128, 256):
        for scale, suffix in ((1, ""), (2, "@2x")):
            subprocess.run(["sips", "-z", str(size * scale), str(size * scale), ROOT / "app/ui/public/favicon.png",
                            "--out", icons / f"icon_{size}x{size}{suffix}.png"], check=True, stdout=subprocess.DEVNULL)
    subprocess.run(["iconutil", "--convert", "icns", icons, "--output", directory / "icon.icns"], check=True)


def package_macos(name):
    application = STAGE / "Fast-chunk.app"
    program = application / "Contents/MacOS/Fast-chunk"
    program.parent.mkdir(parents=True)
    shutil.copy(PACKAGE / "desktop/Fast-chunk", program)
    resources = application / "Contents/Resources"
    collect_resources(resources, "")
    build_macos_icon(resources)
    version = subprocess.check_output([program, "--version"], text=True).split()[-1]
    with (application / "Contents/Info.plist").open("wb") as output:
        plistlib.dump({
            "CFBundleExecutable": "Fast-chunk",
            "CFBundleIconFile": "icon",
            "CFBundleIdentifier": "app.fastchunk",
            "CFBundleName": "Fast-chunk",
            "CFBundlePackageType": "APPL",
            "CFBundleShortVersionString": version,
            "CFBundleVersion": version,
            "LSMinimumSystemVersion": "13.3",
            "NSHighResolutionCapable": True,
        }, output)
    # Without a developer account, this signature only allows the application to start on Apple Silicon.
    subprocess.run(["codesign", "--force", "--sign", "-", resources / "chunker-engine"], check=True)
    subprocess.run(["codesign", "--force", "--sign", "-", application], check=True)
    subprocess.run(["codesign", "--verify", "--strict", "--deep", application], check=True)
    archive = ARTIFACTS / f"{name}.tar.gz"
    with tarfile.open(archive, "w:gz", compresslevel=6) as output:
        output.add(application, arcname=application.name)
    return archive, program


def package_single_file(name, extension):
    resources = STAGE / "resources"
    resources.mkdir()
    collect_resources(resources, extension)
    target = ARTIFACTS / f"{name}{extension}"
    subprocess.run([PACKAGE / f"fast-chunk-native{extension}", "bundle", PACKAGE / f"desktop/Fast-chunk{extension}", resources, target], check=True)
    return target, target


def main():
    for directory in (STAGE, ARTIFACTS):
        shutil.rmtree(directory, ignore_errors=True)
        directory.mkdir(parents=True)
    if sys.platform == "darwin":
        architecture = "arm64" if platform.machine() == "arm64" else "x64"
        artifact, program = package_macos(f"Fast-chunk-macos-{architecture}")
    elif sys.platform == "win32":
        artifact, program = package_single_file("Fast-chunk-windows-x64", ".exe")
    else:
        artifact, program = package_single_file("Fast-chunk-linux-x64", "")
    write_checksum(artifact)
    print(f"{artifact.name}: {artifact.stat().st_size / 1e6:.1f} MB", flush=True)
    subprocess.run([sys.executable, "-u", Path(__file__).with_name("desktop_test.py"), program], check=True)


if __name__ == "__main__":
    main()
