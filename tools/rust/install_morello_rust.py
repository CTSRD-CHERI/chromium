#!/usr/bin/env python3
"""Install the pinned Morello Rust release used by CheriBSD purecap builds."""

import argparse
import hashlib
from pathlib import Path
import shutil
import subprocess
import tarfile
import tempfile
import urllib.request


RELEASE = "rust-morello-1.72.1-rc1"
ARCHIVE = (
    "morello-rust-toolchain-420124612b1b-"
    "linux-x86_64-aarch64-freebsd-purecap.tar.xz"
)
SHA256 = "428e0f60848e833815bcf95f2cbc03128407d394e5deb26c0ebc368578a69e6d"
URL = f"https://github.com/CTSRD-CHERI/morello-rust/releases/download/{RELEASE}/{ARCHIVE}"
ARCHIVE_ROOT = "morello-rust-toolchain"
TOOLCHAIN_DIR = "rust-toolchain"
TARGET = "aarch64-unknown-freebsd-purecap"


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def install(archive_override):
    src_dir = Path(__file__).resolve().parents[2]
    destination = src_dir / "third_party" / TOOLCHAIN_DIR
    stamp = destination / ".release-sha256"
    if stamp.exists() and stamp.read_text().strip() == SHA256:
        if (destination / "bin" / "rustc").is_file():
            print(f"Morello Rust is already installed at {destination}")
            return

    with tempfile.TemporaryDirectory(prefix=".morello-rust-", dir=destination.parent) as temp:
        temp_dir = Path(temp)
        archive = temp_dir / ARCHIVE
        if archive_override:
            shutil.copyfile(archive_override, archive)
        else:
            print(f"Downloading {URL}")
            request = urllib.request.Request(URL, headers={"User-Agent": "chromium-morello-rust"})
            with urllib.request.urlopen(request, timeout=60) as response, archive.open("wb") as output:
                shutil.copyfileobj(response, output)

        actual_sha256 = sha256(archive)
        if actual_sha256 != SHA256:
            raise ValueError(f"Morello Rust SHA-256 mismatch: {actual_sha256}")

        with tarfile.open(archive, "r:xz") as release:
            if any(
                member.name != ARCHIVE_ROOT
                and not member.name.startswith(ARCHIVE_ROOT + "/")
                for member in release.getmembers()
            ):
                raise ValueError("Morello Rust archive has an unexpected top-level path")
            release.extractall(temp_dir, filter="data")

        extracted = temp_dir / ARCHIVE_ROOT
        rustc = extracted / "bin" / "rustc"
        target_lib = extracted / "lib" / "rustlib" / TARGET / "lib"
        if not rustc.is_file() or not list(target_lib.glob("libcore-*.rlib")):
            raise ValueError("Morello Rust archive lacks rustc or purecap core library")
        version = subprocess.check_output([rustc, "-V"], text=True).strip()
        if not version.startswith("rustc 1.72.1-dev"):
            raise ValueError(f"Unexpected Morello Rust version: {version}")

        (extracted / ".release-sha256").write_text(SHA256 + "\n")
        previous = temp_dir / "previous-install"
        if destination.exists():
            destination.replace(previous)
        try:
            extracted.replace(destination)
        except Exception:
            if previous.exists():
                previous.replace(destination)
            raise
        print(f"Installed {version} at {destination}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archive", type=Path, help="Use a local archive instead of downloading")
    install(parser.parse_args().archive)
