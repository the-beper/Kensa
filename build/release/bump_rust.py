#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
"""Move the Rust release of the repository in one step: rust-toolchain.toml, the RUST_TOOLCHAIN of build/Containerfile and the archives of the Flatpak manifest, each with the SHA-256 from the channel manifest that static.rust-lang.org publishes for the release.

Run it as build/build-env.sh python3 build/release/bump_rust.py 1.100.1 and commit the three files. A change of the Containerfile is an image change (CONTRIBUTING.md, How to work here). --channel-file reads the channel manifest from a file instead of the network. Nothing is written unless the result passes the gate of build/release/verify_runtime_pins.py.
"""

from __future__ import annotations

import argparse
import importlib.util
from pathlib import Path
import re
import sys
import tomllib
import urllib.request


ROOT = Path(__file__).resolve().parents[2]
CHANNEL_URL = "https://static.rust-lang.org/dist/channel-rust-{version}.toml"
TOOLCHAIN = ROOT / "rust-toolchain.toml"
CONTAINERFILE = ROOT / "build/Containerfile"
MANIFEST = ROOT / "build/flatpak/io.github.the_beper.kensa.yml"
CHANNEL_LINE = re.compile(r'^channel = "[^"]*"$', re.MULTILINE)
CONTAINER_LINE = re.compile(r"^ARG RUST_TOOLCHAIN=\S+$", re.MULTILINE)


class BumpError(ValueError):
    """The release cannot be written into the repository."""


def load_verifier():
    """The gate module, loaded by path because the script runs isolated (python3 -I)."""
    spec = importlib.util.spec_from_file_location("verify_runtime_pins", ROOT / "build/release/verify_runtime_pins.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def read_channel(text: str, version: str, verifier) -> dict[tuple[str, str], tuple[str, str]]:
    """The URL and SHA-256 of each component the manifest uses, by (arch, folder), from the channel manifest of the release."""
    try:
        channel = tomllib.loads(text)
        packages = channel["pkg"]
    except (tomllib.TOMLDecodeError, KeyError) as error:
        raise BumpError(f"not a channel manifest: {error}") from error
    if not packages.get("rustc", {}).get("version", "").startswith(f"{version} "):
        raise BumpError(f"the channel manifest is not the one of rustc {version}")
    found = {}
    for arch in verifier.ARCHES:
        for package, libc, dest in verifier.COMPONENTS:
            target = f"{arch}-unknown-linux-{libc}"
            entry = packages.get(package, {}).get("target", {}).get(target, {})
            if not entry.get("available") or "xz_url" not in entry or "xz_hash" not in entry:
                raise BumpError(f"no {package} archive for {target} in the channel manifest")
            found[(arch, dest)] = (entry["xz_url"], entry["xz_hash"])
    return found


def rewrite_manifest(manifest: str, archives: dict[tuple[str, str], tuple[str, str]], verifier) -> str:
    """Each archive source of the manifest with its new URL and SHA-256."""

    def replace(match: re.Match[str]) -> str:
        if (match["arch"], match["dest"]) not in archives:
            raise BumpError(f"the manifest has an archive source the release has no component for: {match['arch']} {match['dest']}")
        url, sha256 = archives[(match["arch"], match["dest"])]
        text = match.group(0)
        return text.replace(match["url"], url, 1).replace(match["sha256"], sha256, 1)

    if len(list(verifier.ARCHIVE.finditer(manifest))) != len(archives):
        raise BumpError("the manifest does not have one archive source per arch and component")
    return verifier.ARCHIVE.sub(replace, manifest)


def rewrite(version: str, channel: str, toolchain: str, containerfile: str, manifest: str, verifier) -> tuple[str, str, str]:
    """The three files for the release, checked by the gate before they are returned."""
    if not verifier.RUSTC.fullmatch(version):
        raise BumpError(f"{version!r} is not a version X.Y.Z")
    archives = read_channel(channel, version, verifier)
    if len(CHANNEL_LINE.findall(toolchain)) != 1 or len(CONTAINER_LINE.findall(containerfile)) != 1:
        raise BumpError("rust-toolchain.toml and build/Containerfile need exactly one channel and one RUST_TOOLCHAIN line")
    toolchain = CHANNEL_LINE.sub(f'channel = "{version}"', toolchain)
    containerfile = CONTAINER_LINE.sub(f"ARG RUST_TOOLCHAIN={version}", containerfile)
    manifest = rewrite_manifest(manifest, archives, verifier)
    try:
        verifier.check_archives(manifest, verifier.check_toolchain(toolchain))
    except verifier.PinError as error:
        raise BumpError(f"the result fails the gate: {error}") from error
    return toolchain, containerfile, manifest


def main() -> int:
    parser = argparse.ArgumentParser(description="Move the Rust release of the repository.")
    parser.add_argument("version", help="the release, X.Y.Z")
    parser.add_argument("--channel-file", type=Path, help="the channel manifest of the release, instead of the network")
    args = parser.parse_args()
    try:
        if args.channel_file:
            channel = args.channel_file.read_text(encoding="utf-8")
        else:
            if not re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+", args.version):
                raise BumpError(f"{args.version!r} is not a version X.Y.Z")
            with urllib.request.urlopen(CHANNEL_URL.format(version=args.version), timeout=30) as response:
                channel = response.read().decode("utf-8")
        files = rewrite(
            args.version,
            channel,
            TOOLCHAIN.read_text(encoding="utf-8"),
            CONTAINERFILE.read_text(encoding="utf-8"),
            MANIFEST.read_text(encoding="utf-8"),
            load_verifier(),
        )
    except (OSError, UnicodeError, BumpError) as error:
        print(f"bump_rust: {error}", file=sys.stderr)
        return 1
    for path, text in zip((TOOLCHAIN, CONTAINERFILE, MANIFEST), files):
        path.write_text(text, encoding="utf-8")
    print(f"Rust {args.version}: rust-toolchain.toml, build/Containerfile and the archives of the Flatpak manifest rewritten; run build/check.sh gates")
    return 0


if __name__ == "__main__":
    sys.exit(main())
