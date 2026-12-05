# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
"""How CI and the Flatpak scripts reach the ghcr build images: by the tags of the Images workflow until its first run on main, by digest from then on; no GHCR credentials, Podman or network needed."""

from __future__ import annotations

import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import textwrap
import unittest

from test_workflows import condition_of, env_of, matrix_rows, needs_of, permissions_of, run_of, split_jobs, steps_of, without_comments


ROOT = Path(__file__).resolve().parents[2]
WORKFLOWS = ROOT / ".github/workflows"
CI = (WORKFLOWS / "ci.yml").read_text(encoding="utf-8")
SCRIPT = "build/release/pull-pinned-image.sh"
PINS = "build/flatpak/runtime-pins.conf"
# The digest of the kensa-flatpak index decides the state: before the first Images run on main there is none, and CI takes the images by their tags
PINNED = re.search(r"(?m)^flatpak_image_sha256=", (ROOT / PINS).read_text(encoding="utf-8")) is not None
GHCR_REFERENCE = re.compile(r"ghcr\.io/the-beper/[A-Za-z0-9._-]+(?:[:@]\S*)?")
BUILD_IMAGE = re.compile(r"ghcr\.io/the-beper/kensa-build@sha256:([0-9a-f]{64})\Z")
BUILD_TAG = "ghcr.io/the-beper/kensa-build:fedora45"
# The condition of check and gates while they wait for the images job, each on its own flag of `changes`
WAITING = "${{ !cancelled() && needs.changes.outputs.%s == 'true' && contains(fromJSON('[\"success\", \"skipped\"]'), needs.images.result) }}"
FLAG_OF = {"check": "code", "gates": "gates"}
HEX = "a1" * 32
DIGEST = "sha256:" + HEX
IMAGE = "ghcr.io/the-beper/kensa-flatpak@" + DIGEST
LOCAL = "localhost/kensa-flatpak:fedora45"
LOGIN = "login ghcr.io -u kensa-test --password-stdin"
LOGOUT = "logout ghcr.io"


