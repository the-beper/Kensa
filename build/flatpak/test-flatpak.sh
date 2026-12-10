#!/bin/sh
# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
set -eu
root=$(cd "$(dirname "$0")/../.." && pwd)
image=localhost/kensa-flatpak:fedora45

usage() {
    cat <<'EOF'
usage: build/flatpak/test-flatpak.sh dist/Kensa-<arch>.flatpak

Smoke test of a bundle that build/flatpak/build-flatpak.sh built, in a throw-away container with no desktop (offscreen Qt, a private session bus): installs it with non-default XDG folders and checks the version, the installed grants against the reviewed list, the icons at every size, the license files, the helper (static, aligned for 64 KiB pages on aarch64, its self-test in the sandbox), the start-up, the start modes of the helper, the hand-over of a second launch and the data folder. The app starts twice with its kensa.* logging on: without the --talk-name=org.freedesktop.Flatpak grant it must report the missing grant, run the helper in the sandbox and apply a sample with the system part; with the grant it must reach a helper in any mode, and the mode reached is printed as information. The host data, portals and theming need a real session and are untested here.

KENSA_EXPECT_VERSION is the version --version must print, the one of CMakeLists.txt by default.
EOF
}

if [ ! -e /run/.containerenv ]; then
    case "${1:-}" in
        -h | --help) usage; exit 0 ;;
    esac
    [ "$#" -eq 1 ] || { usage >&2; exit 2; }
    bundle=$(readlink -f "$1")
    [ -f "$bundle" ] || { echo "no bundle at $1" >&2; exit 1; }
    [ "$(podman info --format '{{.Host.Security.Rootless}}')" = true ] || { echo "test-flatpak.sh needs rootless podman" >&2; exit 1; }
    podman image exists "$image" || { echo "no $image image: run build/flatpak/build-flatpak.sh first" >&2; exit 1; }
    version=${KENSA_EXPECT_VERSION:-$(sed -n 's/^project(kensa VERSION \([0-9.]*\).*/\1/p' "$root/CMakeLists.txt")}
    [ -n "$version" ] || { echo "no version in CMakeLists.txt" >&2; exit 1; }
    # The runtime and the pinned commits live in the build volume (kensa-flatpak), so the smoke mounts it and installs the bundle into the system installation: a --user install would have to pull the runtime from a remote, which a throw-away HOME cannot offer. The inner script checks the pins before and after, so a smoke can never move them
    exec podman run --rm --security-opt unmask=ALL --cap-add SYS_ADMIN --cap-add NET_ADMIN --security-opt label=disable \
        --device /dev/fuse -e "KENSA_EXPECT_VERSION=$version" -v kensa-flatpak:/var/lib/flatpak \
        -v "$bundle:/bundle.flatpak:ro" -v "$root/build/flatpak/test-flatpak.sh:/test.sh:ro" \
        -v "$root/build/flatpak/runtime-pins.conf:/runtime-pins.conf:ro" \
        -v "$root/build/license-files.txt:/license-files.txt:ro" \
        -v "$root/build/flatpak/io.github.the_beper.Kensa.yml:/manifest.yml:ro" \
        -v "$root/build/release/verify_flatpak_permissions.py:/verify-permissions.py:ro" \
        -v "$root/data/icons:/icons:ro" \
        "$image" sh -c 'mkdir -p -m 700 /run/user/0 && exec dbus-run-session -- /test.sh /bundle.flatpak'
fi

# The smoke test consumes the pinned commits of the build; in the container the file is mounted read-only next to /test.sh
# shellcheck source=build/flatpak/runtime-pins.conf
. "$(dirname "$0")/runtime-pins.conf"
# The OSTree commits differ per arch: the host's are picked, and an arch without pins stops here
arch=$(flatpak --default-arch)
case $arch in "" | *[!a-z0-9_]*) echo "unexpected Flatpak arch '$arch'" >&2; exit 1 ;; esac
sdk_pin=$(eval "printf %s \"\${sdk_commit_$arch-}\"")
platform_pin=$(eval "printf %s \"\${platform_commit_$arch-}\"")
[ -n "$sdk_pin" ] && [ -n "$platform_pin" ] || { echo "build/flatpak/runtime-pins.conf has no runtime commits for $arch" >&2; exit 1; }
assert_pin() { [ "$(flatpak info --system --show-commit "$1")" = "$2" ] || { echo "$1 is not at the pinned commit $2" >&2; exit 1; }; }
assert_pins() {
    assert_pin "$sdk" "$sdk_pin"
    assert_pin "$platform" "$platform_pin"
}
assert_pins

