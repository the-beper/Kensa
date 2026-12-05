#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
"""Fail closed when the Flatpak pins drift from the manifest, from rust-toolchain.toml or from the scripts that read them.

This is an offline consistency gate, not an online check that the pinned OSTree commits, the rust-std archives or the image digest still exist: the build checks that by installing, downloading and pulling them.
"""

from __future__ import annotations

from pathlib import Path
import re
import sys
import tomllib


ROOT = Path(__file__).resolve().parents[2]
PIN_FILE = ROOT / "build/flatpak/runtime-pins.conf"
MANIFEST = ROOT / "build/flatpak/io.github.the_beper.kensa.yml"
TOOLCHAIN = ROOT / "rust-toolchain.toml"
BUILD = ROOT / "build/flatpak/build-flatpak.sh"
SMOKE = ROOT / "build/flatpak/test-flatpak.sh"
# The arches the Flatpak is built for: the OSTree commits of a ref differ per arch, so each has its own
ARCHES = ("x86_64", "aarch64")
COMMIT_KEYS = tuple(f"{name}_{arch}" for arch in ARCHES for name in ("sdk_commit", "platform_commit", "rust_commit"))
ARCHIVE_KEYS = tuple(f"rust_std_sha256_{arch}" for arch in ARCHES)
REQUIRED_KEYS = frozenset({"sdk", "platform", "rust", "rustc_version", *COMMIT_KEYS, *ARCHIVE_KEYS})
# The digest of the kensa-flatpak image index, which exists only after the first Images run on main
IMAGE_KEY = "flatpak_image_sha256"
PIN_KEYS = REQUIRED_KEYS | {IMAGE_KEY}
# A script assigning one of these copies a pin; the unsuffixed names are those of a single-arch file
ASSIGNED = re.compile(r"^\s*(?:export\s+)?(?:" + "|".join(sorted(PIN_KEYS | {"sdk_commit", "platform_commit", "rust_commit"})) + r")=", re.MULTILINE)
PIN_LINE = re.compile(r"([a-z0-9_]+)=([A-Za-z0-9./-]+)\Z")
SHA256 = re.compile(r"[a-f0-9]{64}\Z")
VERSION = re.compile(r"[1-9][0-9]*(?:\.[0-9]+)+\Z")
RUSTC = re.compile(r"[0-9]+\.[0-9]+\.[0-9]+\Z")
RUST_EXTENSION = re.compile(r"(org\.freedesktop\.Sdk\.Extension\.rust-stable)//([0-9]+\.[0-9]+)\Z")
# One musl rust-std source of the manifest, its keys in this order: a source written another way is not recognised, and the count check below then fails
ARCHIVE = re.compile(
    r"^(?P<indent> +)- type: archive\n"
    r"(?P=indent)  url: (?P<url>\S+)\n"
    r"(?P=indent)  sha256: (?P<sha256>\S+)\n"
    r"(?P=indent)  dest: rust-std\n"
    r"(?P=indent)  only-arches: \[(?P<arch>[a-z0-9_]+)\]\n",
    re.MULTILINE,
)
ARCHIVE_HOST = "https://static.rust-lang.org/"


class PinError(ValueError):
    """Invalid, inconsistent or unconsumed pins."""


def read_pins(contents: str) -> dict[str, str]:
    """Read only the permitted plain shell assignments, each key once; no shell execution."""
    values: dict[str, str] = {}
    for line_number, line in enumerate(contents.splitlines(), 1):
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        match = PIN_LINE.fullmatch(line)
        if not match:
            raise PinError(f"invalid runtime-pins.conf assignment at line {line_number}")
        key, value = match.groups()
        if key not in PIN_KEYS:
            raise PinError(f"unknown runtime-pins.conf key: {key}")
        if key in values:
            raise PinError(f"duplicate runtime-pins.conf key: {key}")
        values[key] = value
    missing = REQUIRED_KEYS - values.keys()
    if missing:
        raise PinError(f"runtime-pins.conf is missing keys: {', '.join(sorted(missing))}")
    checked = [(key, "OSTree commit") for key in COMMIT_KEYS] + [(key, "archive checksum") for key in ARCHIVE_KEYS]
    if IMAGE_KEY in values:
        checked.append((IMAGE_KEY, "image digest"))
    for key, what in checked:
        if not SHA256.fullmatch(values[key]) or values[key] == "0" * 64:
            raise PinError(f"{key} must be a nonzero lowercase SHA-256 {what}")
    if not RUSTC.fullmatch(values["rustc_version"]):
        raise PinError("rustc_version must be a version X.Y.Z")
    if not RUST_EXTENSION.fullmatch(values["rust"]):
        raise PinError(f"rust pin {values['rust']!r} is not the rust-stable extension of a freedesktop SDK branch")
    return values


def read_top_level(manifest: str, key: str) -> str:
    """Require exactly one unambiguous top-level scalar in this YAML manifest."""
    matches = re.findall(rf"^{re.escape(key)}:[ \t]*([^\n#]+?)[ \t]*(?:#.*)?$", manifest, re.MULTILINE)
    if len(matches) != 1:
        raise PinError(f"Flatpak manifest requires exactly one top-level {key}")
    value = matches[0].strip()
    if len(value) >= 2 and value[0] == value[-1] and value[0] in "\"'":
        value = value[1:-1]
    return value


