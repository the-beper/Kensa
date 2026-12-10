# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
"""Portable regression checks that keep the code, the build files and the documentation of the repository in step."""
from __future__ import annotations

import re
import stat
import struct
import tomllib
import unittest
import urllib.parse
import xml.etree.ElementTree as ElementTree
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
APP_ID = "io.github.the_beper.Kensa"
MANIFEST = f"build/flatpak/{APP_ID}.yml"
HELPER = "/app/libexec/kensa-helper"


def content(path: str) -> str:
    return (ROOT / path).read_text(encoding="utf-8")


def heading_anchors(text: str) -> set[str]:
    """The anchors GitHub gives the headings of a Markdown text: lowercase, punctuation dropped, spaces as hyphens, a counter on repeats."""
    text = re.sub(r"^```.*?^```", "", text, flags=re.M | re.S)
    anchors: set[str] = set()
    seen: dict[str, int] = {}
    for heading in re.findall(r"^#{1,6} (.+?)\s*$", text, flags=re.M):
        slug = re.sub(r"[^\w\- ]", "", heading.lower()).replace(" ", "-")
        count = seen.get(slug, 0)
        seen[slug] = count + 1
        anchors.add(slug if count == 0 else f"{slug}-{count}")
    return anchors


def project_version() -> str:
    versions = re.findall(r"(?m)^project\(kensa VERSION ([0-9]+\.[0-9]+\.[0-9]+)\b", content("CMakeLists.txt"))
    if len(versions) != 1:
        raise AssertionError(f"CMakeLists.txt has {len(versions)} project(kensa VERSION ...) lines")
    return versions[0]


def containerfile_arg(name: str) -> str:
    values = re.findall(rf"(?m)^ARG {name}=(\S+)$", content("build/Containerfile"))
    if len(values) != 1:
        raise AssertionError(f"build/Containerfile has {len(values)} ARG {name}")
    return values[0]


def unexplained_qmllint_disables(text: str) -> list[int]:
    """The lines with a `qmllint disable` directive (a `//` or `/* */` comment, alone on its line or after code) whose comment block gives no reason (an entry that is no qmllint directive) or no Qt version."""
    lines = text.splitlines()
    bad = []
    for number, line in enumerate(lines):
        directive = re.search(r"(?://|/\*)\s*qmllint disable\b", line)
        if not directive:
            continue
        start = number
        while start > 0 and lines[start - 1].lstrip().startswith("//"):
            start -= 1
        block = [entry.strip() for entry in lines[start:number]] + [line[directive.start():].removesuffix("*/").strip()]
        has_reason = any(not re.match(r"(?://|/\*)\s*qmllint (disable|enable)\b", entry) for entry in block)
        if not has_reason or not re.search(r"\bQt \d+\.\d+", " ".join(block)):
            bad.append(number + 1)
    return bad


