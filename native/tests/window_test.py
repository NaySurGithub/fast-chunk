"""Use the graphical application through its real window, like a person does.

Windows needs the websocket-client package. Linux needs a display with a window manager, xdotool and ImageMagick.
Pass --screenshots to keep a picture of every screen.
"""
import argparse
import base64
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory, gettempdir
import time
from urllib.request import urlopen
from zipfile import ZipFile


ROOT = Path(__file__).resolve().parents[2]
WORLDS = ROOT / "cli/src/test/resources/integration/worlds"
PORT = 9333
HELPERS = """
window.wait = ms => new Promise(resolve => setTimeout(resolve, ms));
window.button = text => [...document.querySelectorAll("button,a,label")].find(element =>
    element.innerText?.trim().toLowerCase().startsWith(text.toLowerCase()) && !element.disabled);
"""


def wait(check, description, timeout=60):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        result = check()
        if result:
            return result
        time.sleep(0.2)
    raise TimeoutError(f"Waited {timeout} s for {description}")


class Browser:
    """Controls the page through the debugging protocol of Chromium."""

    def __init__(self):
        from websocket import create_connection

        def find():
            try:
                pages = json.load(urlopen(f"http://127.0.0.1:{PORT}/json"))
            except OSError:
                return None
            return next((page for page in pages if page["type"] == "page" and page["title"] == "Chunker"), None)
        page = wait(find, "the interface", 180)
        self.socket = create_connection(page["webSocketDebuggerUrl"], timeout=180, suppress_origin=True)
        self.number = 0
        self.events = []
        self.call("Page.enable")
        self.call("Page.addScriptToEvaluateOnNewDocument", source=HELPERS)
        self.run(HELPERS)

    def receive(self):
        return json.loads(self.socket.recv())

    def call(self, method, **parameters):
        self.number += 1
        self.socket.send(json.dumps({"id": self.number, "method": method, "params": parameters}))
        while (message := self.receive()).get("id") != self.number:
            self.events.append(message)
        if "error" in message:
            raise RuntimeError(f"{method}: {message['error']}")
        return message["result"]

    def event(self, method):
        while True:
            for event in self.events:
                if event["method"] == method:
                    self.events.remove(event)
                    return event["params"]
            self.events.append(self.receive())

    def run(self, code):
        result = self.call("Runtime.evaluate", expression=code, awaitPromise=True, returnByValue=True, userGesture=True)
        if "exceptionDetails" in result:
            raise RuntimeError(f"{code}: {result['exceptionDetails']}")
        return result["result"].get("value")

    def press(self, text):
        wait(lambda: self.run(f"!!button({json.dumps(text)})"), f"the button {text}")
        self.run(f"void button({json.dumps(text)}).click()")

    def text(self, text, timeout=60):
        wait(lambda: self.run(f"document.body.innerText.toLowerCase().includes({json.dumps(text.lower())})"), f"the text {text}", timeout)

    def choose(self, button, path):
        self.call("Page.setInterceptFileChooserDialog", enabled=True)
        self.press(button)
        chooser = self.event("Page.fileChooserOpened")
        self.call("DOM.setFileInputFiles", files=[str(path)], backendNodeId=chooser["backendNodeId"])

    def drop(self, path):
        data = {"items": [], "files": [str(path)], "dragOperationsMask": 1}
        width, height = self.run("[innerWidth, innerHeight]")
        for kind in ("dragEnter", "dragOver", "dragOver", "drop"):
            self.call("Input.dispatchDragEvent", type=kind, x=width / 2, y=height / 2, data=data)
            time.sleep(0.5)

    def screenshot(self, path):
        time.sleep(1.5)
        path.write_bytes(base64.b64decode(self.call("Page.captureScreenshot", format="png")["data"]))


