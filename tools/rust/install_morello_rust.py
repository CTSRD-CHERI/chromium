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


RELEASE = "rust-morello-1.72.1-rc2"
ARCHIVE = (
    "morello-rust-toolchain-"
    "49721b0a9d796b2b4553318d29e07358fa1853f6-"
    "linux-x86_64-aarch64-freebsd-purecap.tar.xz"
)
RELEASE_SHA256 = "a76bf07e0c375e370eab3dbdf561ab63c1a3b1467f1375fe1f897c3da4ca43f9"
TGOT_ARCHIVE = (
    "morello-rust-toolchain-"
    "d16cc446cb6d31b76b30eb7712bb00ef88c519c1-"
    "linux-x86_64-aarch64-freebsd-purecap.tar.xz"
)
TGOT_SHA256 = "8d07e5d06a2756eac06e49b2720f97962f06737ab1872785f017ed4a181bc4b5"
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


def write_version(toolchain, archive_sha256):
    rustc = toolchain / "bin" / "rustc"
    version = subprocess.check_output([rustc, "-V"], text=True).strip()
    if not version.startswith("rustc 1.72.1-dev"):
        raise ValueError(f"Unexpected Morello Rust version: {version}")

    # GN uses VERSION as a build dependency. Use the archive hash because
    # different Morello builds can report the same rustc version.
    version_file = toolchain / "VERSION"
    contents = f"{version} (morello-{archive_sha256})\n"
    if not version_file.is_file() or version_file.read_text() != contents:
        version_file.write_text(contents, encoding="utf-8")
    return version


def install(archive_override):
    src_dir = Path(__file__).resolve().parents[2]
    destination = src_dir / "third_party" / TOOLCHAIN_DIR
    stamp = destination / ".release-sha256"
    trusted_hashes = {RELEASE_SHA256, TGOT_SHA256}
    if archive_override is None and stamp.exists():
        installed_hash = stamp.read_text().strip()
        if installed_hash in trusted_hashes and (destination / "bin" / "rustc").is_file():
            write_version(destination, installed_hash)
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
        if actual_sha256 not in (trusted_hashes if archive_override else {RELEASE_SHA256}):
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
        version = write_version(extracted, actual_sha256)

        (extracted / ".release-sha256").write_text(actual_sha256 + "\n")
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
    parser.add_argument("--archive", type=Path, help=f"Use a local archive, including the TGOT build {TGOT_ARCHIVE}")
    install(parser.parse_args().archive)
