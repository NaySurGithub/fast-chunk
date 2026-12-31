"""Drive the graphical application through the messages of its interface, without a window."""
import argparse
import gzip
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
from tempfile import TemporaryDirectory
import threading
import time
from uuid import uuid4
from zipfile import ZipFile

from schematic_test import LARGE, mcedit_schematic, schematic, verify_java


ROOT = Path(__file__).resolve().parents[2]
WORLDS = ROOT / "cli/src/test/resources/integration/worlds"


class Application:
    def __init__(self, program, *options, errors=None, data=None):
        environment = {**os.environ, "LOCALAPPDATA": str(data), "XDG_CACHE_HOME": str(data)} if data else None
        self.process = subprocess.Popen([program, "headless", *options], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                        stderr=errors, env=environment, text=True, encoding="utf-8")
        self.condition = threading.Condition()
        self.messages = []
        threading.Thread(target=self.read, daemon=True).start()

    def read(self):
        for line in self.process.stdout:
            with self.condition:
                self.messages.append(json.loads(line))
                self.condition.notify_all()
        with self.condition:
            self.messages.append(None)
            self.condition.notify_all()

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.process.stdin.close()
        assert self.process.wait(timeout=60) == 0

    def write(self, message):
        self.process.stdin.write(json.dumps(message) + "\n")
        self.process.stdin.flush()

    def wait(self, accept, timeout=300):
        end = time.monotonic() + timeout
        with self.condition:
            position = 0
            while True:
                while position < len(self.messages):
                    message = self.messages[position]
                    if message is None:
                        raise RuntimeError("The application stopped")
                    if accept(message):
                        return self.messages.pop(position)
                    position += 1
                if not self.condition.wait(end - time.monotonic()):
                    raise TimeoutError(self.messages[-5:])

    def load(self, url):
        self.write({"type": "load", "url": url})
        return self.wait(lambda message: message.get("type") == "loaded")


class Page:
    """One connection, as made by the interface."""

    def __init__(self, application):
        self.application, self.session = application, str(uuid4())
        application.write({"type": "connect", "session": self.session})
        assert self.event("open")

    def event(self, kind):
        return self.application.wait(lambda message: message.get("session") == self.session and message["event"]["type"] == kind)["event"]

    def send(self, kind, method, **fields):
        request = str(uuid4())
        data = json.dumps({"type": kind, "method": method, "requestId": request, **fields})
        self.application.write({"type": "event", "session": self.session, "event": {"type": "message", "data": data}})
        return request

    def answer(self, request):
        """Return the response or error, and the progress before it."""
        progress = []

        def accept(message):
            return (message.get("session") == self.session and message["event"]["type"] == "message"
                    and json.loads(message["event"]["data"])["requestId"] == request)
        while True:
            message = json.loads(self.application.wait(accept)["event"]["data"])
            if not message.get("continue"):
                return message, progress
            progress.append(message)

    def flow(self, method, **fields):
        return self.answer(self.send("flow", method, **fields))

    def expect(self, method, **fields):
        message, _ = self.flow(method, **fields)
        assert message["type"] == "response", (method, message)
        return message.get("output")

    def close(self):
        self.application.write({"type": "event", "session": self.session, "event": {"type": "close"}})


def write_tar(path, world, compression):
    buffer = io.BytesIO()
    with tarfile.open(fileobj=buffer, mode="w", format=tarfile.PAX_FORMAT) as archive:
        archive.add(world, arcname="./Monde é世/" + "long directory name " * 8)
        # Entries which leave the world must not be extracted.
        outside = tarfile.TarInfo("./Monde é世/" + "long directory name " * 8 + "/../../../escaped.txt")
        archive.addfile(outside)
    data = buffer.getvalue()
    path.write_bytes(gzip.compress(data, 1) if compression == "gz" else data)