def answer_save_dialog(path):
    """Type a file name into the save dialog of Windows and confirm it."""
    import ctypes
    from ctypes import wintypes
    user = ctypes.WinDLL("user32", use_last_error=True)
    callback = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    user.SendMessageW.argtypes = user.PostMessageW.argtypes = (wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM)

    def name(window):
        buffer = ctypes.create_unicode_buffer(256)
        user.GetClassNameW(wintypes.HWND(window), buffer, 256)
        return buffer.value

    def find():
        found = []

        @callback
        def visit(window, _):
            if name(window) == "#32770" and user.IsWindowVisible(wintypes.HWND(window)):
                @callback
                def child(control, _):
                    # The dialog has more fields, such as the search. 1001 is the file name.
                    if name(control) == "Edit" and user.GetDlgCtrlID(wintypes.HWND(control)) == 1001 and user.IsWindowVisible(wintypes.HWND(control)):
                        found.append((window, control))
                    return True
                user.EnumChildWindows(wintypes.HWND(window), child, 0)
            return True
        user.EnumWindows(visit, 0)
        return found
    dialog, edit = wait(find, "the save dialog")[0]
    time.sleep(1)
    buffer = ctypes.create_unicode_buffer(256)
    user.SendMessageW(edit, 0x000D, 256, ctypes.addressof(buffer))  # WM_GETTEXT
    text = ctypes.create_unicode_buffer(str(path))
    user.SendMessageW(edit, 0x00B1, 0, -1)  # EM_SETSEL
    user.SendMessageW(edit, 0x00C2, 1, ctypes.addressof(text))  # EM_REPLACESEL
    time.sleep(1)
    user.PostMessageW(dialog, 0x0111, 1, 0)  # WM_COMMAND with IDOK
    return buffer.value


def test_windows(program, work, pictures):
    environment = {**os.environ, "WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS": f"--remote-debugging-port={PORT}"}

    def launch():
        started = time.monotonic()
        process = subprocess.Popen([program], env=environment)
        page = Browser()
        print(f"The interface was ready after {time.monotonic() - started:.1f} s", flush=True)
        return process, page

    def close():
        page.socket.close()
        subprocess.run(["taskkill", "/PID", str(process.pid)], check=True, stdout=subprocess.DEVNULL)
        assert process.wait(60) == 0
    process, page = launch()
    try:
        close()
        # The first launch prepares the web engine.
        process, page = launch()
        schematic = work / "Build é世.schematic"
        from schematic_test import mcedit_schematic
        import gzip
        schematic.write_bytes(gzip.compress(mcedit_schematic((16, 16, 16), relative=True)))
        world = work / "World é世"
        with ZipFile(WORLDS / "JAVA_1_19_4.zip") as archive:
            archive.extractall(world)

        def picture(name):
            page.screenshot(pictures / f"{name}.png")
        picture("01-select")
        for path in (schematic, world):
            for action in (page.drop, lambda path: page.choose("Choose world folder" if path == world else "Select archive", path)):
                action(path)
                page.text("World Selected")
                page.text(path.name)
                picture("02-chosen")
                page.press("Cancel")
                page.text("Choose world folder")

        for path, output in ((schematic, "Bedrock"), (world, "Bedrock")):
            page.choose("Choose world folder" if path == world else "Select archive", path)
            page.press("Start")
            wait(lambda: page.run("!!document.querySelector('label.gray_box')"), "the output formats", 120)
            picture("03-mode")
            page.run(f"void [...document.querySelectorAll('label.gray_box')].find(label => label.innerText.includes('{output}')).click()")
            picture("04-picked")
            page.run("void document.querySelector('.bottombar .magenta').click()")
            page.text("Block Mapping")
            time.sleep(5)
            picture("05-preview")
            for number, tab in enumerate(("World Settings", "Dimensions", "Block Mapping", "Biome Mapping", "Converter Settings"), 6):
                page.press(tab)
                picture(f"{number:02}-{tab.split()[0].lower()}")
            page.run("void document.querySelector('.bottombar .green').click()")
            page.text("Ready To Save", 300)
            picture("11-save")
            page.press("Save")
            saved = work / f"saved {path.name}.mcworld"
            suggested = answer_save_dialog(saved)
            page.text("Your world has been converted and saved")
            assert saved.is_file(), f"The dialog for {suggested} saved another file"
            with ZipFile(saved) as archive:
                assert "level.dat" in archive.namelist() and archive.testzip() is None
            print(f"Converted {path.name}, saved as {suggested}", flush=True)
            if page.run("!!button('Show Output Log')"):
                page.press("Show Output Log")
                picture("12-log")
                log = work / "output-log.txt"
                page.press("Save Log")
                assert answer_save_dialog(log).startswith("output-log")
                wait(lambda: log.is_file() and log.read_text("utf-8").startswith("The following identifiers"), "the log")
                print("Downloaded the output log", flush=True)
            page.run("void setTimeout(() => button('Restart').click(), 100)")
            time.sleep(3)
            page.text("Choose world folder")
        close()
    finally:
        subprocess.run(["taskkill", "/F", "/T", "/PID", str(process.pid)], capture_output=True)


