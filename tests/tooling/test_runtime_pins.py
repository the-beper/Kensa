# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
"""Offline regression tests for the Flatpak pins: the runtime, the SDK and the Rust extension per arch, the rustc of the extension with its musl rust-std archives, and the image digest."""

from __future__ import annotations

from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest


SOURCE = Path(__file__).resolve().parents[2]
FILES = (
    "build/flatpak/runtime-pins.conf",
    "build/flatpak/build-flatpak.sh",
    "build/flatpak/test-flatpak.sh",
    "build/flatpak/io.github.the_beper.kensa.yml",
    "build/release/verify_runtime_pins.py",
    "rust-toolchain.toml",
)
PIN_FILE, BUILD, SMOKE, MANIFEST, VERIFIER, TOOLCHAIN = FILES
ARCHES = ("x86_64", "aarch64")
REFS = ("sdk", "platform", "rust")
COMMIT_KEYS = tuple(f"{name}_commit_{arch}" for arch in ARCHES for name in REFS)
ARCHIVE_KEYS = tuple(f"rust_std_sha256_{arch}" for arch in ARCHES)
IMAGE = "flatpak_image_sha256"
# The lines of build-flatpak.sh and test-flatpak.sh that pick the commits of the host's arch, from the first to the last
SELECTION = re.compile(r"^arch=\$\(flatpak --default-arch\)\n.*?has no runtime commits for \$arch.*?\n", re.MULTILINE | re.DOTALL)


def selection_of(script: str) -> str:
    found = SELECTION.findall(script)
    if len(found) != 1:
        raise AssertionError(f"{len(found)} pin selections in the script")
    return found[0]