id=io.github.the_beper.Kensa
fail() { echo "FAIL: $*" >&2; exit 1; }
HOME=$(mktemp -d)
export HOME
trap 'flatpak kill "$id" 2>/dev/null; rm -rf "$HOME"' EXIT
export XDG_DATA_HOME="$HOME"/xdg-data XDG_CONFIG_HOME="$HOME"/xdg-config
export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
mkdir -p "$XDG_DATA_HOME" "$XDG_CONFIG_HOME"

# --no-deps: the runtime is already at the pinned commits, and pulling anything here would move the pins the build script then refuses. --reinstall keeps the smoke idempotent against leftovers of a previous run in the shared volume
flatpak install --system -y --noninteractive --reinstall --no-deps --bundle "$1" >/dev/null 2>&1 || fail "install"
# The shared volume keeps the app of earlier runs, and the commands below name no branch: they must reach this bundle
flatpak make-current --system "$id" stable || fail "make-current"
echo "ok: installed"
assert_pins

# The grants of the installed bundle, not only those of the manifest: the source gate cannot see a grant that the build adds
flatpak info --system --show-metadata "$id" >"$HOME/bundle-metadata" || fail "read bundle metadata"
python3 -I /verify-permissions.py --manifest /manifest.yml \
    --metadata "$HOME/bundle-metadata" --arch "$arch" || fail "installed Flatpak sandbox differs from approved permissions"
echo "ok: installed sandbox permissions match reviewed policy"

