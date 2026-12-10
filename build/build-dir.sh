#!/bin/sh
# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
set -eu

usage() {
    cat <<'USAGE'
Usage: build/build-dir.sh [check|dev|dev-release|gnu-static|stress|asan]

Prints a build directory of this checkout on the build volume: /buildtmp/<checkout folder>-<hash of its path>/<kind>, check by default. build/check.sh, build/dev-run.sh, build/stress.sh and build/flatpak/gnu-static-fallback.sh use it, so two checkouts or worktrees never build over each other, even when their folders have the same name. The compiler cache stays shared. The path is the same on the host and in the build container, which mounts the checkout at its own path.
USAGE
}

case ${1:-check} in
    -h | --help) usage; exit 0 ;;
    check | dev | dev-release | gnu-static | stress | asan) kind=${1:-check} ;;
    *) usage >&2; exit 2 ;;
esac
# The logical path, as build/build-env.sh mounts it
root=$(cd "$(dirname "$0")/.." && pwd)
hash=$(printf '%s' "$root" | cksum | cut -d ' ' -f 1)
printf '/buildtmp/%s-%x/%s\n' "$(basename "$root")" "$hash" "$kind"