class ReleaseImagePinTest(unittest.TestCase):
    def setUp(self) -> None:
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.dir = Path(temp.name)
        # A checkout of its own: the script reads the pin file next to it, so the real pins never decide these tests
        self.tree = self.dir / "checkout"
        script = self.tree / SCRIPT
        script.parent.mkdir(parents=True)
        shutil.copy2(ROOT / SCRIPT, script)
        self.pins = self.tree / PINS
        self.pins.parent.mkdir(parents=True)
        real = (ROOT / PINS).read_text(encoding="utf-8")
        self.write_pins(re.sub(r"(?m)^flatpak_image_sha256=.*\n", "", real) + f"flatpak_image_sha256={HEX}\n")
        self.log = self.dir / "podman.log"
        self.summary = self.dir / "summary.md"
        self.output = self.dir / "output.txt"
        bin_dir = self.dir / "bin"
        bin_dir.mkdir()
        fake = bin_dir / "podman"
        fake.write_text(
            "#!/bin/sh\n"
            'printf "%s\\n" "$*" >> "$PODMAN_TEST_LOG"\n'
            'if [ "$1" = login ]; then\n'
            '    IFS= read -r token || exit 11\n'
            '    [ "$token" = "$PODMAN_TEST_TOKEN" ] || exit 12\n'
            'fi\n'
            '[ "${PODMAN_TEST_FAIL:-}" != "$1" ] || exit 45\n'
            'if [ "$1" = image ]; then printf "%s\\n" "$PODMAN_TEST_ARCH"; fi\n',
            encoding="ascii",
        )
        fake.chmod(0o755)
        # The host arch decides which image of the index is wanted: the tests choose it, not the machine they run on
        uname = bin_dir / "uname"
        uname.write_text('#!/bin/sh\n[ "$1" = -m ] || exit 64\nprintf "%s\\n" "$UNAME_TEST_MACHINE"\n', encoding="ascii")
        uname.chmod(0o755)
        self.env = {
            **os.environ,
            "PATH": str(bin_dir) + os.pathsep + os.environ.get("PATH", ""),
            "GHCR_USER": "kensa-test",
            "GHCR_TOKEN": "private-test-token",
            "PODMAN_TEST_TOKEN": "private-test-token",
            "PODMAN_TEST_LOG": str(self.log),
            "PODMAN_TEST_ARCH": "amd64",
            "UNAME_TEST_MACHINE": "x86_64",
            "GITHUB_STEP_SUMMARY": str(self.summary),
            "GITHUB_OUTPUT": str(self.output),
        }
        for name in ("PODMAN_TEST_FAIL", "flatpak_image_sha256"):
            self.env.pop(name, None)

    def write_pins(self, contents: str) -> None:
        self.pins.write_text(contents, encoding="utf-8")

    def pin_value(self, value: str) -> None:
        """Pin file with an arbitrary value, quoted so that the script's own shape check judges it, not the shell's parser."""
        text = self.pins.read_text(encoding="utf-8")
        self.write_pins(re.sub(r"^flatpak_image_sha256=.*$", lambda _: f"flatpak_image_sha256={shlex.quote(value)}", text, flags=re.MULTILINE))

    def run_pull(self, *args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [str(self.tree / SCRIPT), *args], env=self.env, cwd=self.dir,
            text=True, capture_output=True, timeout=10, check=False,
        )

    def raw_calls(self) -> list[str]:
        if not self.log.exists():
            return []
        return self.log.read_text(encoding="utf-8").splitlines()

    def calls(self) -> list[str]:
        """The calls of the script apart from its logout, which test_the_token_is_logged_out_after_the_login_on_every_path reads"""
        return [call for call in self.raw_calls() if call != LOGOUT]

    def reset_run(self) -> None:
        for path in (self.log, self.summary, self.output):
            path.unlink(missing_ok=True)

    def assert_nothing_started(self, result: subprocess.CompletedProcess[str]) -> None:
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(self.calls(), [])
        self.assertFalse(self.summary.exists())
        self.assertFalse(self.output.exists())

    def test_uses_pinned_digest_only_and_logs_auditable_source(self) -> None:
        result = self.run_pull()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.calls(), [
            LOGIN,
            f"pull {IMAGE}",
            f"image inspect --format {{{{.Architecture}}}} {IMAGE}",
            f"tag {IMAGE} {LOCAL}",
        ])
        self.assertEqual(self.summary.read_text(encoding="utf-8"), f"Flatpak build image: `{IMAGE}`\n")
        self.assertIn(IMAGE, result.stdout)
        self.assertNotIn("private-test-token", result.stdout + result.stderr)

    def test_output_gets_the_digest_the_build_used(self) -> None:
        self.assertEqual(self.run_pull().returncode, 0)
        self.assertEqual(self.output.read_text(encoding="utf-8"), f"digest={DIGEST}\n")

    def test_runs_without_a_step_output_or_summary(self) -> None:
        del self.env["GITHUB_OUTPUT"], self.env["GITHUB_STEP_SUMMARY"]
        result = self.run_pull()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(len(self.calls()), 4)
        self.assertFalse(self.output.exists())
        self.assertFalse(self.summary.exists())

    def test_the_pin_file_decides_not_the_environment(self) -> None:
        self.env["flatpak_image_sha256"] = "c" * 64
        self.assertEqual(self.run_pull().returncode, 0)
        self.assertEqual(self.calls()[1], f"pull {IMAGE}")
        self.assertEqual(self.output.read_text(encoding="utf-8"), f"digest={DIGEST}\n")

    def test_missing_key_is_rejected_before_podman(self) -> None:
        text = self.pins.read_text(encoding="utf-8")
        self.write_pins(re.sub(r"^flatpak_image_sha256=.*\n", "", text, flags=re.MULTILINE))
        for inherited in (False, True):
            with self.subTest(inherited_variable=inherited):
                if inherited:
                    self.env["flatpak_image_sha256"] = HEX
                result = self.run_pull()
                self.assert_nothing_started(result)
                self.assertIn("flatpak_image_sha256 in build/flatpak/runtime-pins.conf", result.stderr)

    def test_missing_pin_file_is_rejected_before_podman(self) -> None:
        self.pins.unlink()
        self.assert_nothing_started(self.run_pull())

    def test_malformed_and_untrusted_refs_never_reach_podman(self) -> None:
        for invalid in (
            "", "fedora45", DIGEST, IMAGE, "a" * 63, "a" * 65,
            "A" * 64, "g" * 64,
            HEX + "\n", HEX + " --tls-verify=false",
            "a" * 64 + "@sha256:" + "b" * 64,
        ):
            with self.subTest(invalid=invalid):
                self.pin_value(invalid)
                self.assert_nothing_started(self.run_pull())

    def test_missing_credentials_abort_before_podman(self) -> None:
        for missing in ("GHCR_TOKEN", "GHCR_USER"):
            with self.subTest(missing=missing):
                saved = self.env.pop(missing)
                result = self.run_pull()
                self.assert_nothing_started(result)
                self.assertIn("are required", result.stderr)
                self.env[missing] = saved

    def test_the_token_is_logged_out_after_the_login_on_every_path(self) -> None:
        for fail, arch, expected_success in (("", "amd64", True), ("pull", "amd64", False), ("tag", "amd64", False), ("", "arm64", False)):
            with self.subTest(fail=fail, arch=arch):
                self.reset_run()
                self.env["PODMAN_TEST_FAIL"], self.env["PODMAN_TEST_ARCH"] = fail, arch
                result = self.run_pull()
                self.assertEqual(result.returncode == 0, expected_success, result.stderr)
                calls = self.raw_calls()
                self.assertEqual(calls[0], LOGIN)
                self.assertEqual(calls.count(LOGOUT), 1)
                self.assertEqual(calls[-1], LOGOUT)
        # A logout that fails is reported by the exit status, not hidden
        self.reset_run()
        self.env["PODMAN_TEST_FAIL"], self.env["PODMAN_TEST_ARCH"] = "logout", "amd64"
        self.assertNotEqual(self.run_pull().returncode, 0)
        self.assertEqual(self.raw_calls()[-1], LOGOUT)

    def test_nothing_is_logged_out_that_was_never_logged_in(self) -> None:
        self.env["PODMAN_TEST_FAIL"] = "login"
        self.run_pull()
        self.assertEqual(self.raw_calls(), [LOGIN])
        self.reset_run()
        self.env.pop("PODMAN_TEST_FAIL")
        self.env["UNAME_TEST_MACHINE"] = "riscv64"
        self.run_pull()
        self.assertEqual(self.raw_calls(), [])

    def test_login_failure_prevents_pull_and_tag(self) -> None:
        self.env["PODMAN_TEST_FAIL"] = "login"
        self.assertNotEqual(self.run_pull().returncode, 0)
        self.assertEqual(self.calls(), [LOGIN])
        self.assertFalse(self.summary.exists())
        self.assertFalse(self.output.exists())

    def test_pull_failure_prevents_tag(self) -> None:
        self.env["PODMAN_TEST_FAIL"] = "pull"
        self.assertNotEqual(self.run_pull().returncode, 0)
        self.assertEqual(len(self.calls()), 2)
        self.assertEqual(self.calls()[1], f"pull {IMAGE}")
        self.assertFalse(self.summary.exists())
        self.assertFalse(self.output.exists())

    def test_the_image_of_the_host_arch_is_tagged(self) -> None:
        for machine, arch in (("x86_64", "amd64"), ("aarch64", "arm64")):
            with self.subTest(machine=machine):
                self.reset_run()
                self.env["UNAME_TEST_MACHINE"], self.env["PODMAN_TEST_ARCH"] = machine, arch
                result = self.run_pull()
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(self.calls()[-1], f"tag {IMAGE} {LOCAL}")

    def test_an_image_of_another_arch_is_never_tagged(self) -> None:
        for machine, arch in (("x86_64", "arm64"), ("aarch64", "amd64"), ("aarch64", ""), ("x86_64", "386")):
            with self.subTest(machine=machine, arch=arch):
                self.reset_run()
                self.env["UNAME_TEST_MACHINE"], self.env["PODMAN_TEST_ARCH"] = machine, arch
                result = self.run_pull()
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(f"is {arch}, this {machine} host needs", result.stderr)
                self.assertEqual(len(self.calls()), 3)
                self.assertFalse(any(call.startswith("tag ") for call in self.calls()))
                self.assertFalse(self.summary.exists())
                self.assertFalse(self.output.exists())

    def test_a_host_arch_without_an_image_never_reaches_podman(self) -> None:
        for machine in ("riscv64", "i686", "armv7l", ""):
            with self.subTest(machine=machine):
                self.env["UNAME_TEST_MACHINE"] = machine
                result = self.run_pull()
                self.assert_nothing_started(result)
                self.assertIn("no kensa-flatpak image for the arch", result.stderr)

    def test_tag_failure_prevents_success_report(self) -> None:
        self.env["PODMAN_TEST_FAIL"] = "tag"
        self.assertNotEqual(self.run_pull().returncode, 0)
        self.assertEqual(len(self.calls()), 4)
        self.assertFalse(self.summary.exists())
        self.assertFalse(self.output.exists())

    def test_an_argument_never_reaches_podman(self) -> None:
        for args in (("kensa-build",), ("kensa-flatpak",), ("kensa-flatpak:fedora45",), ("",), ("--tag",)):
            with self.subTest(args=args):
                result = self.run_pull(*args)
                self.assert_nothing_started(result)
                self.assertEqual(result.returncode, 2)
        result = self.run_pull("--help")
        self.assertEqual(result.returncode, 0)
        self.assertEqual(self.calls(), [])

    def test_the_script_reads_only_the_pin_file(self) -> None:
        script = (ROOT / SCRIPT).read_text(encoding="utf-8")
        self.assertEqual(script.count('. "$(dirname "$0")/../flatpak/runtime-pins.conf"'), 1)
        self.assertLess(script.index("unset flatpak_image_sha256"), script.index('. "$(dirname "$0")/../flatpak/runtime-pins.conf"'))

    def test_the_local_tag_is_the_one_the_flatpak_scripts_use(self) -> None:
        for name in ("build/flatpak/build-flatpak.sh", "build/flatpak/test-flatpak.sh", "build/flatpak/extract-helper.sh"):
            with self.subTest(script=name):
                self.assertIn(f"image={LOCAL}\n", (ROOT / name).read_text(encoding="utf-8"))
        index = split_jobs((WORKFLOWS / "images.yml").read_text(encoding="utf-8"))["index"]
        join = next(step for step in steps_of(index) if "imagetools create" in run_of(step))
        self.assertEqual(env_of(join)["TAG"], LOCAL.rsplit(":", 1)[1])


