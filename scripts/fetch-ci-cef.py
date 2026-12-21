#!/usr/bin/env python3
"""Fetch the pinned CEF distribution for a desktop CI architecture."""

import hashlib
import pathlib
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.parse
import urllib.request


TAG = "158.0.6-g498e4ff-chromium-158.0.8127.89"
UPSTREAM = "158.0.6+g23f1736+chromium-158.0.8127.89"
RELEASE = f"https://github.com/ElfariaKensington/cef/releases/download/{TAG}/"
PATCHED = "158.0.0+g498e4ff+chromium-158.0.8127.89"
SDK_HEADERS = "cef_sdk_headers_158.0.0-g498e4ff.tar.gz"
SDK_HEADERS_SHA256 = "e8cd0c789866e62968f1edecabf54dcd2f405576495e19139102e6144cd444e1"
DISTRIBUTIONS = {
    "macosarm64": (RELEASE, TAG, "tar.xz", "sha256", "c40b812299c216810c900bf77224535374f50244f6bbffd5343987057f67d7bb"),
    "windows64": (RELEASE, UPSTREAM, "tar.bz2", "sha256", "1da0b9fe0e915bd41448939f944003d848f8d9e4d15c7d85d7a17cce656b1a9a"),
    "windowsarm64": (RELEASE, PATCHED, "tar.gz", "sha256", "5c8685dbac1af433b7b79fae1cec1fcdd8f449b1776ee342467d20b27627a975"),
    "linux64": (RELEASE, UPSTREAM, "tar.bz2", "sha256", "c0bac72cf0bc15e49940d5e59768c6c83f5a0b883e7ae01b025bf3bb6963db07"),
    "linuxarm64": (RELEASE, PATCHED, "tar.gz", "sha256", "76c415952ee2e285ce80a610135fb5a84515d584c134b4cd4eb45d8ce00deb92"),
}


def download(base: str, filename: str, archive: pathlib.Path, algorithm: str, expected: str) -> None:
    url = base + urllib.parse.quote(filename, safe="")
    for attempt in range(4):
        try:
            print(f"Downloading {filename} (attempt {attempt + 1})", flush=True)
            digest = hashlib.new(algorithm)
            with urllib.request.urlopen(url, timeout=90) as response, archive.open("wb") as output:
                while chunk := response.read(1024 * 1024):
                    output.write(chunk)
                    digest.update(chunk)
            if digest.hexdigest() != expected:
                raise ValueError("CEF archive checksum did not match")
            break
        except (OSError, ValueError) as error:
            if attempt == 3:
                raise
            print(f"Download failed: {error}; retrying", flush=True)
            time.sleep(2 ** attempt)


def main() -> None:
    platform = sys.argv[1]
    base, version, extension, algorithm, expected = DISTRIBUTIONS[platform]
    filename = f"cef_binary_{version}_{platform}_minimal.{extension}"
    destination = pathlib.Path("build/ci-cef").resolve()
    stamp = destination / ".safarium-ci-cef"
    marker = f"{filename}\n{algorithm}:{expected}\n"
    if version == PATCHED:
        marker += f"{SDK_HEADERS}\nsha256:{SDK_HEADERS_SHA256}\n"
    if stamp.is_file() and stamp.read_text() == marker and (destination / "include/cef_app.h").is_file():
        print(f"Using cached {platform} CEF")
        return
    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=destination.parent) as temporary:
        temp = pathlib.Path(temporary)
        archive = temp / filename
        download(base, filename, archive, algorithm, expected)
        extracted = temp / "extracted"
        extracted.mkdir()
        print(f"Extracting {filename}", flush=True)
        if platform == "windows64":
            # Stream the bzip2 archive instead of Windows tar's slow extraction.
            with tarfile.open(archive, mode="r|bz2") as tar:
                tar.extractall(extracted, filter="data")
        else:
            subprocess.run(["tar", "-xf", str(archive), "-C", str(extracted)], check=True)
        roots = [path for path in extracted.iterdir() if (path / "include/cef_app.h").is_file()]
        if len(roots) != 1:
            raise RuntimeError("CEF archive does not contain a single SDK root")
        if version == PATCHED:
            headers = temp / SDK_HEADERS
            download(RELEASE, SDK_HEADERS, headers, "sha256", SDK_HEADERS_SHA256)
            subprocess.run(["tar", "-xf", str(headers), "-C", str(roots[0])], check=True)
        if destination.exists():
            shutil.rmtree(destination)
        roots[0].rename(destination)
        stamp.write_text(marker)
    print(f"Verified and extracted {platform} CEF")


if __name__ == "__main__":
    main()
