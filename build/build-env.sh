#!/bin/sh
# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
# Runs a command, or an interactive shell, in the build image (build/Containerfile), and builds the image first when it is missing; CI runs the same image from ghcr (images.yml)
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
image=${KENSA_BUILD_IMAGE:-localhost/kensa-build:fedora45}

podman image exists "$image" || podman build -t "$image" -f "$root/build/Containerfile" "$root/build"

tty=; [ -t 0 ] && tty=-t

[ "$#" -eq 0 ] && set -- bash
set -- "$image" "$@"
# The parallelism and the test settings a caller sets reach the container; unset, they stay unset
for name in CARGO_BUILD_JOBS CMAKE_BUILD_PARALLEL_LEVEL CTEST_PARALLEL_LEVEL KENSA_TEST_TIMEOUT_SCALE QT_LOGGING_RULES; do
    eval "present=\${$name+x}"
    if [ -n "$present" ]; then set -- "--env=$name" "$@"; fi
done

# The keep-id user has the checkout as its home: the caches go to the build volume (XDG_CACHE_HOME here, CARGO_HOME in the image) and no bytecode is written, so none of them lands in the checkout
exec podman run --rm -i $tty --userns=keep-id --network=host --security-opt label=disable \
    -e QT_QPA_PLATFORM=offscreen \
    -e LANG=C.UTF-8 \
    -e XDG_CACHE_HOME=/buildtmp/cache \
    -e PYTHONDONTWRITEBYTECODE=1 \
    -v "$root:$root" -w "$root" \
    -v kensa-buildtmp:/buildtmp \
    "$@"
