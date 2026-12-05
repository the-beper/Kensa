# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
"""build/release/bump_rust.py moves the Rust release of the toolchain file, the build image and the Flatpak manifest together, and only to a state that the gate of verify_runtime_pins.py accepts."""
from __future__ import annotations

import hashlib
import importlib.util
from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("bump_rust", ROOT / "build/release/bump_rust.py")
bump_rust = importlib.util.module_from_spec(spec)
spec.loader.exec_module(bump_rust)
VERIFIER = bump_rust.load_verifier()

TOOLCHAIN = (ROOT / "rust-toolchain.toml").read_text(encoding="utf-8")
CONTAINERFILE = (ROOT / "build/Containerfile").read_text(encoding="utf-8")
MANIFEST = (ROOT / "build/flatpak/io.github.the_beper.kensa.yml").read_text(encoding="utf-8")


def channel(version: str, date: str = "2030-01-02", skip: tuple[str, str] | None = None) -> str:
    """A channel manifest with the components the helper build uses, each with a hash made from its name."""
    lines = ["manifest-version = \"2\"", f'date = "{date}"', "", "[pkg.rustc]", f'version = "{version} (abcdef012 {date})"']
    packages = {}
    for arch in VERIFIER.ARCHES:
        for package, libc, _dest in VERIFIER.COMPONENTS:
            packages.setdefault(package, []).append(f"{arch}-unknown-linux-{libc}")
    for package, targets in packages.items():
        for target in targets:
            if skip == (package, target):
                continue
            url = f"https://static.rust-lang.org/dist/{date}/{package}-{version}-{target}.tar.xz"
            digest = hashlib.sha256(f"{package} {target} {version}".encode()).hexdigest()
            lines += ["", f"[pkg.{package}.target.{target}]", "available = true", f'xz_url = "{url}"', f'xz_hash = "{digest}"']
    return "\n".join(lines) + "\n"


class BumpRust(unittest.TestCase):
    def test_a_new_release_moves_the_three_files_together(self) -> None:
        toolchain, containerfile, manifest = bump_rust.rewrite("1.200.3", channel("1.200.3"), TOOLCHAIN, CONTAINERFILE, MANIFEST, VERIFIER)
        self.assertIn('channel = "1.200.3"', toolchain)
        self.assertIn("ARG RUST_TOOLCHAIN=1.200.3\n", containerfile)
        urls = re.findall(r"url: (https://static\.rust-lang\.org/\S+)", manifest)
        self.assertEqual(len(urls), 8)
        self.assertTrue(all("/2030-01-02/" in url and "-1.200.3-" in url for url in urls))
        # What it writes passes the gate
        VERIFIER.check_archives(manifest, VERIFIER.check_toolchain(toolchain))

    def test_the_rest_of_the_files_is_kept(self) -> None:
        toolchain, containerfile, manifest = bump_rust.rewrite("1.200.3", channel("1.200.3"), TOOLCHAIN, CONTAINERFILE, MANIFEST, VERIFIER)
        for old, new in ((TOOLCHAIN, toolchain), (CONTAINERFILE, containerfile), (MANIFEST, manifest)):
            self.assertEqual(len(old.splitlines()), len(new.splitlines()))
        self.assertEqual(re.sub(r"(url|sha256): \S+", "", MANIFEST), re.sub(r"(url|sha256): \S+", "", manifest))

    def test_the_channel_of_another_release_is_refused(self) -> None:
        with self.assertRaisesRegex(bump_rust.BumpError, "not the one of rustc 1.200.3"):
            bump_rust.rewrite("1.200.3", channel("1.200.4"), TOOLCHAIN, CONTAINERFILE, MANIFEST, VERIFIER)

    def test_a_missing_component_is_refused(self) -> None:
        with self.assertRaisesRegex(bump_rust.BumpError, "no rust-std archive for aarch64-unknown-linux-musl"):
            bump_rust.rewrite("1.200.3", channel("1.200.3", skip=("rust-std", "aarch64-unknown-linux-musl")), TOOLCHAIN, CONTAINERFILE, MANIFEST, VERIFIER)

    def test_a_version_that_is_not_x_y_z_is_refused(self) -> None:
        for version in ("stable", "1.200", "1.200.3-beta.1"):
            with self.subTest(version=version), self.assertRaises(bump_rust.BumpError):
                bump_rust.rewrite(version, channel(version), TOOLCHAIN, CONTAINERFILE, MANIFEST, VERIFIER)

    def test_an_unknown_component_in_the_manifest_is_a_bump_error(self) -> None:
        with self.assertRaisesRegex(bump_rust.BumpError, "no component for"):
            bump_rust.rewrite_manifest(MANIFEST.replace("dest: rust/cargo\n", "dest: rust/other\n", 1), bump_rust.read_channel(channel("1.200.3"), "1.200.3", VERIFIER), VERIFIER)

    def test_a_manifest_the_gate_would_not_recognise_is_refused(self) -> None:
        with self.assertRaisesRegex(bump_rust.BumpError, "one archive source per arch and component"):
            bump_rust.rewrite("1.200.3", channel("1.200.3"), TOOLCHAIN, CONTAINERFILE, MANIFEST.replace("        dest: rust/cargo\n", "", 1), VERIFIER)

    def test_the_gate_fails_a_toolchain_bumped_alone(self) -> None:
        toolchain = TOOLCHAIN.replace('channel = "', 'channel = "9.', 1)
        with self.assertRaisesRegex(VERIFIER.PinError, "rust-toolchain.toml names"):
            VERIFIER.check_archives(MANIFEST, VERIFIER.check_toolchain(toolchain))


if __name__ == "__main__":
    unittest.main()
