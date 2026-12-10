#!/bin/sh
# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
# Every automated check, the same list locally and in CI; it needs the build image, so run it locally as build/build-env.sh build/check.sh
set -eu
cd "$(dirname "$0")/.."
export QT_QPA_PLATFORM="${QT_QPA_PLATFORM:-offscreen}"

usage() {
    cat >&2 <<'EOF'
usage: build/check.sh [gates|build|asan]

  gates   the checks that need no build: C++ and Rust format, cppcheck, metainfo and desktop file, translations, Python tests, REUSE, shell scripts, workflows, pins and the protocol field check
  build   Clippy, the Rust tests, the crate licenses, the CMake build with its tests, and qmllint
  asan    the C++ tests, the UI tests included, built and run separately under AddressSanitizer and UndefinedBehaviorSanitizer; much slower than build

With no argument, gates and build run, the gates first. CI runs them as two jobs side by side. The asan phase is neither part of the default run nor of CI.
EOF
    exit 2
}
step() { printf '\n== %s\n' "$*"; }

[ "$#" -le 1 ] || usage
phase=${1:-all}
case $phase in
    all | gates | build | asan) ;;
    *) usage ;;
esac

# Below the core count, so that a development machine or a runner keeps a core for everything else
jobs=$(($(nproc) - 1))
[ "$jobs" -ge 1 ] || jobs=1
export CMAKE_BUILD_PARALLEL_LEVEL="${CMAKE_BUILD_PARALLEL_LEVEL:-$jobs}" CARGO_BUILD_JOBS="${CARGO_BUILD_JOBS:-$jobs}"

