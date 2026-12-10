#!/bin/sh
# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
# Not representative of the Flatpak: the container has its own Mesa and Qt, no portals and a private session bus instead of the desktop's
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
image=localhost/kensa-dev:fedora45

usage() {
    cat <<'EOF'
usage: build/dev-run.sh [--release] [--shots=STEP,...] [kensa options...]

Builds the development tree of this checkout (the dev folder of build/build-dir.sh, in the volume of build/build-env.sh) and the helper with cargo, and runs Kensa from the development image (build/dev.Containerfile) on the desktop's Wayland session, with that helper as its child. Its data lives on a tmpfs, so nothing outlives the run and the Flatpak's ~/.var/app is never read or written.

  --release          build and run a Release tree of its own (the dev-release folder), for timings that a debug build does not give, such as the graph's rebuild time with QT_LOGGING_RULES=kensa.graph.debug=true; the helper stays a debug build
  --shots=STEP,...   render the steps offscreen instead and save one PNG of the window per step in tmp/shots (KENSA_DEV_SIZE=WxH, default 1280x800), then exit: nothing appears on the desktop. The only step is start, the page that opens

KENSA_DEV_NO_BUILD=1 skips the build.
EOF
}

shots=
kind=dev
type=
while [ $# -gt 0 ]; do
    case "$1" in
        --release) kind="dev-release"; type=Release; shift ;;
        --shots=*) shots=${1#--shots=}; shift ;;
        -h | --help) usage; exit 0 ;;
        *) break ;;
    esac
done
runtime=${XDG_RUNTIME_DIR:-}
display=${WAYLAND_DISPLAY:-}
if [ -z "$shots" ] && ! { [ -n "$runtime" ] && [ -n "$display" ] && [ -S "$runtime/$display" ]; }; then
    echo "dev-run.sh needs a Wayland session (WAYLAND_DISPLAY and XDG_RUNTIME_DIR), or --shots" >&2
    exit 1
fi

dev=$("$root/build/build-dir.sh" "$kind")
if [ -z "${KENSA_DEV_NO_BUILD:-}" ]; then
    # Below the core count, as in build/check.sh; build-env.sh passes the variables on
    jobs=$(($(nproc) - 1))
    [ "$jobs" -ge 1 ] || jobs=1
    CMAKE_BUILD_PARALLEL_LEVEL=${CMAKE_BUILD_PARALLEL_LEVEL:-$jobs}
    CARGO_BUILD_JOBS=${CARGO_BUILD_JOBS:-$jobs}
    export CMAKE_BUILD_PARALLEL_LEVEL CARGO_BUILD_JOBS
    # shellcheck disable=SC2016
    "$root/build/build-env.sh" sh -c 'cmake -S "$0" -B "$1" -G Ninja -DBUILD_TESTING=ON -DCMAKE_BUILD_TYPE="$2" >/dev/null && nice -n 19 cmake --build "$1" --target kensa && nice -n 19 cargo build --locked --bin kensa-helper' "$root" "$dev" "$type"
fi

podman image exists "$image" || podman build -t "$image" -f "$root/build/dev.Containerfile" "$root/build"

# The desktop's sockets are mounted under /host-run and named by environment variables: the runtime directory of the app is its own, owned by the user, on the tmpfs
# shellcheck disable=SC2016
set -- "$image" sh -c 'mkdir -p -m 700 /tmp/kensa-dev/run /tmp/kensa-dev/home && exec dbus-run-session -- "$0" "$@"' "$dev/bin/kensa" "$@"
# The colour scheme follows the desktop
kdeglobals=${XDG_CONFIG_HOME:-$HOME/.config}/kdeglobals
if [ -f "$kdeglobals" ]; then
    set -- -v "$kdeglobals:/host-config/kdeglobals:ro" -e XDG_CONFIG_DIRS=/host-config:/etc/xdg "$@"
fi
# The app's own icons are installed by the packages, not by the development tree
set -- -v "$root/data/icons:/host-data/icons:ro" -e XDG_DATA_DIRS=/host-data:/usr/local/share:/usr/share "$@"
helper=$root/target/debug/kensa-helper
if [ -x "$helper" ]; then
    set -- -v "$helper:/opt/kensa-helper:ro" -e KENSA_HELPER=/opt/kensa-helper "$@"
fi

if [ -n "$shots" ]; then
    mkdir -p "$root/tmp/shots"
    # The renders keep the container's own processes, so no host process name reaches a PNG; the totals are the host's in both runs, since /proc/stat and /proc/meminfo are not namespaced
    exec podman run --rm -i --userns=keep-id --network=host --security-opt label=disable \
        --tmpfs /tmp/kensa-dev:rw,mode=1777 \
        -v "$root/tmp/shots:/shots" \
        -v kensa-buildtmp:/buildtmp \
        -e XDG_RUNTIME_DIR=/tmp/kensa-dev/run -e QT_QPA_PLATFORM=offscreen \
        -e HOME=/tmp/kensa-dev/home -e LANG=C.UTF-8 -e QT_STYLE_OVERRIDE=Breeze -e QT_QPA_PLATFORMTHEME=kde -e QT_FONT_DPI -e QT_SCALE_FACTOR -e QT_LOGGING_RULES \
        -e KENSA_DEV_SHOTS=/shots -e "KENSA_DEV_STEPS=$shots" -e "KENSA_DEV_SIZE=${KENSA_DEV_SIZE:-1280x800}" \
        "$@"
fi
# The host's PID and cgroup namespaces show the helper the host's processes and cgroup paths
exec podman run --rm -i --userns=keep-id --network=host --pid=host --cgroupns=host --security-opt label=disable \
    --device /dev/dri \
    --tmpfs /tmp/kensa-dev:rw,mode=1777 \
    -v "$runtime/$display:/host-run/$display" \
    -v kensa-buildtmp:/buildtmp \
    -e XDG_RUNTIME_DIR=/tmp/kensa-dev/run -e WAYLAND_DISPLAY="/host-run/$display" -e QT_QPA_PLATFORM=wayland \
    -e HOME=/tmp/kensa-dev/home -e LANG=C.UTF-8 -e QT_STYLE_OVERRIDE=Breeze -e QT_QPA_PLATFORMTHEME=kde -e QT_FONT_DPI -e QT_SCALE_FACTOR -e QT_LOGGING_RULES \
    "$@"
