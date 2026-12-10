#!/bin/sh
# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)

usage() {
    cat <<'EOF'
usage: build/stress.sh [--runs=N] [--parallel=P] TEST [FUNCTION...]

Builds the test executable TEST (test_ui_shell, for example) in the build tree of build/check.sh, runs it N times (12 by default), P at a time (6 by default), each run offscreen on a private session bus under nice, and prints how many runs passed and the failing functions. FUNCTION picks test functions, all of them by default. A run that passes fewer than N times fails the script.

It runs in the build image, through build/build-env.sh when started outside it, and keeps the logs of every run in the stress folder of build/build-dir.sh, under TEST/.
EOF
}

case "${1:-}" in
    -h | --help) usage; exit 0 ;;
esac
[ -e /run/.containerenv ] || exec "$root/build/build-env.sh" "$root/build/stress.sh" "$@"

runs=12
parallel=6
while [ "$#" -gt 0 ]; do
    case $1 in
        --runs=*) runs=${1#--runs=} ;;
        --parallel=*) parallel=${1#--parallel=} ;;
        -*) usage >&2; exit 2 ;;
        *) break ;;
    esac
    shift
done
[ "$#" -ge 1 ] || { usage >&2; exit 2; }
for value in "$runs" "$parallel"; do
    case $value in
        "" | *[!0-9]*) value=0 ;;
    esac
    [ "$value" -ge 1 ] || { echo "--runs and --parallel take a number above zero" >&2; exit 2; }
done
test=$1
shift
case $test in
    "" | *[!A-Za-z0-9_]*) echo "unexpected test executable name '$test'" >&2; exit 2 ;;
esac

# The build tree of build/check.sh
bdir=$("$root/build/build-dir.sh" check)
[ -f "$bdir/build.ninja" ] || { echo "no build tree at $bdir: run build/check.sh build first" >&2; exit 1; }
cmake --build "$bdir" --target "$test"
out=$("$root/build/build-dir.sh" stress)/$test
rm -rf "$out"
mkdir -p "$out"

export QT_QPA_PLATFORM=offscreen
# Each run gets its own session bus, so that parallel runs never meet on a bus name; the run number comes from seq, the rest are arguments
# shellcheck disable=SC2016
seq "$runs" | xargs -P "$parallel" -I{} sh -c '
    run=$1 out=$2
    shift 2
    status=0
    timeout -k 10 900 nice -n 19 dbus-run-session -- "$@" >"$out/$run.log" 2>&1 || status=$?
    echo "$status" >"$out/$run.rc"
' stress {} "$out" "$bdir/bin/$test" "$@"

passed=$(grep -lx 0 "$out"/*.rc | wc -l)
echo "$test: $passed of $runs runs passed (logs in $out)"
grep -h '^FAIL!' "$out"/*.log | cut -c1-200 | sort | uniq -c | sort -rn | head -n 10
[ "$passed" -eq "$runs" ]