if [ "$phase" = all ] || [ "$phase" = gates ]; then
    step "Format (C++)"
    cpp_sources=$(find src tests \( -name '*.cpp' -o -name '*.h' \))
    # One path per argument: the word splitting is the point
    # shellcheck disable=SC2086
    clang-format --dry-run -Werror $cpp_sources

    step "Static analysis (cppcheck)"
    # Qt's value getters (implicit sharing) and moc-only macros pass; a verified false positive carries an inline suppression that says why, and CONTRIBUTING.md (Checks) explains the ids switched off here
    # shellcheck disable=SC2086
    cppcheck --language=c++ --library=qt --enable=style --inline-suppr --error-exitcode=1 -q -j "$jobs" \
        --suppress=returnByReference --suppress=unusedStructMember --suppress=useStlAlgorithm \
        --suppress=shadowFunction --suppress=functionStatic --suppress=knownConditionTrueFalse \
        '--suppress=redundantAssignment:tests/*' '--suppress=unreadVariable:tests/*' $cpp_sources

    step "Format (Rust)"
    cargo fmt --all --check

    step "Metainfo and desktop file"
    xmllint --noout data/*.metainfo.xml
    appstreamcli validate --no-net data/*.metainfo.xml
    desktop-file-validate data/io.github.the_beper.Kensa.desktop

    step "Translations"
    po/extract.sh --check
    python3 scripts/po.py status --strict
    while read -r l || [ -n "$l" ]; do
        [ -n "$l" ] || continue
        msgfmt -c --statistics -o /dev/null "po/$l.po"
    done < po/LINGUAS

    step "Python tests"
    python3 -m unittest discover -s scripts -p 'test_*.py' -v
    python3 -m unittest discover -s tests -p 'test_*.py' -v
    python3 -m unittest discover -s tests/tooling -p 'test_*.py' -v

    step "REUSE"
    reuse lint

    step "Shell scripts and workflows"
    find build scripts po -name '*.sh' -exec shellcheck -x --severity=warning {} +
    actionlint
    zizmor --offline --config .github/zizmor.yml .github/workflows

    step "Pins"
    python3 -I build/release/verify_action_pins.py
    python3 -I build/release/verify_runtime_pins.py
    python3 -I build/release/verify_flatpak_permissions.py

    step "Protocol fields"
    python3 -I protocol/check_fields.py
fi

if [ "$phase" = all ] || [ "$phase" = build ]; then
    step "Clippy"
    cargo clippy --locked --all-targets --all-features -- -D warnings

    step "Rust tests"
    cargo test --locked --all-features
    # The helper that the test above built, for the C++ test that runs it (the checkout's target folder, which cargo uses unless told otherwise)
    KENSA_HELPER="$PWD/target/debug/kensa-helper"
    [ -x "$KENSA_HELPER" ] || { echo "cargo test did not build $KENSA_HELPER" >&2; exit 1; }
    export KENSA_HELPER

    step "Crate licenses"
    # The notices of the linked crates, shipped with the app, must match Cargo.lock
    cargo fetch --locked
    python3 build/crate_licenses.py --check

    step "Build and tests"
    # One build tree per checkout, so that worktrees never share one; build/stress.sh runs the tests of this tree
    bdir=$(build/build-dir.sh check)
    set --
    if command -v ccache >/dev/null 2>&1; then
        export CCACHE_DIR="${CCACHE_DIR:-/buildtmp/ccache}"
        set -- -DCMAKE_CXX_COMPILER_LAUNCHER=ccache
    fi
    cmake -S . -B "$bdir" -G Ninja -DBUILD_TESTING=ON "$@"
    if command -v ccache >/dev/null 2>&1; then ccache -z >/dev/null; fi
    cmake --build "$bdir"
    if command -v ccache >/dev/null 2>&1; then ccache -s; fi
    tests=${CTEST_PARALLEL_LEVEL:-$jobs}
    if ! ctest --test-dir "$bdir" --output-on-failure --timeout 900 -j "$tests"; then
        [ -n "${CI:-}" ] || exit 1
        echo "::warning::Tests failed and are rerun once: a test that passes now is a flake to fix"
        ctest --test-dir "$bdir" --rerun-failed --no-tests=error --output-on-failure --timeout 900 -j "$tests"
    fi

    step "qmllint"
    qml_sources=$(find src/qml -name '*.qml' 2>/dev/null || true)
    [ -n "$qml_sources" ] || { echo "no QML source files found" >&2; exit 1; }
    # qmllint sees only the files the QML module lists: an unregistered file would be skipped without a word
    for qml in $qml_sources; do
        grep -q "$qml" CMakeLists.txt || { echo "$qml is not registered in CMakeLists.txt" >&2; exit 1; }
    done
    cmake --build "$bdir" --target kensa_ui_qmllint
fi

if [ "$phase" = asan ]; then
    step "AddressSanitizer and UndefinedBehaviorSanitizer"
    printf 'int main(void) { return 0; }\n' | gcc -fsanitize=address,undefined -x c - -o /dev/null ||
        { echo "gcc cannot link -fsanitize=address,undefined: the build image lacks libasan or libubsan, rebuild it from build/Containerfile" >&2; exit 1; }
    adir=$(build/build-dir.sh asan)
    set --
    if command -v ccache >/dev/null 2>&1; then
        export CCACHE_DIR="${CCACHE_DIR:-/buildtmp/ccache}"
        set -- -DCMAKE_CXX_COMPILER_LAUNCHER=ccache
    fi
    flags="-fsanitize=address,undefined -fno-omit-frame-pointer -g -O1"
    cmake -S . -B "$adir" -G Ninja -DBUILD_TESTING=ON "-DCMAKE_CXX_FLAGS=$flags" "$@"
    cmake --build "$adir"
    # The helper for helper_real, built unsanitized and up to date, since the test skips outside CI without it
    cargo build --locked --all-features
    KENSA_HELPER="$PWD/target/debug/kensa-helper"
    [ -x "$KENSA_HELPER" ] || { echo "cargo build did not build $KENSA_HELPER" >&2; exit 1; }
    export KENSA_HELPER
    export ASAN_OPTIONS="detect_stack_use_after_return=1:strict_string_checks=1"
    export UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1"
    # The sanitizers slow the UI tests down, as a loaded runner does
    export KENSA_TEST_TIMEOUT_SCALE="${KENSA_TEST_TIMEOUT_SCALE:-3}"
    ctest --test-dir "$adir" --output-on-failure --timeout 1800 -j "${CTEST_PARALLEL_LEVEL:-$jobs}"
fi