def check_world(application, work, name, source, formats, schematic_input=False):
    page = Page(application)
    selection = page.expect("select_world", path=str(source))
    kind = selection["version"]["input"]["id"]
    assert selection["schematic"] == schematic_input and selection["session"] == page.session
    settings = page.expect("generate_settings")
    assert list(settings["settings"])[:2] == ["World Settings", "Game Rules"]
    assert settings["dimensions"][0] == "minecraft:overworld", settings["dimensions"]
    preview, progress = page.flow("generate_preview")
    assert len(preview["output"]) > 100 and (progress or kind.startswith("BEDROCK"))
    assert application.load(f"static://blocks/{kind}")["mime"] == "text/json"
    for output in formats:
        assert page.answer(page.send("settings", "set_output_name", name="Mon monde: é!"))[0]["type"] == "response"
        converted, progress = page.flow("convert", outputType=output)
        assert converted["type"] == "response", converted
        download = converted["output"]["download"]
        assert download.endswith("/Mon_monde_.mcworld" if output.startswith("BEDROCK") else "/Mon_monde_.zip"), download
        assert any(message.get("name") == "Zipping output" for message in progress)
        saved = work / f"{name} {output} é世.zip"
        application.write({"type": "saveTo", "path": str(saved)})
        page.expect("save", url=download)
        with ZipFile(saved) as archive:
            assert "level.dat" in archive.namelist() and archive.testzip() is None
            if schematic_input and output == "JAVA_1_19_4":
                extracted = work / "extracted"
                archive.extractall(extracted)
                verify_java(extracted, LARGE)
                shutil.rmtree(extracted)
        application.write({"type": "saveTo", "path": None})
        assert page.flow("save", url=download)[0]["error"] == "Saving was cancelled."
    page.close()
    assert page.event("close")
    print(f"{name}: import, settings, preview, {len(formats)} conversions and saving passed", flush=True)


class Releases(ThreadingHTTPServer):
    """Offers one version of the application like GitHub does."""

    def __init__(self, version, content, checksum):
        super().__init__(("127.0.0.1", 0), ReleaseRequest)
        self.version, self.content, self.checksum = version, content, checksum
        threading.Thread(target=self.serve_forever, daemon=True).start()


class ReleaseRequest(BaseHTTPRequestHandler):
    def do_HEAD(self):
        self.do_GET()

    def do_GET(self):
        path = self.path
        if path == "/latest":
            return self.answer(302, location=f"/tag/v{self.server.version}")
        if path.startswith(f"/download/v{self.server.version}/Fast-chunk-"):
            # Downloads lead to another server.
            return self.answer(302, location="/files/" + path.rsplit("/", 1)[1])
        if path.startswith("/files/"):
            return self.answer(200, f"{self.server.checksum}  file\n".encode() if path.endswith(".sha256") else self.server.content)
        return self.answer(404)

    def answer(self, status, body=b"", location=None):
        self.send_response(status)
        if location:
            self.send_header("Location", f"http://127.0.0.1:{self.server.server_port}{location}")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if self.command == "GET":
            self.wfile.write(body)

    def log_message(self, *_):
        pass