def test_linux(program, work, pictures):
    started = time.monotonic()
    process = subprocess.Popen([program])

    def tool(*arguments, check=True):
        return subprocess.run(["xdotool", *map(str, arguments)], check=check, capture_output=True, text=True).stdout.split()

    def picture(name):
        time.sleep(2)
        subprocess.run(["import", "-window", "root", pictures / f"{name}.png"], check=True)
    try:
        window = wait(lambda: tool("search", "--onlyvisible", "--name", "^Chunker$", check=False), "the window")[0]
        print(f"The interface was ready after {time.monotonic() - started:.1f} s", flush=True)
        picture("01-select")
        world = work / "World é世"
        with ZipFile(WORLDS / "JAVA_1_19_4.zip") as archive:
            archive.extractall(world)
        width, height = (int(value.split("=")[1]) for value in tool("getwindowgeometry", "--shell", window) if value.startswith(("WIDTH", "HEIGHT")))
        # The two choices are next to each other in the middle of the window.
        tool("mousemove", "--window", window, width // 3, height // 2, "click", 1)
        dialog = wait(lambda: tool("search", "--onlyvisible", "--name", "^Open$", check=False), "the folder dialog")[0]
        picture("02-dialog")
        tool("windowfocus", dialog, check=False)
        tool("type", "--delay", 50, str(world))
        time.sleep(1)
        tool("key", "Return")
        time.sleep(1)
        if tool("search", "--onlyvisible", "--name", "^Open$", check=False):
            tool("key", "Return")
        wait(lambda: not tool("search", "--onlyvisible", "--name", "^Open$", check=False), "the dialog to close")
        picture("03-chosen")
        # Start is the green button below.
        tool("mousemove", "--window", window, width * 83 // 100, 520, "click", 1)
        sessions = Path(gettempdir()) / "fast-chunk-desktop"
        wait(lambda: any(sessions.glob("*")), "the world to load")
        time.sleep(5)
        picture("04-mode")
        tool("key", "--window", window, "alt+F4", check=False)
        assert process.poll() in (None, 0)
    finally:
        process.kill()


def main():
    sys.stdout.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("application", type=lambda path: Path(path).resolve())
    parser.add_argument("--screenshots", type=Path)
    args = parser.parse_args()
    with TemporaryDirectory(prefix="Fast-chunk window ", ignore_cleanup_errors=True) as directory:
        work = Path(directory)
        pictures = args.screenshots or work / "screenshots"
        pictures.mkdir(parents=True, exist_ok=True)
        # The application may replace itself with a newer release.
        program = Path(shutil.copy(args.application, work))
        if sys.platform == "win32":
            test_windows(program, work, pictures)
        else:
            test_linux(program, work, pictures)
    print("The window passed")


if __name__ == "__main__":
    main()
