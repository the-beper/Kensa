# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
"""Contract tests for what the workflows run and pin: the runners, the native Flatpak legs, the Flathub linter, the linters of the build image, the cache pruning and the required check."""

from __future__ import annotations

from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[2]
WORKFLOWS = ROOT / ".github/workflows"
CI = (WORKFLOWS / "ci.yml").read_text(encoding="utf-8")
RUNNER = "ubuntu-24.04"
ARM_RUNNER = "ubuntu-24.04-arm"
# The jobs that build per arch, by workflow: the only ones that may run on the arm runner
ARM_JOBS = {"ci.yml": {"flatpak", "portability"}, "images.yml": {"build"}, "bench.yml": {"bench"}}
FLATPAK_ARCHES = {"x86_64": RUNNER, "aarch64": ARM_RUNNER}
CONTAINERFILE = (ROOT / "build/Containerfile").read_text(encoding="utf-8")
CHECK = (ROOT / "build/check.sh").read_text(encoding="utf-8")
LINTERS = ("SHELLCHECK", "ACTIONLINT", "ZIZMOR")


def without_comments(text: str) -> str:
    return "\n".join(line for line in text.splitlines() if not line.lstrip().startswith("#"))


def split_jobs(workflow: str) -> dict[str, str]:
    """The text of each job of the jobs: section, comments removed, keyed by job id."""
    section = without_comments(workflow.split("\njobs:\n", 1)[1])
    parts = re.split(r"^  ([a-z][a-z0-9_-]*):\n", section, flags=re.MULTILINE)
    return dict(zip(parts[1::2], parts[2::2]))


def permissions_of(job: str) -> dict[str, str]:
    block = re.search(r"^    permissions:\n((?:      .*\n)+)", job, flags=re.MULTILINE)
    if block is None:
        raise AssertionError("a job without permissions")
    return dict(re.findall(r"^      ([a-z-]+): (\w+)$", block.group(1), flags=re.MULTILINE))


def needs_of(job: str) -> list[str]:
    match = re.search(r"^    needs: \[?([^\]\n]*)\]?$", job, flags=re.MULTILINE)
    return [name.strip() for name in match.group(1).split(",")] if match else []


def condition_of(job: str) -> str | None:
    match = re.search(r"^    if: (.*)$", job, flags=re.MULTILINE)
    return match.group(1) if match else None


def matrix_rows(job: str) -> list[dict[str, str]]:
    """The rows of the include list of a job's matrix, each as its keys and values"""
    block = re.search(r"^        include:\n((?:          .*\n)+)", job, flags=re.MULTILINE)
    if block is None:
        raise AssertionError("a job without a matrix include list")
    rows = re.split(r"^          - ", block.group(1), flags=re.MULTILINE)[1:]
    return [dict(re.findall(r"^\s*([a-z_-]+): (.*)$", row, flags=re.MULTILINE)) for row in rows]


def steps_of(job: str) -> list[str]:
    return re.split(r"^      - ", job, flags=re.MULTILINE)[1:]


def normalised(step: str) -> str:
    """A step as its keys are indented below the first one, so that `- run:` and `- name:` as the first key read alike."""
    return "        " + step.rstrip("\n") + "\n"


def run_of(step: str) -> str:
    """The script of a step (a `run: |` block or a one-line `run:`); empty when it has none."""
    match = re.search(r"^        run: (?:\|\n((?:          .*\n|\n)+)|(.*)\n)", normalised(step), flags=re.MULTILINE)
    return (match.group(1) or match.group(2) or "") if match else ""


def env_of(step: str) -> dict[str, str]:
    block = re.search(r"^        env:\n((?:          .*\n)+)", normalised(step), flags=re.MULTILINE)
    return dict(re.findall(r"^          ([A-Za-z_][A-Za-z0-9_]*): (.*)$", block.group(1), flags=re.MULTILINE)) if block else {}


def with_of(step: str) -> dict[str, str]:
    block = re.search(r"^        with:\n((?:          .*\n)+)", normalised(step), flags=re.MULTILINE)
    return dict(re.findall(r"^          ([a-z-]+): (.*)$", block.group(1), flags=re.MULTILINE)) if block else {}