# Every icon of data/icons at every size, as it is in the checkout
install_root=$(flatpak info --system --show-location "$id") || fail "read installed Flatpak location"
icons=$install_root/files/share/icons/hicolor
for icon in $(cd /icons/hicolor && find . -type f | sort); do
    icon=${icon#./}
    cmp -s "/icons/hicolor/$icon" "$icons/$icon" || fail "the icon $icon is not installed as it is in data/icons"
done
[ -s "$icons/128x128/apps/$id.png" ] && [ -s "$icons/256x256/apps/$id.png" ] || fail "missing raster application icon"
echo "ok: every icon size is installed"

out=$(flatpak run --env=QT_QPA_PLATFORM=offscreen "$id" --version 2>&1) || fail "--version failed: $out"
printf '%s\n' "$out" | grep -qxF -e "Kensa $KENSA_EXPECT_VERSION" -e "Kensa: $KENSA_EXPECT_VERSION" \
    -e "kensa $KENSA_EXPECT_VERSION" -e "kensa: $KENSA_EXPECT_VERSION" \
    || fail "--version is not $KENSA_EXPECT_VERSION: $out"
echo "ok: version $KENSA_EXPECT_VERSION"

# The notices of build/license-files.txt, which the CMake install puts next to the app
for f in $(grep -v '^#' /license-files.txt); do
    [ -s "$install_root/files/share/licenses/$id/${f##*/}" ] || fail "license file ${f##*/} missing inside the app"
done
echo "ok: license files"

# The helper runs on the host, where no runtime is mounted: it must need no program interpreter and no shared library, and on aarch64 its segments must suit kernels with 64 KiB pages
helper=$install_root/files/libexec/kensa-helper
[ -f "$helper" ] && [ -x "$helper" ] || fail "no executable helper at /app/libexec/kensa-helper"
headers=$(readelf -lW "$helper") || fail "readelf cannot read the helper"
if printf '%s\n' "$headers" | awk '$1 == "INTERP" { found = 1 } END { exit !found }'; then
    fail "the helper asks for a program interpreter"
fi
if readelf -dW "$helper" | grep -q '(NEEDED)'; then
    fail "the helper needs shared libraries: $(readelf -dW "$helper" | grep '(NEEDED)')"
fi
echo "ok: the helper is static"
if [ "$arch" = aarch64 ]; then
    aligns=$(printf '%s\n' "$headers" | awk '$1 == "LOAD" { print $NF }' | sort -u)
    [ "$aligns" = 0x10000 ] || fail "the helper's LOAD segments are aligned to $aligns, not 0x10000"
    echo "ok: the helper's segments are aligned to 64 KiB"
fi
out=$(flatpak run --command=/app/libexec/kensa-helper "$id" --version 2>&1) || fail "the helper's --version failed: $out"
[ "$out" = "kensa-helper $KENSA_EXPECT_VERSION" ] || fail "the helper's --version is not $KENSA_EXPECT_VERSION: $out"
out=$(flatpak run --command=/app/libexec/kensa-helper "$id" self-test 2>&1) || fail "the helper's self-test failed: $out"
printf '%s\n' "$out" | grep -qx "arch=$arch" || fail "the helper's self-test does not name the arch $arch: $out"
printf '%s\n' "$out" | grep -qx "flatpak_sandbox=yes" || fail "the helper's self-test does not see the sandbox: $out"
echo "ok: the helper's version and self-test in the sandbox"

# The app starts offscreen (a real Plasma session would raise a window; here KDBusService only has to own the name) with the kensa.* log categories on, which the start modes of the helper are read from
owned() {
    gdbus call --session --dest org.freedesktop.DBus --object-path /org/freedesktop/DBus \
        --method org.freedesktop.DBus.NameHasOwner "$id" 2>/dev/null | grep -q true
}
# The log without the line of every sample, which a run writes each second
show_log() { grep -v 'the sample [0-9][0-9]* is applied, ' "$1" | head -n 80 >&2; }
# wait_for LOG PATTERN SECONDS: the pattern (a basic regular expression) in the log within SECONDS, and no longer than the app lives
wait_for() {
    for _ in $(seq "$3"); do
        grep -q -e "$2" "$1" && return 0
        owned || return 1
        sleep 1
    done
    return 1
}
# start_app LOG [FLATPAK RUN OPTION...]: starts the app and waits for its name
start_app() {
    log=$1
    shift
    flatpak run --env=QT_QPA_PLATFORM=offscreen '--env=QT_LOGGING_RULES=kensa.*=true' "$@" "$id" >"$log" 2>&1 &
    for _ in $(seq 30); do owned && break; sleep 1; done
    owned || { show_log "$log"; fail "the app did not own $id"; }
}
# KDBusService takes the name before the QML loads, so the log is read only after a hello, which the QML load precedes
check_log() {
    if grep -q "QQmlApplicationEngine failed to load component" "$1"; then
        show_log "$1"
        fail "a QML file failed to load"
    fi
    echo "ok: no fatal QML errors ($2)"
}
# stop_app LOG: the name is free again once the sandbox is gone, so the next start cannot meet the previous instance
stop_app() {
    flatpak kill "$id" || { show_log "$1"; fail "no running instance to stop"; }
    for _ in $(seq 30); do owned || return 0; sleep 1; done
    show_log "$1"
    fail "the app still owns $id after flatpak kill"
}
# The waits for the helper are generous: the aarch64 runner is slow, and the first sample comes after the hello
helper_wait=90

# Without the grant the host start is refused and the app runs the helper in the sandbox
sandboxed=$HOME/sandboxed.log
start_app "$sandboxed" --no-talk-name=org.freedesktop.Flatpak
# A sample implies the hello, so one wait covers both; the checks after it name what is missing
wait_for "$sandboxed" 'the sample [0-9][0-9]* is applied, with the system part' "$helper_wait" \
    || { show_log "$sandboxed"; fail "without the grant no sample with the system part was applied"; }
grep -q 'no helper on the host (NoGrant): running it in the sandbox' "$sandboxed" \
    || { show_log "$sandboxed"; fail "without the grant the app did not report the missing grant"; }
grep -q 'the helper [0-9][0-9]* answers: version .*, mode sandboxed,' "$sandboxed" \
    || { show_log "$sandboxed"; fail "without the grant the helper did not answer in mode sandboxed"; }
check_log "$sandboxed" "without the grant"
echo "ok: without the grant the helper runs in the sandbox and its samples are applied"
stop_app "$sandboxed"

# With the grant the helper starts through the Flatpak session helper. In this container that may reach a host helper or fall back to the sandbox, and neither fails the test: only a start where no helper answers does
granted=$HOME/granted.log
start_app "$granted"
echo "ok: single instance owns $id"
wait_for "$granted" 'the helper [0-9][0-9]* answers: version ' "$helper_wait" \
    || { show_log "$granted"; fail "with the grant no helper answered"; }
check_log "$granted" "with the grant"
line=$(grep -e 'the helper [0-9][0-9]* answers: version ' "$granted" | tail -n 1)
case $line in
    *", mode host,"*) mode=host ;;
    *", mode sandboxed,"*) mode=sandboxed ;;
    *) show_log "$granted"; fail "the hello names no known mode: $line" ;;
esac
echo "ok: with the grant a helper answers in mode $mode"
echo "info: the start with the grant reached mode $mode; the host lines of its log follow"
grep -e 'kensa.core.host: ' "$granted" | grep -v 'the sample [0-9][0-9]* is applied, ' | sed 's/^/info: /'

# A second launch hands over to the running instance and exits within the timeout
timeout 30 flatpak run --env=QT_QPA_PLATFORM=offscreen "$id" >/dev/null 2>&1 \
    || { show_log "$granted"; fail "the second launch did not hand over"; }
echo "ok: second launch hands over"
stop_app "$granted"

# A Flatpak app keeps its data in its own folder under ~/.var/app, whatever the host's XDG folders say
[ -d "$HOME/.var/app/$id" ] || fail "no data folder at ~/.var/app/$id"
echo "ok: the data folder is ~/.var/app/$id"
assert_pins
echo "done"
