#!/bin/sh
# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
set -eu
root=$(cd "$(dirname "$0")/../.." && pwd)
image=localhost/kensa-flatpak:fedora45

usage() {
    cat <<'EOF'
usage: build/flatpak/build-flatpak.sh [flatpak-builder options...]

Builds the OSTree repository dist/flatpak-repo (or $KENSA_FLATPAK_REPO) and the bundle dist/Kensa-<arch>.flatpak for the host's arch (x86_64 or aarch64), branch stable, inside a throw-away rootless podman container, from the files of the checkout that git tracks or would track. The runtime and the SDK, each at the commit of build/flatpak/runtime-pins.conf, live in the podman volume kensa-flatpak; the flatpak-builder state (module cache, sources, ccache) in the volume kensa-flatpak-state, or in the host directory $KENSA_FLATPAK_STATE_DIR, which CI caches between runs. Nothing else lands on the host.
EOF
}

case "${1:-}" in
    -h | --help) usage; exit 0 ;;
esac
[ -f "$root/CMakeLists.txt" ] || { echo "missing required CMakeLists.txt" >&2; exit 1; }

if [ ! -e /run/.containerenv ]; then
    # Rootless podman only: root in the container is then the calling user on the host. No --privileged: bubblewrap, the sandbox of flatpak-builder (and of its icon validation), needs /proc unmasked to mount its own (unmask=ALL) and SYS_ADMIN and NET_ADMIN to create namespaces as container root; without NET_ADMIN, "loopback: Failed RTM_NEWADDR". The capabilities hold inside the container's user namespace only
    [ "$(podman info --format '{{.Host.Security.Rootless}}')" = true ] || { echo "build-flatpak.sh needs rootless podman" >&2; exit 1; }
    podman image exists "$image" || podman build -t "$image" -f "$root/build/flatpak/Containerfile" "$root/build/flatpak"
    # A leading slash makes podman bind the host directory, otherwise it is the name of a volume
    state=kensa-flatpak-state
    if [ -n "${KENSA_FLATPAK_STATE_DIR:-}" ]; then
        state=$(readlink -m "$KENSA_FLATPAK_STATE_DIR")
        mkdir -p "$state"
    fi
    # The build sees only the files git lists, so ignored folders (dist, target, tmp) and the ones .git/info/exclude names are never copied into it. git runs here, where the repository of a worktree is reachable, and the container reads the list on its standard input
    git -C "$root" ls-files -z --cached --others --exclude-standard |
        podman run --rm -i --security-opt unmask=ALL --cap-add SYS_ADMIN --cap-add NET_ADMIN --security-opt label=disable --network=host -e KENSA_FLATPAK_REPO \
            -v kensa-flatpak:/var/lib/flatpak -v "$state:/var/lib/flatpak/builder/state" -v "$root:$root" -w "$root" \
            "$image" "$root/build/flatpak/build-flatpak.sh" "$@"
    exit
fi

cd "$root"
# flatpak-builder runs `git init` for its sources: this names the initial branch and silences git's hint
export GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0=init.defaultBranch GIT_CONFIG_VALUE_0=main
id=io.github.the_beper.Kensa
# The build tree holds symlinks to /run, which on the host leads into the document portal and makes file scanners (editors, language servers) walk the whole home through it: it stays in the volume, not in the checkout
builder=/var/lib/flatpak/builder
repo=$(readlink -m "${KENSA_FLATPAK_REPO:-dist/flatpak-repo}")
# A tracked file deleted in the checkout is still listed: it is skipped
staged=$builder/source
[ ! -t 0 ] || { echo "build-flatpak.sh: run it on the host, which passes the checkout's file list to the container" >&2; exit 1; }
rm -rf "$staged"
mkdir -p "$staged"
tar -C "$root" --null --files-from=- --ignore-failed-read -cf - | tar -C "$staged" -xf -
[ -f "$staged/build/flatpak/$id.yml" ] || { echo "build-flatpak.sh: no file list on standard input; run it on the host, in a git checkout" >&2; exit 1; }