def read_extensions(manifest: str) -> list[str]:
    """The block list under the one top-level sdk-extensions key."""
    blocks = re.findall(r"^sdk-extensions:[ \t]*\n((?:  - .*\n)+)", manifest, re.MULTILINE)
    if len(blocks) != 1 or len(re.findall(r"^sdk-extensions:", manifest, re.MULTILINE)) != 1:
        raise PinError("Flatpak manifest requires exactly one top-level sdk-extensions block list")
    return [line[4:].strip() for line in blocks[0].splitlines()]


def check_archives(manifest: str, values: dict[str, str]) -> None:
    """Each arch builds the helper with the musl rust-std of the extension's rustc, the archive the pins name."""
    sources = list(ARCHIVE.finditer(manifest))
    found = {match["arch"]: match for match in sources}
    if manifest.count(ARCHIVE_HOST) != len(ARCHES) or len(sources) != len(ARCHES) or set(found) != set(ARCHES):
        raise PinError(f"Flatpak manifest requires one rust-std archive source per arch ({', '.join(ARCHES)}) from {ARCHIVE_HOST}")
    url = re.compile(rf"https://static\.rust-lang\.org/dist/[0-9]{{4}}-[0-9]{{2}}-[0-9]{{2}}/rust-std-(?P<version>[0-9.]+)-(?P<arch>[a-z0-9_]+)-unknown-linux-musl\.tar\.xz\Z")
    for arch in ARCHES:
        source = found[arch]
        match = url.fullmatch(source["url"])
        if match is None or match["arch"] != arch:
            raise PinError(f"the {arch} rust-std archive is not the musl one of its arch: {source['url']}")
        if match["version"] != values["rustc_version"]:
            raise PinError(f"the {arch} rust-std archive is of rustc {match['version']}, the pins name {values['rustc_version']}")
        if source["sha256"] != values[f"rust_std_sha256_{arch}"]:
            raise PinError(f"the {arch} rust-std archive checksum does not match rust_std_sha256_{arch}")


def check_toolchain(toolchain: str, values: dict[str, str]) -> None:
    """Development and CI use the rustc of the Flatpak build."""
    try:
        channel = tomllib.loads(toolchain)["toolchain"]["channel"]
    except (tomllib.TOMLDecodeError, KeyError, TypeError) as error:
        raise PinError(f"rust-toolchain.toml has no toolchain channel: {error}") from error
    if channel != values["rustc_version"]:
        raise PinError(f"rust-toolchain.toml names rustc {channel!r}, the pins name {values['rustc_version']}")


def check(pins: str, manifest: str, toolchain: str, build_script: str, smoke_script: str) -> dict[str, str]:
    """Validate the shared pins and confirm both scripts consume the same file."""
    values = read_pins(pins)
    runtime = read_top_level(manifest, "runtime")
    sdk = read_top_level(manifest, "sdk")
    version = read_top_level(manifest, "runtime-version")
    if runtime != "org.kde.Platform" or sdk != "org.kde.Sdk":
        raise PinError("Flatpak manifest must use the KDE Platform and SDK")
    if not VERSION.fullmatch(version):
        raise PinError("invalid Flatpak runtime-version")
    for key, name in (("sdk", sdk), ("platform", runtime)):
        expected = f"{name}//{version}"
        if values[key] != expected:
            raise PinError(f"{key} pin {values[key]!r} does not match manifest {expected!r}")
    extension = RUST_EXTENSION.fullmatch(values["rust"])[1]
    if read_extensions(manifest) != [extension]:
        raise PinError(f"Flatpak manifest must name the one SDK extension {extension} of the rust pin")
    check_archives(manifest, values)
    check_toolchain(toolchain, values)
    source = '. "$(dirname "$0")/runtime-pins.conf"'
    for script, label in ((build_script, "build-flatpak.sh"), (smoke_script, "test-flatpak.sh")):
        if script.count(source) != 1:
            raise PinError(f"{label} must source the shared runtime-pins.conf exactly once")
        if ASSIGNED.search(script):
            raise PinError(f"{label} contains duplicate hard-coded runtime pins")
    mount = '-v "$root/build/flatpak/runtime-pins.conf:/runtime-pins.conf:ro"'
    if smoke_script.count(mount) != 1:
        raise PinError("test-flatpak.sh must mount runtime-pins.conf read-only into the smoke container")
    return values


def main() -> int:
    try:
        pins = check(
            PIN_FILE.read_text(encoding="utf-8"),
            MANIFEST.read_text(encoding="utf-8"),
            TOOLCHAIN.read_text(encoding="utf-8"),
            BUILD.read_text(encoding="utf-8"),
            SMOKE.read_text(encoding="utf-8"),
        )
    except (OSError, UnicodeError, PinError) as error:
        print(f"runtime-pin-verify: {error}", file=sys.stderr)
        return 1
    image = "the kensa-flatpak image digest" if IMAGE_KEY in pins else "no kensa-flatpak image digest yet"
    print(f"Flatpak pins verified: {pins['sdk']}, {pins['platform']} and {pins['rust']} with rustc {pins['rustc_version']}; {image}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