class RuntimePinsTest(unittest.TestCase):
    def setUp(self) -> None:
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name) / "test checkout"
        for file in FILES:
            output = self.root / file
            output.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(SOURCE / file, output)

    def run_verify(self) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, "-I", str(self.root / VERIFIER)],
            cwd=self.root.parent, capture_output=True, text=True, timeout=10, check=False,
        )

    def read(self, file: str) -> str:
        return (self.root / file).read_text(encoding="utf-8")

    def write(self, file: str, text: str) -> None:
        (self.root / file).write_text(text, encoding="utf-8")

    def change(self, file: str, old: str, new: str) -> None:
        text = self.read(file)
        self.assertIn(old, text)
        self.write(file, text.replace(old, new))

    def line_of(self, key: str) -> str:
        return next(line for line in self.read(PIN_FILE).splitlines(keepends=True) if line.startswith(f"{key}="))

    def assert_fails(self, message: str) -> None:
        result = self.run_verify()
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn(message, result.stderr)

    def assert_passes(self) -> None:
        result = self.run_verify()
        self.assertEqual(result.returncode, 0, result.stderr)

    def without_image(self) -> str:
        return "".join(line for line in self.read(PIN_FILE).splitlines(keepends=True) if not line.startswith(f"{IMAGE}="))

    def test_shared_pins_validate_from_another_directory(self) -> None:
        result = self.run_verify()
        self.assertEqual(result.returncode, 0, result.stderr)
        for ref in ("org.kde.Sdk//6.11", "org.kde.Platform//6.11", "org.freedesktop.Sdk.Extension.rust-stable//25.08"):
            self.assertIn(ref, result.stdout)

    def test_shell_loads_the_shared_immutable_pins(self) -> None:
        script = '. "$1"; printf "%s\\n"' + "".join(f' "${key}"' for key in (*REFS, *COMMIT_KEYS))
        result = subprocess.run(
            ["sh", "-eu", "-c", script, "sh", str(self.root / PIN_FILE)],
            capture_output=True, text=True, timeout=10, check=False,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        values = result.stdout.splitlines()
        self.assertEqual(values[:3], ["org.kde.Sdk//6.11", "org.kde.Platform//6.11", "org.freedesktop.Sdk.Extension.rust-stable//25.08"])
        commits = values[3:]
        self.assertEqual(len(commits), len(COMMIT_KEYS))
        for commit in commits:
            self.assertRegex(commit, r"^[0-9a-f]{64}$")
        # OSTree commits are per ref and arch: a pin copied to another one is a mistake
        self.assertEqual(len(set(commits)), len(commits))

    def test_every_arch_has_its_three_commits_and_its_archive_checksum(self) -> None:
        original = self.read(PIN_FILE)
        for key in (*COMMIT_KEYS, *ARCHIVE_KEYS, "rustc_version", *REFS):
            with self.subTest(key=key):
                self.write(PIN_FILE, original.replace(self.line_of(key), ""))
                self.assert_fails(f"missing keys: {key}")
                self.write(PIN_FILE, original)

    def test_the_single_arch_keys_and_unknown_arches_are_rejected(self) -> None:
        original = self.read(PIN_FILE)
        for key in ("sdk_commit", "rust_commit", "sdk_commit_riscv64", "rust_commit_i386", "rust_std_sha256_riscv64", "flatpak_image_sha256_aarch64"):
            with self.subTest(key=key):
                self.write(PIN_FILE, original + f"{key}=" + "c" * 64 + "\n")
                self.assert_fails(f"unknown runtime-pins.conf key: {key}")

    def test_invalid_sha256s_fail_closed(self) -> None:
        original = self.without_image() + f"{IMAGE}=" + "e" * 64 + "\n"
        for key in (*COMMIT_KEYS, *ARCHIVE_KEYS, IMAGE):
            old = next(line for line in original.splitlines() if line.startswith(f"{key}="))
            for bad in ("fedora45", "a" * 63, "a" * 65, "A" * 64, "0" * 64, "z" * 64):
                with self.subTest(key=key, bad=bad):
                    self.write(PIN_FILE, original.replace(old, f"{key}=" + bad))
                    self.assert_fails(f"{key} must be a nonzero lowercase SHA-256")

    def test_the_image_digest_is_optional_until_the_first_images_run(self) -> None:
        self.write(PIN_FILE, self.without_image())
        self.assert_passes()
        self.assertIn("no kensa-flatpak image digest yet", self.run_verify().stdout)
        self.write(PIN_FILE, self.without_image() + f"{IMAGE}=" + "b" * 64 + "\n")
        self.assert_passes()
        self.assertIn("the kensa-flatpak image digest", self.run_verify().stdout)

    def test_the_image_digest_is_a_bare_hex_pin_given_once(self) -> None:
        original = self.without_image()
        digest = "b" * 64
        for bad in ("sha256:" + digest, "ghcr.io/the-beper/kensa-flatpak@sha256:" + digest, f'"{digest}"'):
            with self.subTest(bad=bad):
                self.write(PIN_FILE, original + f"{IMAGE}={bad}\n")
                self.assert_fails("invalid runtime-pins.conf assignment")
        self.write(PIN_FILE, original + f"{IMAGE}={digest}\n{IMAGE}={'c' * 64}\n")
        self.assert_fails(f"duplicate runtime-pins.conf key: {IMAGE}")

    def test_duplicate_unknown_and_unsafe_shell_assignments_are_rejected(self) -> None:
        original = self.read(PIN_FILE)
        for extra, message in (
            ("sdk=org.kde.Sdk//6.11\n", "duplicate"),
            ("other=anything\n", "unknown"),
            ("sdk=$(rm -rf anything)\n", "invalid"),
            ("export sdk=org.kde.Sdk//6.11\n", "invalid"),
            ("# extra harmless comment\n; echo dangerous\n", "invalid"),
        ):
            with self.subTest(extra=extra):
                self.write(PIN_FILE, original + extra)
                self.assert_fails(message)

    def test_sdk_and_platform_refs_must_match_manifest(self) -> None:
        original = self.read(PIN_FILE)
        for key in ("sdk", "platform"):
            with self.subTest(key=key):
                self.write(PIN_FILE, original.replace(f"{key}=org.kde.", f"{key}=org.gnome."))
                self.assert_fails(f"{key} pin")
                self.write(PIN_FILE, original)

    def test_manifest_runtime_upgrade_requires_corresponding_pin_upgrade(self) -> None:
        self.change(MANIFEST, 'runtime-version: "6.11"', 'runtime-version: "6.12"')
        self.assert_fails("does not match manifest")

    def test_missing_duplicate_or_wrong_manifest_fields_are_rejected(self) -> None:
        original = self.read(MANIFEST)
        for old, new, message in (
            ("runtime: org.kde.Platform\n", "", "exactly one top-level runtime"),
            ("sdk: org.kde.Sdk\n", "sdk: org.kde.Sdk\nsdk: org.kde.Sdk\n", "exactly one top-level sdk"),
            ("sdk: org.kde.Sdk\n", "sdk: org.gnome.Sdk\n", "must use the KDE Platform and SDK"),
            ('runtime-version: "6.11"\n', 'runtime-version: "latest"\n', "invalid Flatpak runtime-version"),
        ):
            with self.subTest(old=old, new=new):
                self.write(MANIFEST, original.replace(old, new))
                self.assert_fails(message)

    def test_the_rust_pin_is_the_one_extension_of_the_manifest(self) -> None:
        manifest, pins = self.read(MANIFEST), self.read(PIN_FILE)
        extension = "  - org.freedesktop.Sdk.Extension.rust-stable\n"
        for new in ("  - org.freedesktop.Sdk.Extension.rust-nightly\n", extension + "  - org.freedesktop.Sdk.Extension.llvm20\n"):
            with self.subTest(manifest=new):
                self.write(MANIFEST, manifest.replace(extension, new))
                self.assert_fails("must name the one SDK extension")
        self.write(MANIFEST, manifest.replace("sdk-extensions:\n" + extension, ""))
        self.assert_fails("exactly one top-level sdk-extensions")
        self.write(MANIFEST, manifest)
        # Read before the loop: each subtest rewrites the pin file
        pinned = self.line_of("rust").rstrip("\n")
        for new, message in (("rust=org.freedesktop.Sdk.Extension.rust-nightly//25.08", "rust pin"),
                             ("rust=org.freedesktop.Sdk.Extension.rust-stable//stable", "rust pin"),
                             ("rust=org.freedesktop.Sdk.Extension.rust-stable", "rust pin")):
            with self.subTest(pin=new):
                self.write(PIN_FILE, pins.replace(pinned, new))
                self.assert_fails(message)

    def test_the_rust_std_archives_follow_the_pinned_rustc_and_checksums(self) -> None:
        pins = self.read(PIN_FILE)
        rustc = re.search(r"(?m)^rustc_version=(.*)$", pins).group(1)
        self.write(PIN_FILE, pins.replace(f"rustc_version={rustc}", "rustc_version=1.0.0"))
        self.assert_fails("the pins name 1.0.0")
        self.write(PIN_FILE, pins)
        manifest = self.read(MANIFEST)
        for arch in ARCHES:
            checksum = re.search(rf"(?m)^rust_std_sha256_{arch}=(.*)$", pins).group(1)
            with self.subTest(arch=arch, change="checksum"):
                self.write(MANIFEST, manifest.replace(checksum, "d" * 64))
                self.assert_fails(f"the {arch} rust-std archive checksum does not match")
            with self.subTest(arch=arch, change="rustc"):
                self.write(MANIFEST, manifest.replace(f"rust-std-{rustc}-{arch}-", f"rust-std-1.0.0-{arch}-"))
                self.assert_fails(f"the {arch} rust-std archive is of rustc 1.0.0")
            with self.subTest(arch=arch, change="target"):
                self.write(MANIFEST, manifest.replace(f"{arch}-unknown-linux-musl.tar.xz", f"{arch}-unknown-linux-gnu.tar.xz"))
                self.assert_fails(f"the {arch} rust-std archive is not the musl one of its arch")
        self.write(MANIFEST, manifest.replace("only-arches: [aarch64]", "only-arches: [x86_64]"))
        self.assert_fails("one rust-std archive source per arch")
        self.write(MANIFEST, manifest.replace("        only-arches: [aarch64]\n", ""))
        self.assert_fails("one rust-std archive source per arch")

    def test_rust_toolchain_names_the_pinned_rustc(self) -> None:
        original = self.read(TOOLCHAIN)
        channel = re.search(r'(?m)^channel = "(.*)"$', original).group(1)
        for new, message in ((f'channel = "{channel}"', None), ('channel = "stable"', "rust-toolchain.toml names rustc 'stable'"),
                             ('channel = "1.0.0"', "rust-toolchain.toml names rustc '1.0.0'"), ("", "no toolchain channel")):
            with self.subTest(new=new):
                self.write(TOOLCHAIN, original.replace(f'channel = "{channel}"', new))
                if message is None:
                    self.assert_passes()
                else:
                    self.assert_fails(message)

    def test_build_and_smoke_must_source_shared_pins(self) -> None:
        source = '. "$(dirname "$0")/runtime-pins.conf"'
        for file, name in ((BUILD, "build-flatpak.sh"), (SMOKE, "test-flatpak.sh")):
            with self.subTest(file=file):
                original = self.read(file)
                self.change(file, source, "# runtime pins accidentally removed")
                self.assert_fails(f"{name} must source")
                self.write(file, original)
                self.change(file, source, source + "\n" + source)
                self.assert_fails(f"{name} must source")
                self.write(file, original)

    def test_smoke_must_read_only_mount_the_pins(self) -> None:
        mount = '-v "$root/build/flatpak/runtime-pins.conf:/runtime-pins.conf:ro"'
        self.change(SMOKE, mount, '-v "$root/build/flatpak/runtime-pins.conf:/runtime-pins.conf"')
        self.assert_fails("read-only")

    def test_no_script_may_shadow_the_shared_pins(self) -> None:
        for file, anchor in ((BUILD, "pin() {"), (SMOKE, "assert_pin() {")):
            for key in ("sdk_commit", "sdk_commit_x86_64", "platform_commit_aarch64", "rust_commit_x86_64", "rust", "rustc_version", IMAGE):
                for prefix in ("", "    ", "export "):
                    with self.subTest(file=file, key=key, prefix=prefix):
                        original = self.read(file)
                        self.change(file, anchor, f"{prefix}{key}=" + "1" * 64 + "\n" + anchor)
                        self.assert_fails("duplicate hard-coded")
                        self.write(file, original)

    def test_all_shell_files_are_valid_posix_syntax(self) -> None:
        result = subprocess.run(
            ["sh", "-n", *(str(self.root / path) for path in (PIN_FILE, BUILD, SMOKE))],
            capture_output=True, text=True, timeout=10, check=False,
        )
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_build_and_smoke_hold_all_three_refs_at_their_pins(self) -> None:
        build, smoke = ((SOURCE / file).read_text(encoding="utf-8") for file in (BUILD, SMOKE))
        self.assertIn('from_flathub install flathub "$sdk" "$platform" "$rust"', build)
        for ref in REFS:
            with self.subTest(ref=ref):
                self.assertIn(f'pin "${ref}" "${ref}_pin"', build)
                self.assertIn(f'pinned "${ref}" "${ref}_pin"', build)
                self.assertIn(f'assert_pin "${ref}" "${ref}_pin"', smoke)

    def test_build_and_smoke_select_the_pins_alike_after_sourcing_them(self) -> None:
        build, smoke = ((SOURCE / file).read_text(encoding="utf-8") for file in (BUILD, SMOKE))
        self.assertEqual(selection_of(build), selection_of(smoke))
        source = '. "$(dirname "$0")/runtime-pins.conf"'
        for script in (build, smoke):
            self.assertLess(script.index(source), script.index(selection_of(script)))
        self.assertIn('flatpak build-bundle --arch="$arch" "$repo" "dist/Kensa-$arch.flatpak"', build)
        self.assertIn('--arch "$arch"', smoke)

    def select(self, arch: str) -> subprocess.CompletedProcess[str]:
        """Runs the selection of build-flatpak.sh after the pin file under a flatpak that reports this arch; the container branch of the script plays no part"""
        bin_dir = self.root.parent / "bin"
        bin_dir.mkdir(exist_ok=True)
        fake = bin_dir / "flatpak"
        fake.write_text('#!/bin/sh\n[ "$1" = --default-arch ] || exit 64\nprintf "%s\\n" "$FLATPAK_TEST_ARCH"\n', encoding="ascii")
        fake.chmod(0o755)
        script = '. "$1"\n' + selection_of((SOURCE / BUILD).read_text(encoding="utf-8")) + 'printf "%s %s %s\\n" "$sdk_pin" "$platform_pin" "$rust_pin"\n'
        return subprocess.run(
            ["sh", "-eu", "-c", script, "sh", str(self.root / PIN_FILE)],
            env={"PATH": f"{bin_dir}:/usr/bin:/bin", "FLATPAK_TEST_ARCH": arch},
            capture_output=True, text=True, timeout=10, check=False,
        )

    def test_the_pins_of_the_detected_arch_are_selected(self) -> None:
        pins = self.read(PIN_FILE)
        for arch in ARCHES:
            with self.subTest(arch=arch):
                result = self.select(arch)
                self.assertEqual(result.returncode, 0, result.stderr)
                wanted = [re.search(rf"^{name}_commit_{arch}=(\S+)$", pins, re.MULTILINE).group(1) for name in REFS]
                self.assertEqual(result.stdout.split(), wanted)

    def test_an_arch_without_pins_or_an_odd_name_stops_the_script(self) -> None:
        for arch, message in (("riscv64", "has no runtime commits for riscv64"), ("", "unexpected Flatpak arch"),
                              ("x86_64; touch pwned", "unexpected Flatpak arch"), ("X86_64", "unexpected Flatpak arch"),
                              ("x86_64}", "unexpected Flatpak arch")):
            with self.subTest(arch=arch):
                result = self.select(arch)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(message, result.stderr)
                self.assertEqual(result.stdout, "")


if __name__ == "__main__":
    unittest.main()