def runners_of(job: str) -> set[str]:
    """The runners a job runs on: its runs-on, or the runner of each matrix row when runs-on names it"""
    runs_on = re.findall(r"^    runs-on: (.*)$", job, flags=re.MULTILINE)
    if len(runs_on) != 1:
        raise AssertionError(f"{len(runs_on)} runs-on in a job")
    if runs_on[0] == "${{ matrix.runner }}":
        return {row["runner"] for row in matrix_rows(job)}
    return {runs_on[0]}


def step_index(steps: list[str], needle: str) -> int:
    """The position of the first step whose script contains `needle`."""
    for index, step in enumerate(steps):
        if needle in run_of(step):
            return index
    raise AssertionError(f"no step runs {needle!r}")


class Workflows(unittest.TestCase):
    def test_every_job_runs_on_a_pinned_runner(self) -> None:
        for path in sorted(WORKFLOWS.glob("*.yml")):
            text = path.read_text(encoding="utf-8")
            with self.subTest(workflow=path.name):
                self.assertTrue(re.search(r"^\s*runs-on:", text, flags=re.MULTILINE), "no runs-on found")
            for name, job in split_jobs(text).items():
                if "\n    uses: " in job:
                    continue  # a reusable workflow: its own jobs are checked with its file
                with self.subTest(workflow=path.name, job=name):
                    allowed = {RUNNER, ARM_RUNNER} if name in ARM_JOBS.get(path.name, ()) else {RUNNER}
                    self.assertLessEqual(runners_of(job), allowed)

    def test_ci_grants_nothing_at_the_top_and_every_job_asks_for_its_own(self) -> None:
        self.assertRegex(CI.split("\njobs:\n", 1)[0], r"(?m)^permissions: \{\}$")
        for name, job in split_jobs(CI).items():
            with self.subTest(job=name):
                self.assertRegex(job, r"(?m)^    permissions:")

    def test_the_flatpak_job_builds_each_arch_on_its_native_runner(self) -> None:
        job = split_jobs(CI)["flatpak"]
        self.assertEqual({row["arch"]: row["runner"] for row in matrix_rows(job)}, FLATPAK_ARCHES)
        self.assertEqual(runners_of(job), set(FLATPAK_ARCHES.values()))
        self.assertRegex(job, r"(?m)^      fail-fast: false$")
        restore = next(step for step in steps_of(job) if "uses: actions/cache/restore@" in step)
        save = next(step for step in steps_of(job) if "uses: actions/cache/save@" in step)
        # One state per arch: the build state of one arch is useless to the other, and a shared prefix would let them evict each other
        for step in (restore, save):
            self.assertRegex(step, r"(?m)^          key: flatpak-state-v\d+-\$\{\{ matrix\.arch \}\}-")
        self.assertRegex(restore, r"(?m)^          restore-keys: flatpak-state-v\d+-\$\{\{ matrix\.arch \}\}-")
        uploads = [step for step in steps_of(job) if "uses: actions/upload-artifact@" in step]
        self.assertEqual([with_of(step)["name"] for step in uploads], ["Kensa-${{ matrix.arch }}.flatpak", "kensa-helper-${{ matrix.arch }}"])
        self.assertEqual(with_of(uploads[0])["path"], "dist/Kensa-${{ matrix.arch }}.flatpak")
        # The helper of the portability job is the one in the repository this leg built
        self.assertEqual(with_of(uploads[1])["path"], "dist/helper/kensa-helper")
        self.assertLess(step_index(steps_of(job), "build/flatpak/build-flatpak.sh"), step_index(steps_of(job), "build/flatpak/extract-helper.sh dist/helper"))
        smoke = next(step for step in steps_of(job) if "build/flatpak/test-flatpak.sh" in run_of(step))
        self.assertEqual(run_of(smoke).strip(), 'build/flatpak/test-flatpak.sh "dist/Kensa-$ARCH.flatpak"')
        self.assertEqual(env_of(smoke), {"ARCH": "${{ matrix.arch }}"})
        # The bundle name of the upload and of the smoke test is the one build-flatpak.sh writes
        build = (ROOT / "build/flatpak/build-flatpak.sh").read_text(encoding="utf-8")
        self.assertIn('"dist/Kensa-$arch.flatpak"', build)

    def test_the_flatpak_job_lints_its_build_with_the_pinned_linter_before_the_upload(self) -> None:
        steps = steps_of(split_jobs(CI)["flatpak"])
        lint = step_index(steps, "build/flatpak/lint-flatpak.sh")
        self.assertEqual(run_of(steps[lint]).strip(), "build/flatpak/lint-flatpak.sh")
        self.assertLess(step_index(steps, "build/flatpak/build-flatpak.sh"), step_index(steps, "build/flatpak/test-flatpak.sh"))
        self.assertLess(step_index(steps, "build/flatpak/test-flatpak.sh"), lint)
        self.assertLess(lint, next(i for i, step in enumerate(steps) if "uses: actions/upload-artifact@" in step))
        script = (ROOT / "build/flatpak/lint-flatpak.sh").read_text(encoding="utf-8")
        # One image, by digest: a tag would let the rules change under an unchanged commit
        images = re.findall(r"ghcr\.io/flathub/flatpak-builder-lint\S*", script)
        self.assertEqual(len(images), 1)
        self.assertRegex(images[0], r"^ghcr\.io/flathub/flatpak-builder-lint@sha256:(?!0{64})[0-9a-f]{64}$")
        # Errors fail the script: no option that turns them into a pass
        self.assertNotIn("|| true", script)
        self.assertIn("--user-exceptions", script)
        self.assertNotIn("--exceptions-repo", script)

    def test_the_portability_job_checks_the_helper_of_each_flatpak_leg_on_its_native_runner(self) -> None:
        job = split_jobs(CI)["portability"]
        self.assertEqual(needs_of(job), ["changes", "flatpak"])
        self.assertEqual(condition_of(job), "needs.changes.outputs.packaging == 'true'")
        self.assertEqual({row["arch"]: row["runner"] for row in matrix_rows(job)}, FLATPAK_ARCHES)
        self.assertRegex(job, r"(?m)^      fail-fast: false$")
        self.assertEqual(permissions_of(job), {"contents": "read"})
        steps = steps_of(job)
        self.assertEqual(with_of(next(step for step in steps if "actions/checkout@" in step))["persist-credentials"], "false")
        download = next(step for step in steps if "uses: actions/download-artifact@" in step)
        self.assertEqual(with_of(download)["name"], "kensa-helper-${{ matrix.arch }}")
        # The path of the binary reaches the scripts through the environment, never through the shell text
        for mode in ("elf", "run"):
            step = next(step for step in steps if f"build/ci/portability.sh {mode} " in run_of(step))
            self.assertEqual(run_of(step).strip(), f'build/ci/portability.sh {mode} "$HELPER"')
            self.assertEqual(env_of(step), {"HELPER": "${{ runner.temp }}/helper/kensa-helper"})
        self.assertLess(step_index(steps, "portability.sh elf"), step_index(steps, "portability.sh run"))
        script = (ROOT / "build/ci/portability.sh").read_text(encoding="utf-8")
        for image in ("fedora:45", "debian:stable-slim", "ubuntu:22.04", "alpine:latest"):
            self.assertIn(image, script)
        self.assertNotIn("|| true", script)

    def test_the_bench_workflow_is_manual_read_only_and_on_the_arm_runner(self) -> None:
        text = (WORKFLOWS / "bench.yml").read_text(encoding="utf-8")
        triggers = without_comments(text.split("\njobs:\n", 1)[0])
        self.assertRegex(triggers, r"(?m)^on:\n  workflow_dispatch:\n")
        self.assertNotIn("pull_request", triggers)
        self.assertNotIn("schedule", triggers)
        self.assertRegex(triggers, r"(?m)^permissions: \{\}$")
        job = split_jobs(text)["bench"]
        self.assertEqual(runners_of(job), {ARM_RUNNER})
        self.assertEqual(permissions_of(job), {"contents": "read"})
        self.assertIsNone(re.search(r"(?m)^\s+credentials:", job))
        self.assertNotIn("secrets.", job)
        self.assertEqual(with_of(next(step for step in steps_of(job) if "actions/checkout@" in step))["persist-credentials"], "false")
        self.assertRegex(job, r"(?m)^        shell: bash$")

    def test_only_the_prune_job_may_write_actions(self) -> None:
        writers = {name for name, job in split_jobs(CI).items() if re.search(r"^      actions: write$", job, flags=re.MULTILINE)}
        self.assertEqual(writers, {"prune-caches"})

    def test_the_prune_job_follows_the_cache_saves_on_pushes(self) -> None:
        jobs = split_jobs(CI)
        prune = jobs["prune-caches"]
        savers = ("check", "flatpak")
        self.assertLessEqual(set(savers), set(needs_of(prune)))

        condition = condition_of(prune)
        self.assertIsNotNone(condition)
        self.assertIn("!cancelled()", condition)
        self.assertIn("github.event_name == 'push'", condition)

        calls = [step for step in steps_of(prune) if "prune_caches.py" in run_of(step)]
        self.assertEqual(len(calls), 1 + len(FLATPAK_ARCHES))
        prefixes = set()
        for step in calls:
            with self.subTest(step=run_of(step).strip()):
                self.assertRegex(step, r"(?m)^\s*continue-on-error: true$")
                prefixes.add(re.search(r"prune_caches\.py (\S+) \d+", run_of(step)).group(1))

        saved = [key for name in savers for step in steps_of(jobs[name]) if "uses: actions/cache/save@" in step
                 for key in re.findall(r"^          key: (.*)$", step, flags=re.MULTILINE)]
        self.assertEqual(len(saved), len(savers))
        # The flatpak job saves one key per leg of its matrix
        saved = [key.replace("${{ matrix.arch }}", arch) for key in saved for arch in (FLATPAK_ARCHES if "${{ matrix.arch }}" in key else [""])]
        self.assertEqual(len(saved), 1 + len(FLATPAK_ARCHES))
        for prefix in prefixes:
            with self.subTest(prefix=prefix):
                self.assertTrue(any(key.startswith(prefix) for key in saved), "no cache is saved under this prefix")
        for key in saved:
            with self.subTest(key=key):
                self.assertTrue(any(key.startswith(prefix) for prefix in prefixes), "a cache saved under no pruned prefix")
        for name in savers:
            with self.subTest(job=name):
                self.assertFalse(any("prune_caches.py" in run_of(step) for step in steps_of(jobs[name])))

    def test_the_linters_of_the_gates_are_pinned_and_checked_in_the_build_image(self) -> None:
        for tool in LINTERS:
            with self.subTest(tool=tool):
                self.assertRegex(CONTAINERFILE, rf"(?m)^ARG {tool}_VERSION=\d+\.\d+\.\d+$")
                # One checksum per arch, since the image is built natively on both
                sums = [re.search(rf"(?m)^ARG {tool}_SHA256_{arch}=((?!0{{64}})[0-9a-f]{{64}})$", CONTAINERFILE) for arch in ("X86_64", "AARCH64")]
                self.assertTrue(all(sums))
                self.assertNotEqual(sums[0].group(1), sums[1].group(1))
                check = CONTAINERFILE.index(f'echo "${tool.lower()}_sha  ')
                self.assertIn("| sha256sum -c -", CONTAINERFILE[check:].split("\n", 1)[0])
                unpack = CONTAINERFILE.index("tar ", check)
                self.assertLess(check, unpack)
        # check.sh runs them, so a local run and CI lint alike; ci.yml downloads none of its own
        for command in ("shellcheck -x --severity=warning", "actionlint", "zizmor --offline --config .github/zizmor.yml .github/workflows"):
            with self.subTest(command=command):
                self.assertIn(command, CHECK)
        scripts = "".join(run_of(step) for job in split_jobs(CI).values() for step in steps_of(job)).lower()
        for tool in LINTERS:
            with self.subTest(tool=tool):
                self.assertNotIn(tool.lower(), scripts)

    def test_rustup_init_is_checked_before_it_runs(self) -> None:
        self.assertRegex(CONTAINERFILE, r"(?m)^ARG RUSTUP_VERSION=\d+\.\d+\.\d+$")
        sums = [re.search(rf"(?m)^ARG RUSTUP_SHA256_{arch}=((?!0{{64}})[0-9a-f]{{64}})$", CONTAINERFILE) for arch in ("X86_64", "AARCH64")]
        self.assertTrue(all(sums))
        self.assertNotEqual(sums[0].group(1), sums[1].group(1))
        check = CONTAINERFILE.index('echo "$rustup_sha  $dir/rustup-init" | sha256sum -c -')
        self.assertLess(check, CONTAINERFILE.index('"$dir/rustup-init" -y'))
        self.assertIn("https://static.rust-lang.org/rustup/archive/$RUSTUP_VERSION/", CONTAINERFILE)

    def test_the_gates_job_lets_git_read_the_checkout(self) -> None:
        # gates runs git in its job container, as root on the runner's checkout
        steps = steps_of(split_jobs(CI)["gates"])
        self.assertLess(step_index(steps, 'git config --global --add safe.directory "$GITHUB_WORKSPACE"'), step_index(steps, "build/check.sh gates"))

    def test_the_deny_job_checks_the_binary_before_it_unpacks_it_and_runs_in_the_pinned_image(self) -> None:
        job = split_jobs(CI)["deny"]
        self.assertRegex(job, r'DENY_VERSION: "\d+\.\d+\.\d+"')
        self.assertRegex(job, r"DENY_SHA256: (?!0{64})[0-9a-f]{64}\n")
        self.assertIn("ghcr.io/the-beper/kensa-build@sha256:", job)
        install = run_of(next(step for step in steps_of(job) if "cargo-deny" in run_of(step)))
        self.assertLess(install.index("sha256sum -c -"), install.index("tar -xzf"))
        self.assertLess(step_index(steps_of(job), "cargo-deny"), step_index(steps_of(job), "cargo deny --locked check"))
        # The weekly run is the only schedule; it reaches `deny` and `check` through the `code` flag (the schedule case of test_ci_selection), and no other job
        self.assertEqual(len(re.findall(r"(?m)^  schedule:\n    - cron: .*$", CI.split("\njobs:\n", 1)[0])), 1)
        self.assertEqual(condition_of(job), "needs.changes.outputs.code == 'true'")
        self.assertEqual(condition_of(split_jobs(CI)["check"]), condition_of(job))

    def test_the_check_job_scales_the_random_input_only_on_weekly_and_manual_runs_and_saves_its_cache_only_on_pushes(self) -> None:
        job = split_jobs(CI)["check"]
        env = dict(re.findall(r"^      ([A-Z_]+): (.*)$", re.search(r"^    env:\n((?:      .*\n)+)", job, flags=re.MULTILINE).group(1), flags=re.MULTILINE))
        long_run = r"\(github\.event_name == 'schedule' \|\| github\.event_name == 'workflow_dispatch'\)"
        self.assertRegex(env["KENSA_FUZZ_ROUNDS"], rf"^\${{{{ {long_run} && '100' \|\| '1' }}}}$")
        self.assertRegex(env["KENSA_FUZZ_SEED"], rf"^\${{{{ {long_run} && github\.run_number \|\| '0' }}}}$")
        # The values reach the tests through env: nothing in a script interpolates them or the event
        self.assertNotIn("${{", "".join(run_of(step) for step in steps_of(job)))
        # No other job sets them, and the cache is saved only on a push, so a long run adds none
        for name, other in split_jobs(CI).items():
            if name != "check":
                with self.subTest(job=name):
                    self.assertNotIn("KENSA_FUZZ", other)
        save = next(step for step in steps_of(job) if "uses: actions/cache/save@" in step)
        self.assertRegex(save, r"(?m)^        if: always\(\) && github\.event_name == 'push'$")

    def test_the_images_workflow_builds_the_build_and_flatpak_images_only(self) -> None:
        build = split_jobs((WORKFLOWS / "images.yml").read_text(encoding="utf-8"))["build"]
        self.assertEqual({row["image"] for row in matrix_rows(build)}, {"kensa-build", "kensa-flatpak"})
        for row in matrix_rows(build):
            with self.subTest(row=row):
                self.assertTrue((ROOT / row["file"]).is_file())
                self.assertEqual(Path(row["file"]).parent.as_posix(), row["context"])

    def test_required_waits_for_every_job_that_can_fail_the_run(self) -> None:
        jobs = split_jobs(CI)
        required = jobs["required"]
        self.assertEqual(condition_of(required), "always()")
        flag_of = dict(re.findall(r'^ {14}"([a-z-]+)": "([a-z]+)",$', run_of(steps_of(required)[0]), flags=re.MULTILINE))
        self.assertEqual(needs_of(required), ["changes", *flag_of])
        # Every job but the pruning, whose steps never fail, and `required` itself
        self.assertEqual(set(jobs) - {"prune-caches", "required"}, {"changes", *flag_of})
        outputs = set(re.findall(r"^      ([a-z]+): \$\{\{ steps\.changes\.outputs\.\1 \}\}$", jobs["changes"], flags=re.MULTILINE))
        self.assertEqual(set(flag_of.values()), outputs)


if __name__ == "__main__":
    unittest.main()
