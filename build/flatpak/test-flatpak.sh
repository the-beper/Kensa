#!/bin/sh
# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
set -eu
root=$(cd "$(dirname "$0")/../.." && pwd)
image=localhost/kensa-flatpak:fedora45

usage() {
    cat <<'EOF'
usage: build/flatpak/test-flatpak.sh dist/Kensa-<arch>.flatpak

Smoke test of a bundle that build/flatpak/build-flatpak.sh built, in a throw-away container with no desktop (offscreen Qt, a private session bus): installs it with non-default XDG folders and checks the version, the installed grants against the reviewed list, the icons at every size, the license files, the helper (static, aligned for 64 KiB pages on aarch64, its self-test in the sandbox), the start-up, the hand-over of a second launch and the data folder. The host data, portals and theming need a real session and are untested here.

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

# Start the app offscreen (a real Plasma session would raise a window; here KDBusService only has to own the name) and check the bus and the log for fatal QML errors
flatpak run --env=QT_QPA_PLATFORM=offscreen "$id" >"$HOME/app.log" 2>&1 &
owned() {
    gdbus call --session --dest org.freedesktop.DBus --object-path /org/freedesktop/DBus \
        --method org.freedesktop.DBus.NameHasOwner "$id" 2>/dev/null | grep -q true
}
for _ in $(seq 20); do owned && break; sleep 1; done
owned || { cat "$HOME/app.log"; fail "the app did not own $id"; }
echo "ok: single instance owns $id"

if grep -q "QQmlApplicationEngine failed to load component" "$HOME/app.log"; then
    cat "$HOME/app.log"
    fail "a QML file failed to load"
fi
echo "ok: no fatal QML errors"

# A second launch hands over to the running instance and exits within the timeout
timeout 30 flatpak run --env=QT_QPA_PLATFORM=offscreen "$id" >/dev/null 2>&1 || fail "the second launch did not hand over"
echo "ok: second launch hands over"
flatpak kill "$id"

# A Flatpak app keeps its data in its own folder under ~/.var/app, whatever the host's XDG folders say
[ -d "$HOME/.var/app/$id" ] || fail "no data folder at ~/.var/app/$id"
echo "ok: the data folder is ~/.var/app/$id"
assert_pins
echo "done"