def check_updates(program, work):
    version = subprocess.check_output([program, "--version"], text=True).split()[-1]
    if not version.replace(".", "").isdigit():
        print("Updates skipped, development versions never change")
        return
    bundle = sys.platform == "darwin"
    installed = program.parents[2] if bundle else program
    folder = work / "Programmes é世"
    folder.mkdir()
    copy = folder / ("My converter.app" if bundle else "My converter" + program.suffix)
    launch = copy / "Contents/MacOS/Fast-chunk" if bundle else copy

    def reset():
        for path in folder.iterdir():
            shutil.rmtree(path) if path.is_dir() else path.unlink()
        shutil.copytree(installed, copy, symlinks=True) if bundle else shutil.copy(installed, copy)

    def content():
        return (copy / "marker").read_bytes() if (copy / "marker").exists() else None if bundle else copy.read_bytes()

    new = b"The new version " * 100_000
    download = new
    if bundle:
        buffer = io.BytesIO()
        with tarfile.open(fileobj=buffer, mode="w:gz") as archive:
            entry = tarfile.TarInfo("Fast-chunk.app/marker")
            entry.size = len(new)
            archive.addfile(entry, io.BytesIO(new))
        download = buffer.getvalue()
    checksum = hashlib.sha256(download).hexdigest()
    reset()
    original = content()

    # Installing also has to work from another drive.
    drives = (ROOT / "native/build", Path("/dev/shm"))
    other_drive = next((path for path in drives if path.is_dir() and path.stat().st_dev != work.stat().st_dev), None)

    def run(offered, checksum, message, second=False, writable=True, data=work / "data"):
        reset()
        if not writable:
            folder.chmod(0o555)
        releases = Releases(offered, download, checksum)
        with (work / "updates.log").open("w+", encoding="utf-8") as log:
            with Application(launch, "--updates", f"http://127.0.0.1:{releases.server_port}", errors=log, data=data) as application:
                end = time.monotonic() + (60 if message else 3)
                while time.monotonic() < end and not (message and message in Path(log.name).read_text("utf-8")):
                    time.sleep(0.1)
                assert content() == original, "The application changed while it was running"
                if second:
                    # The files stay while another window needs them.
                    other = Application(launch, data=data)
                    other.load("app://ui/index.html")
            text = Path(log.name).read_text("utf-8")
            assert message in text if message else not text, text
        releases.shutdown()
        folder.chmod(0o755)
        if second:
            assert content() == original
            other.__exit__()
        rest = [path.name for path in folder.iterdir() if path != copy]
        # Windows cannot remove a program before it ends, so the next start does it.
        assert not list(data.rglob("update-*")), "The download was not removed"
        assert not rest or sys.platform == "win32" and rest == [copy.name + ".old"], rest

    run("999.0.0", checksum, "Update: v999.0.0 is ready")
    assert content() == new, "The update was not installed"
    if other_drive:
        with TemporaryDirectory(dir=other_drive) as data:
            run("999.0.0", checksum, "Update: v999.0.0 is ready", data=Path(data))
        assert content() == new, "The update was not installed from another drive"
        print("Updated from another drive")
    if sys.platform != "win32":
        run("999.0.0", checksum, None, writable=False)
        assert content() == original
    run("999.0.0", "0" * 64, "Update: The download is damaged")
    assert content() == original
    run(version, checksum, None)
    assert content() == original
    run("0.0.0", checksum, None)
    assert content() == original
    run("999.0.0", checksum, "Update: v999.0.0 is ready", second=True)
    if sys.platform == "win32":
        (folder / (copy.name + ".old")).write_bytes(b"")
        with Application(launch, "--updates", "http://127.0.0.1:9") as application:
            application.load("app://ui/index.html")
        assert [path.name for path in folder.iterdir()] == [copy.name], "The previous version was not removed"
    print("Updates passed", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("application", type=lambda p: Path(p).resolve())
    args = parser.parse_args()
    with TemporaryDirectory(prefix="Fast-chunk é世 desktop ") as directory:
        work = Path(directory)
        java, bedrock = work / "Java world", work / "Bedrock world"
        check_updates(args.application, work)
        for name, target in (("JAVA_1_19_4", java), ("BEDROCK_R20_80", bedrock)):
            with ZipFile(WORLDS / f"{name}.zip") as archive:
                archive.extractall(target)
        for compression in ("tar", "gz"):
            write_tar(work / f"world.{compression}", java, compression)
        (work / "World.schem").write_bytes(gzip.compress(schematic(3, size=LARGE)))
        (work / "World.schematic").write_bytes(gzip.compress(mcedit_schematic(LARGE, relative=True)))

        with Application(args.application, "-Xmx1G") as application:
            assert application.load("app://ui/index.html")["status"] == 200
            for url in ("app://ui/../Info.plist", "app://ui/missing.js", "static://other/JAVA_1_19_4", "static://blocks/JAVA_9_9"):
                assert application.load(url)["status"] == 404, url
            assert application.load(f"session://{uuid4()}/output.zip")["status"] == 401

            check_world(application, work, "Java folder", java, ["BEDROCK_R20_80", "JAVA_1_21_4"])
            check_world(application, work, "Bedrock folder", bedrock, ["JAVA_1_20_5", "BEDROCK_R21"])
            check_world(application, work, "Zip archive", WORLDS / "JAVA_1_16_5.zip", ["BEDROCK_R20_80"])
            check_world(application, work, "Tar archive", work / "world.tar", ["BEDROCK_R20_80"])
            check_world(application, work, "Compressed tar archive", work / "world.gz", ["BEDROCK_R20_80"])
            check_world(application, work, "Sponge schematic", work / "World.schem", ["BEDROCK_R20_80", "JAVA_1_19_4"], True)
            check_world(application, work, "MCEdit schematic", work / "World.schematic", ["JAVA_1_19_4"], True)

            page = Page(application)
            (work / "notes.txt").write_text("not a world")
            (work / "Broken.schem").write_bytes(gzip.compress(schematic(3, truncated=True)))
            for path, error in ((work / "notes.txt", "Provided file is not a supported archive."),
                                (work / "missing", "Failed to find input world."),
                                (work / "Broken.schem", "Could not read Broken.schem: Truncated schematic palette data")):
                assert page.flow("select_world", path=str(path))[0]["error"].startswith(error), path
            with ZipFile(work / "empty.zip", "w") as archive:
                archive.writestr("readme.txt", "")
            assert page.flow("select_world", path=str(work / "empty.zip"))[0]["error"] == "Provided file does not contain a Minecraft world."

            # Settings reach both engines, and the same format keeps the other files of the world.
            page.expect("select_world", path=str(java))
            for output, editing in (("BEDROCK_R20_80", False), ("JAVA_1_19_4", True)):
                for method, fields in (("set_world_settings", {"settings": {"LevelName": "Édité 世"}}),
                                       ("set_dimension_mappings", {"dimensions": {"minecraft:overworld": "minecraft:overworld"}}),
                                       ("set_biome_mappings", {"biomes": {"minecraft:plains": "minecraft:desert"}}),
                                       ("set_block_mappings", {"mappings": {"identifiers": []}})):
                    kind = "settings" if method in ("set_world_settings",) else "mappings"
                    assert page.answer(page.send(kind, method, **fields))[0]["type"] == "response"
                converted = page.expect("convert", outputType=output, editing=editing)
                saved = work / "edited.zip"
                application.write({"type": "saveTo", "path": str(saved)})
                page.expect("save", url=converted["download"])
                with ZipFile(saved) as archive:
                    data = archive.read("level.dat")
                    data = gzip.decompress(data) if data.startswith(b"\x1f\x8b") else data
                    assert "Édité 世".encode() in data
                    assert not editing or any(name.startswith("playerdata/") for name in archive.namelist())

            # Cancelling stops either engine, and the session stays usable.
            for output in ("BEDROCK_R20_80", "JAVA_1_21_4"):
                conversion = page.send("flow", "convert", outputType=output)
                cancel = page.send("flow", "cancel")
                assert page.answer(cancel)[0]["type"] == "response"
                result = page.answer(conversion)[0]
                assert result.get("cancelled") or result["type"] == "response", result
            page.expect("convert", outputType="BEDROCK_R20_80")
            page.close()
            print("Errors, settings, editing and cancelling passed", flush=True)

            # A page which reloads leaves its session behind, which also ends with the application.
            Page(application).send("flow", "select_world", path=str(java))
            Page(application).send("flow", "select_world", path=str(bedrock))


if __name__ == "__main__":
    main()
