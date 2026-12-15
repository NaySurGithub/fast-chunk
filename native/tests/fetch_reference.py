"""Download the pinned Chunker release used to generate profiles and verify parity."""
import hashlib
from pathlib import Path
import sys
import urllib.request


URL = "https://github.com/HiveGamesOSS/Chunker/releases/download/1.22.1/chunker-cli-1.22.1.jar"
SHA256 = "298d90e76042787fca2ff67aafe56fbfedac70a9bc1d2b5ba6381c6127feb0cc"


def main(destination):
    with urllib.request.urlopen(URL, timeout=60) as response:
        payload = response.read()
    if hashlib.sha256(payload).hexdigest() != SHA256:
        raise SystemExit("The downloaded Chunker JAR does not match the pinned SHA-256.")
    destination.write_bytes(payload)


if __name__ == "__main__":
    main(Path(sys.argv[1]))