class WorkflowImagePinTest(unittest.TestCase):
    def test_every_ghcr_image_of_ci_is_pinned_by_digest_once_the_images_exist(self) -> None:
        text = without_comments(CI)
        references = GHCR_REFERENCE.findall(text)
        self.assertTrue(references)
        for reference in references:
            with self.subTest(reference=reference):
                if PINNED:
                    self.assertRegex(reference, r"@sha256:(?!0{64}\Z)[0-9a-f]{64}\Z")
                else:
                    self.assertEqual(reference, BUILD_TAG)
        # The other way to an image is pull-pinned-image.sh, which reads the pin file: no workflow step pulls or logs in by itself
        self.assertNotIn("podman pull", text)
        self.assertNotIn("podman login", text)

    def test_the_mutable_tags_are_only_pushed_by_the_images_workflow_or_local(self) -> None:
        for path in sorted(WORKFLOWS.glob("*.yml")):
            with self.subTest(workflow=path.name):
                text = without_comments(path.read_text(encoding="utf-8"))
                for reference in re.findall(r"\S+:fedora45(?![-\w])", text):
                    allowed = reference.startswith("localhost/") or (not PINNED and path.name == "ci.yml" and reference == BUILD_TAG)
                    self.assertTrue(allowed, f"{reference} names the mutable tag")
                # The per-arch tags are the Images workflow's, and the manual bench workflow names the arm64 one until the index digest is pinned
                for reference in re.findall(r"\S+:fedora45-(?:amd64|arm64)\b", text):
                    allowed = path.name == "bench.yml" and reference == BUILD_TAG + "-arm64"
                    self.assertTrue(allowed or path.name == "images.yml", f"{reference} names a per-arch tag")

    def test_ci_build_jobs_share_one_image(self) -> None:
        jobs = split_jobs(CI)
        images = {}
        for name in ("check", "gates", "deny"):
            with self.subTest(job=name):
                found = re.findall(r"^      image: (.*)$", jobs[name], flags=re.MULTILINE)
                self.assertEqual(len(found), 1)
                if PINNED:
                    match = BUILD_IMAGE.fullmatch(found[0])
                    self.assertIsNotNone(match, f"{found[0]} is not the kensa-build image by digest")
                    self.assertNotEqual(match.group(1), "0" * 64)
                else:
                    self.assertEqual(found[0], BUILD_TAG)
                images[name] = found[0]
                # Credentials work for a private package and a public one alike
                self.assertEqual(permissions_of(jobs[name])["packages"], "read")
                self.assertIn("password: ${{ github.token }}", jobs[name])
        self.assertEqual(images["check"], images["gates"])
        self.assertEqual(images["check"], images["deny"])
        # The manual bench workflow runs in the same index, on the arm64 runner
        bench = re.findall(r"(?m)^      image: (\S+)$", (WORKFLOWS / "bench.yml").read_text(encoding="utf-8"))
        self.assertEqual(bench, [images["check"]] if PINNED else bench)

    def test_the_jobs_wait_for_the_images_job_only_until_the_images_are_pinned(self) -> None:
        jobs = split_jobs(CI)
        for name in ("check", "gates"):
            with self.subTest(job=name):
                if PINNED:
                    self.assertEqual(needs_of(jobs[name]), ["changes"])
                    self.assertNotIn("needs.images", jobs[name])
                else:
                    # On the first push the tag they run in exists only once the images job has pushed it
                    self.assertEqual(needs_of(jobs[name]), ["changes", "images"])
                    self.assertEqual(condition_of(jobs[name]), WAITING % FLAG_OF[name])
        if PINNED:
            self.assertEqual(needs_of(jobs["deny"]), ["changes"])
        self.assertEqual(needs_of(jobs["flatpak"]), ["changes"])
        self.assertNotIn("needs.images", jobs["flatpak"])
        # A failed image build still fails a push
        self.assertIn("images", needs_of(jobs["required"]))
        self.assertIn('"images": "images",', CI)

    def test_ci_flatpak_job_pulls_through_the_pin_script_once_it_is_pinned(self) -> None:
        job = split_jobs(CI)["flatpak"]
        steps = steps_of(job)
        pulls = [step for step in steps if "build/release/pull-pinned-image.sh" in run_of(step)]
        if PINNED:
            self.assertEqual(len(pulls), 1)
            self.assertEqual(run_of(pulls[0]).strip(), "build/release/pull-pinned-image.sh")
            self.assertEqual(env_of(pulls[0]), {"GHCR_TOKEN": "${{ github.token }}", "GHCR_USER": "${{ github.actor }}"})
            build = next(index for index, step in enumerate(steps) if "build/flatpak/build-flatpak.sh" in run_of(step))
            self.assertLess(steps.index(pulls[0]), build)
            self.assertEqual(permissions_of(job), {"contents": "read", "packages": "read"})
        else:
            # build-flatpak.sh builds the image from build/flatpak/Containerfile when there is none to pull
            self.assertEqual(pulls, [])
            self.assertEqual(permissions_of(job), {"contents": "read"})
            self.assertIn('podman image exists "$image" || podman build', (ROOT / "build/flatpak/build-flatpak.sh").read_text(encoding="utf-8"))
        for step in steps:
            self.assertNotIn("podman", run_of(step))
        self.assertEqual(GHCR_REFERENCE.findall(job), [])

    def test_only_a_push_to_main_starts_the_job_that_may_write_packages(self) -> None:
        jobs = split_jobs(CI)
        granted = {name for name, job in jobs.items() if re.search(r"^      packages: write$", job, flags=re.MULTILINE)}
        self.assertEqual(granted, {"images"})
        self.assertNotIn("packages: write", without_comments(CI.split("\njobs:\n", 1)[0]))
        job = jobs["images"]
        self.assertEqual(permissions_of(job), {"contents": "read", "packages": "write"})
        condition = condition_of(job)
        # GitHub sets the event and the ref; the `images` output is written by the build/ci/changes.sh of the pull request itself, so it only narrows the pushes
        self.assertTrue(condition.startswith("github.event_name == 'push' && github.ref == 'refs/heads/main' && "), condition)
        self.assertIn("needs.changes.outputs.images", condition)
        self.assertIn("uses: ./.github/workflows/images.yml", job)
        for name, other in jobs.items():
            if name != "images":
                self.assertNotIn("images.yml", other, name)

    def test_the_images_workflow_logs_in_and_pushes_on_main_only(self) -> None:
        text = (WORKFLOWS / "images.yml").read_text(encoding="utf-8")
        self.assertNotIn("packages: write", without_comments(text.split("\njobs:\n", 1)[0]))
        jobs = split_jobs(text)
        self.assertEqual(set(jobs), {"build", "index"})
        for name, job in jobs.items():
            with self.subTest(job=name):
                self.assertEqual(permissions_of(job), {"contents": "read", "packages": "write"})
        build = jobs["build"]
        self.assertIn("- if: github.ref == 'refs/heads/main'\n        uses: docker/login-action@", build)
        self.assertEqual(re.findall(r"^\s+push: (.*)$", build, flags=re.MULTILINE), ["${{ github.ref == 'refs/heads/main' }}"])
        # Every step of the index job logs in or pushes: the job itself runs on main only
        self.assertEqual(condition_of(jobs["index"]), "${{ !cancelled() && github.ref == 'refs/heads/main' }}")

    def test_each_image_is_one_index_of_two_native_builds(self) -> None:
        jobs = split_jobs((WORKFLOWS / "images.yml").read_text(encoding="utf-8"))
        build, index = jobs["build"], jobs["index"]
        self.assertRegex(build, r"(?m)^    runs-on: \$\{\{ matrix\.runner \}\}$")
        rows = matrix_rows(build)
        for image in ("kensa-build", "kensa-flatpak"):
            with self.subTest(image=image):
                legs = sorted((row["arch"], row["runner"], row["tag"]) for row in rows if row["image"] == image)
                self.assertEqual(legs, [("amd64", "ubuntu-24.04", "fedora45-amd64"), ("arm64", "ubuntu-24.04-arm", "fedora45-arm64")])
        # The output of a leg is named by the key of its image and its arch, and the index job reads the two of its own image
        keys = {row["image"]: row["key"] for row in rows}
        self.assertEqual(keys, {"kensa-build": "build", "kensa-flatpak": "flatpak"})
        for key in keys.values():
            for arch in ("amd64", "arm64"):
                self.assertRegex(build, rf"(?m)^      {key}_{arch}: \$\{{\{{ steps\.leg\.outputs\.{key}_{arch} \}}\}}$")
        self.assertEqual({row["image"]: row["key"] for row in matrix_rows(index)}, keys)
        self.assertEqual(needs_of(index), ["build"])
        join = next(step for step in steps_of(index) if "imagetools create" in run_of(step))
        self.assertEqual(env_of(join)["AMD64"], "${{ needs.build.outputs[format('{0}_amd64', matrix.key)] }}")
        self.assertEqual(env_of(join)["ARM64"], "${{ needs.build.outputs[format('{0}_arm64', matrix.key)] }}")
        self.assertEqual(env_of(join)["IMAGE"], "ghcr.io/the-beper/${{ matrix.image }}")
        self.assertIn('docker buildx imagetools create --tag "$IMAGE:$TAG" "$IMAGE@$AMD64" "$IMAGE@$ARM64"', run_of(join))
        self.assertIn(">> \"$GITHUB_STEP_SUMMARY\"", run_of(join))

    def required_exit(self, result: str, flag: str) -> int:
        """The exit status of the inline script of the `required` job when the images job has this result, `changes` gives this images flag and every other job is off and skipped."""
        script = textwrap.dedent(run_of(steps_of(split_jobs(CI)["required"])[0]))
        body = re.search(r"<<'PY'\n(.*?)\nPY\n", script, flags=re.DOTALL).group(1)
        needs = {"changes": {"result": "success", "outputs": {"code": "false", "packaging": "false", "images": flag, "gates": "false"}}}
        needs.update({name: {"result": "skipped"} for name in ("gates", "check", "deny", "flatpak", "portability")})
        needs["images"] = {"result": result}
        done = subprocess.run([sys.executable, "-I", "-c", body], env={"NEEDS": json.dumps(needs)}, capture_output=True, text=True, check=False)
        return done.returncode

    def test_required_fails_when_the_images_job_that_changes_asked_for_was_skipped(self) -> None:
        # A pull request whose changes.sh says images=true cannot start the job (the event decides), and the run fails instead of passing without it
        self.assertEqual(self.required_exit("skipped", "true"), 1)
        self.assertEqual(self.required_exit("skipped", "maybe"), 1)
        self.assertEqual(self.required_exit("skipped", "false"), 0)
        self.assertEqual(self.required_exit("success", "true"), 0)
        self.assertEqual(self.required_exit("failure", "true"), 1)


if __name__ == "__main__":
    unittest.main()