# The crate sources need these two before anything is installed or built
python3 -E -P -c 'import aiohttp, tomlkit' || { echo "build-flatpak.sh: the Flatpak image lacks aiohttp or tomlkit: rebuild it (podman rmi $image)" >&2; exit 1; }
flatpak remote-add --if-not-exists flathub https://dl.flathub.org/repo/flathub.flatpakrepo
# The pins are shared with the smoke test, and build/release/verify_runtime_pins.py checks them against the manifest
# shellcheck source=build/flatpak/runtime-pins.conf
. "$(dirname "$0")/runtime-pins.conf"
# The OSTree commits differ per arch: the host's are picked, and an arch without pins stops here
arch=$(flatpak --default-arch)
case $arch in "" | *[!a-z0-9_]*) echo "unexpected Flatpak arch '$arch'" >&2; exit 1 ;; esac
sdk_pin=$(eval "printf %s \"\${sdk_commit_$arch-}\"")
platform_pin=$(eval "printf %s \"\${platform_commit_$arch-}\"")
[ -n "$sdk_pin" ] && [ -n "$platform_pin" ] || { echo "build/flatpak/runtime-pins.conf has no runtime commits for $arch" >&2; exit 1; }
from_flathub() { # from_flathub COMMAND ARGS...: a static delta that fails to apply is fetched again as plain objects
    cmd=$1
    shift
    flatpak "$cmd" -y --noninteractive "$@" || {
        echo "flatpak $cmd failed: trying again without static deltas" >&2
        flatpak "$cmd" -y --noninteractive --no-static-deltas "$@"
    }
}
pin() { # pin REF COMMIT: moves the installed ref to the commit and checks it
    from_flathub update --commit="$2" "$1"
    pinned "$1" "$2"
}
pinned() { [ "$(flatpak info --show-commit "$1")" = "$2" ] || { echo "$1 is not at the pinned commit $2" >&2; exit 1; }; }
from_flathub install flathub "$sdk" "$platform"
pin "$sdk" "$sdk_pin"
pin "$platform" "$platform_pin"
mkdir -p dist

# The crates of Cargo.lock as flatpak-builder sources, so that the helper builds offline. The generator is third-party code that runs in the release build: a pinned revision of flatpak-builder-tools, checked by SHA-256
generator=$builder/flatpak-cargo-generator.py
curl -fsSL --retry 3 -o "$generator" https://raw.githubusercontent.com/flatpak/flatpak-builder-tools/9d86d336a39b9af38b86f114b6ce5820fe260f91/cargo/flatpak-cargo-generator.py
echo "0a2db6be87d75910facef28ab46d4d6460802e8419ab850d0caa6a364d26b380  $generator" | sha256sum -c - >/dev/null || { echo "build-flatpak.sh: flatpak-cargo-generator.py is not the pinned file" >&2; exit 1; }
# Not python3 -I: Fedora puts the pip-installed tomlkit under /usr/local, which isolated mode skips. -E and -P ignore the environment and the working directory
python3 -E -P "$generator" "$staged/Cargo.lock" -o "$staged/build/flatpak/cargo-sources.json"
# Cargo deprecated the extensionless config file, which the generator still writes
sed -i 's/"dest-filename": "config"/"dest-filename": "config.toml"/' "$staged/build/flatpak/cargo-sources.json"
grep -q '"dest-filename": "config.toml"' "$staged/build/flatpak/cargo-sources.json" || { echo "build-flatpak.sh: the generator wrote no cargo config" >&2; exit 1; }

cd "$staged/build/flatpak"
# --ccache: the SDK ships /usr/bin/ccache and flatpak-builder keeps the cache in the state directory, which CI restores
flatpak-builder --force-clean --disable-rofiles-fuse --ccache --default-branch=stable \
    --state-dir="$builder/state" --repo="$repo" "$@" \
    "$builder/build" "$id.yml"
cd "$root"
# No --install-deps-from: flatpak-builder would update every installed dependency to the Flathub head
pinned "$sdk" "$sdk_pin"
pinned "$platform" "$platform_pin"
flatpak build-bundle --arch="$arch" "$repo" "dist/Kensa-$arch.flatpak" "$id" stable
echo "Built dist/Kensa-$arch.flatpak"