class RepoConsistency(unittest.TestCase):
    def test_documentation_local_links_are_resolvable(self) -> None:
        """Regression against missing files and headings behind the links of the root documentation and docs/."""
        broken = []
        for document in [*ROOT.glob("*.md"), *ROOT.glob("docs/*.md")]:
            for target in re.findall(r"(?<!!)\[[^\]]*\]\(([^)]+)\)", document.read_text(encoding="utf-8")):
                if target.startswith(("http:", "https:", "mailto:")):
                    continue
                relative, _, fragment = target.partition("#")
                resolved = document.parent / urllib.parse.unquote(relative) if relative else document
                if not resolved.exists():
                    broken.append(f"{document.relative_to(ROOT)} -> {target}")
                elif fragment and resolved.suffix == ".md" and fragment not in heading_anchors(resolved.read_text(encoding="utf-8")):
                    broken.append(f"{document.relative_to(ROOT)} -> {target}")
        self.assertEqual(broken, [])

    def test_documentation_images_exist(self) -> None:
        """The pictures of the root documentation and docs/ (Markdown images, and src or srcset of HTML) are files of the checkout."""
        missing = []
        for document in [*ROOT.glob("*.md"), *ROOT.glob("docs/*.md")]:
            text = document.read_text(encoding="utf-8")
            targets = re.findall(r"!\[[^\]]*\]\(([^)\s]+)", text) + re.findall(r"""(?:src|srcset)=["']([^"']+)["']""", text)
            for target in targets:
                if target.startswith(("http:", "https:")):
                    continue
                if not (document.parent / urllib.parse.unquote(target)).exists():
                    missing.append(f"{document.relative_to(ROOT)} -> {target}")
        self.assertEqual(missing, [])

    def test_ci_and_local_checks_share_check_sh(self) -> None:
        workflow = content(".github/workflows/ci.yml")
        self.assertIn("run: build/check.sh gates", workflow)
        self.assertIn("run: build/check.sh build", workflow)
        script = content("build/check.sh")
        for check in ("clang-format --dry-run -Werror", "cargo fmt --all --check", "appstreamcli validate", "desktop-file-validate",
                      "po/extract.sh --check", "po.py status --strict", "discover -s scripts -p", "discover -s tests -p",
                      "discover -s tests/tooling -p", "reuse lint", "shellcheck", "actionlint", "zizmor --offline",
                      "verify_action_pins.py", "verify_runtime_pins.py", "verify_flatpak_permissions.py",
                      "cargo clippy --locked --all-targets --all-features -- -D warnings", "cargo test --locked --all-features",
                      "-DBUILD_TESTING=ON", "ctest", "kensa_ui_qmllint"):
            with self.subTest(check=check):
                self.assertIn(check, script)

    def test_every_python_test_is_discovered(self) -> None:
        """check.sh discovers tests/ and tests/tooling/ only, and neither is a package, so a test file anywhere else would never run."""
        stray = [path.relative_to(ROOT).as_posix() for path in sorted((ROOT / "tests").rglob("test_*.py"))
                 if path.parent not in (ROOT / "tests", ROOT / "tests/tooling")]
        self.assertEqual(stray, [])
        self.assertFalse((ROOT / "tests/tooling/__init__.py").exists(), "as a package, the first discover run would descend into it and run its tests twice")

    def test_build_env_keeps_caches_out_of_the_checkout(self) -> None:
        """The keep-id user of the build container has the checkout as its home: every cache must point elsewhere, and nothing of the host's own toolchains is mounted."""
        script = content("build/build-env.sh")
        self.assertIn("-e XDG_CACHE_HOME=/buildtmp/", script)
        self.assertIn("-e PYTHONDONTWRITEBYTECODE=1", script)
        self.assertIn("-v kensa-buildtmp:/buildtmp", script)
        for host_path in (".cargo", ".rustup", "$HOME"):
            with self.subTest(host_path=host_path):
                self.assertNotIn(host_path, script)
        image = content("build/Containerfile")
        self.assertRegex(image, r"(?m)^ENV CARGO_HOME=/buildtmp/\S+")
        self.assertRegex(image, r"(?m)^ENV RUSTUP_HOME=/opt/\S+")

    def test_the_build_image_installs_the_toolchain_of_rust_toolchain_toml(self) -> None:
        toolchain = tomllib.loads(content("rust-toolchain.toml"))["toolchain"]
        self.assertEqual(containerfile_arg("RUST_TOOLCHAIN"), toolchain["channel"])
        self.assertEqual(set(containerfile_arg("RUST_COMPONENTS").split(",")), set(toolchain.get("components", [])))
        self.assertEqual(set(containerfile_arg("RUST_TARGETS").split(",")), set(toolchain.get("targets", [])))
        # A toolchain the image lacks fails instead of being downloaded into the build volume
        self.assertRegex(content("build/Containerfile"), r"(?m)^ENV .*\bRUSTUP_AUTO_INSTALL=0\b")

    def test_the_cppcheck_gate_can_fail(self) -> None:
        """One cppcheck run with every severity fails the check on any finding, and the ids it switches off are the ones CONTRIBUTING explains, over the same part of the tree."""
        script = content("build/check.sh").replace("\\\n", " ")
        runs = [line.strip() for line in script.splitlines() if line.strip().startswith("cppcheck ")]
        self.assertEqual(len(runs), 1, runs)
        for flag in ("--enable=style", "--error-exitcode=1", "--inline-suppr"):
            self.assertIn(flag, runs[0])
        suppressions = re.findall(r"--suppress=(\w+)(:\S+?)?['\s]", runs[0])
        self.assertTrue(all(scope in ("", ":tests/*") for _, scope in suppressions), suppressions)
        switched_off = {(name, "tests/" if scope else "everywhere") for name, scope in suppressions}
        guide = content("CONTRIBUTING.md")
        table = guide[guide.index("| Id | Where | Why it is off |"):].split("\n\n", 1)[0].splitlines()[2:]
        documented = set()
        for row in table:
            ids, where = row.split("|")[1:3]
            documented |= {(name, where.strip().strip("`")) for name in re.findall(r"`(\w+)`", ids)}
        self.assertEqual(switched_off, documented)

    def test_every_qmllint_suppression_gives_a_reason_and_a_qt_version(self) -> None:
        """A `qmllint disable` is only for a named gap of a Qt version: the comment block above it says which, and the check can fail."""
        self.assertIn("MaxWarnings=0", content("src/.qmllint.ini").splitlines())
        found = {path: unexplained_qmllint_disables(path.read_text(encoding="utf-8")) for path in (ROOT / "src/qml").rglob("*.qml")}
        self.assertEqual({str(path.relative_to(ROOT)): lines for path, lines in found.items() if lines}, {})
        self.assertEqual(unexplained_qmllint_disables("// qmllint disable unresolved-type\nx\n"), [1])
        self.assertEqual(unexplained_qmllint_disables("// A gap\n// qmllint disable unresolved-type\nx\n"), [2])
        self.assertEqual(unexplained_qmllint_disables("// Not typed in Qt 6.10\n// qmllint disable unresolved-type\nx\n"), [])
        self.assertEqual(unexplained_qmllint_disables("property int bar: foo // qmllint disable unqualified\n"), [1])
        self.assertEqual(unexplained_qmllint_disables("/* qmllint disable unqualified */\n"), [1])
        self.assertEqual(unexplained_qmllint_disables("// Unqualified in Qt 6.11\nproperty int bar: foo // qmllint disable unqualified\n"), [])

    def test_every_cpp_test_is_registered_in_cmake(self) -> None:
        """A tests/test_<name>.cpp that no CMake call builds would never run."""
        cmake = content("CMakeLists.txt")
        unregistered = [path.name for path in sorted((ROOT / "tests").glob("test_*.cpp"))
                        if f"kensa_add_test({path.stem.removeprefix('test_')} " not in cmake and f"add_executable({path.stem} " not in cmake]
        self.assertEqual(unregistered, [])

    def test_the_checked_qml_modules_are_the_imported_ones(self) -> None:
        """The configure step fails on a missing QML module, so its list must be the imports of src/qml plus the style main.cpp selects."""
        imported = {
            match
            for path in (ROOT / "src/qml").rglob("*.qml")
            for match in re.findall(r"(?m)^import ([A-Za-z][\w.]*)", path.read_text(encoding="utf-8"))
        } - {"org.kde.kensa"}
        loop = re.search(r"(?m)^foreach\(module ([^)]+)\)\n\s+ecm_find_qmlmodule\(\$\{module\} REQUIRED\)", content("CMakeLists.txt"))
        self.assertIsNotNone(loop, "CMakeLists.txt has no ecm_find_qmlmodule loop")
        self.assertEqual(set(loop.group(1).split()), imported | {"org.kde.desktop"})

    def test_directly_invoked_shell_scripts_are_executable(self) -> None:
        scripts = (
            "build/build-dir.sh", "build/build-env.sh", "build/check.sh", "build/dev-run.sh", "build/live-check.sh", "build/stress.sh", "build/ci/changes.sh", "build/ci/portability.sh", "build/flatpak/extract-helper.sh",
            "build/flatpak/build-flatpak.sh", "build/flatpak/test-flatpak.sh", "build/flatpak/lint-flatpak.sh",
            "build/release/pull-pinned-image.sh", "po/extract.sh",
        )
        for name in scripts:
            with self.subTest(script=name):
                self.assertTrue((ROOT / name).stat().st_mode & stat.S_IXUSR,
                                f"{name} must be executable in a checkout; CI and the other scripts call it directly")

    def test_cmake_the_helper_and_the_metainfo_carry_one_version(self) -> None:
        versions = {}
        versions["CMakeLists.txt"] = project_version()
        versions["helper/Cargo.toml"] = tomllib.loads(content("helper/Cargo.toml"))["package"]["version"]
        locked = [package["version"] for package in tomllib.loads(content("Cargo.lock"))["package"] if package["name"] == "kensa-helper"]
        self.assertEqual(len(locked), 1)
        versions["Cargo.lock"] = locked[0]
        releases = ElementTree.parse(ROOT / f"data/{APP_ID}.metainfo.xml").getroot().findall("./releases/release")
        self.assertTrue(releases, "the metainfo has no release")
        versions["the newest metainfo release"] = releases[0].get("version")
        self.assertEqual(len(set(versions.values())), 1, versions)

    def test_the_released_schema_is_committed_from_the_first_release_on(self) -> None:
        """The field gate passes for want of a baseline while protocol/released.proto is missing, so from 0.1.0 on the file that `check_fields.py --freeze` writes at the tag must be there."""
        if not project_version().startswith("0.0."):
            self.assertTrue((ROOT / "protocol/released.proto").is_file(), "protocol/released.proto is missing: run protocol/check_fields.py --freeze at the release tag")

    def test_the_manifest_installs_the_helper_where_the_smoke_test_looks(self) -> None:
        manifest = content(MANIFEST)
        modules = re.findall(r"(?m)^  - name: (\S+)$", manifest)
        # The helper's module first, so that the app's CMake module can rely on it later
        self.assertEqual(modules, ["kensa-helper", "kensa"])
        self.assertIn(f'install -Dm755 "target/$target/helper/kensa-helper" {HELPER}\n', manifest)
        self.assertIn("cargo build --offline --locked --profile helper --target \"$target\" -p kensa-helper", manifest)
        self.assertIn("helper", tomllib.loads(content("Cargo.toml"))["profile"])
        self.assertEqual(tomllib.loads(content("helper/Cargo.toml"))["package"]["name"], "kensa-helper")
        smoke = content("build/flatpak/test-flatpak.sh")
        self.assertIn(f"helper=$install_root/files{HELPER.removeprefix('/app')}\n", smoke)
        self.assertIn(f"--command={HELPER}", smoke)

    def test_unsafe_code_lives_only_in_the_sys_module(self) -> None:
        """The crate denies unsafe code, and the one `allow` is on `mod sys;`, the only file that may contain an unsafe block."""
        self.assertEqual(tomllib.loads(content("helper/Cargo.toml"))["lints"]["rust"]["unsafe_code"], "deny")
        allows = [path.relative_to(ROOT).as_posix() for path in sorted((ROOT / "helper").rglob("*.rs")) if "allow(unsafe_code)" in path.read_text(encoding="utf-8")]
        self.assertEqual(allows, ["helper/src/main.rs"])
        self.assertEqual(len(re.findall(r"allow\(unsafe_code\)", content("helper/src/main.rs"))), 1)
        self.assertRegex(content("helper/src/main.rs"), r"#\[allow\(unsafe_code\)\]\nmod sys;\n")
        for path in sorted((ROOT / "helper").rglob("*.rs")):
            relative = path.relative_to(ROOT).as_posix()
            if relative == "helper/src/sys.rs":
                continue
            code = "\n".join(line.split("//", 1)[0] for line in path.read_text(encoding="utf-8").splitlines())
            with self.subTest(file=relative):
                self.assertIsNone(re.search(r"\bunsafe\b", code), f"{relative} has unsafe code outside the sys module")

    def test_every_icon_size_is_installed(self) -> None:
        icons = sorted(path.relative_to(ROOT / "data/icons/hicolor").as_posix() for path in (ROOT / "data/icons/hicolor").rglob("*") if path.is_file())
        sizes = {icon.split("/")[0] for icon in icons}
        self.assertLessEqual({"scalable", "16x16", "22x22", "128x128", "256x256", "symbolic"}, sizes)
        for icon in icons:
            with self.subTest(icon=icon):
                self.assertRegex(icon, rf"^[^/]+/apps/{re.escape(APP_ID)}(?:-symbolic)?\.(?:svg|png)$")
        # The whole tree is installed, so a new size needs no rule of its own
        self.assertRegex(content("CMakeLists.txt"), r"(?m)^install\(DIRECTORY data/icons/hicolor DESTINATION \$\{KDE_INSTALL_ICONDIR\}\)$")
        # The smoke test compares every installed icon with data/icons
        smoke = content("build/flatpak/test-flatpak.sh")
        self.assertIn('-v "$root/data/icons:/icons:ro"', smoke)
        self.assertIn('cmp -s "/icons/hicolor/$icon" "$icons/$icon"', smoke)
        self.assertNotIn("/app/share/icons", content(MANIFEST))

    def test_fixed_size_icons_are_pngs_of_their_size(self) -> None:
        """Flathub's linter rejects anything but PNG in a fixed-size hicolor folder; the 16 and 22 px PNGs are renders of the pixel-aligned SVGs in data/icons/sources."""
        for folder in sorted((ROOT / "data/icons/hicolor").glob("*x*")):
            size = int(folder.name.split("x")[0])
            for icon in sorted(folder.rglob("*")):
                if not icon.is_file():
                    continue
                with self.subTest(icon=icon.relative_to(ROOT).as_posix()):
                    head = icon.read_bytes()[:24]
                    self.assertEqual(head[:8], b"\x89PNG\r\n\x1a\n")
                    self.assertEqual(struct.unpack(">II", head[16:24]), (size, size))
        for size in (16, 22):
            with self.subTest(size=size):
                self.assertTrue((ROOT / f"data/icons/sources/{APP_ID}-{size}.svg").is_file())

    def test_svg_icons_name_their_type_early(self) -> None:
        """The icon check of flatpak build-export (gdk-pixbuf) takes a file for an SVG only when MIME sniffing, which reads the first 256 bytes, reaches its svg element: comments go inside the element."""
        late = [path.relative_to(ROOT).as_posix() for path in sorted((ROOT / "data/icons").rglob("*.svg"))
                if not 0 <= path.read_bytes().find(b"<svg") < 256]
        self.assertEqual(late, [])


if __name__ == "__main__":
    unittest.main()
