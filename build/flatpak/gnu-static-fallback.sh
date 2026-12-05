#!/bin/sh
# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
set -eu
root=$(cd "$(dirname "$0")/../.." && pwd)
build_image=${KENSA_BUILD_IMAGE:-localhost/kensa-build:fedora45}
out=${1:-$root/dist/gnu-static}

usage() {
    cat <<'EOF'
usage: build/flatpak/gnu-static-fallback.sh [output directory]

The documented fallback to the musl helper, kept as a check and not used by the Flatpak: builds kensa-helper for x86_64-unknown-linux-gnu with a static glibc inside the KDE SDK of the build volume kensa-flatpak (run build/flatpak/build-flatpak.sh once to install it), with the SDK's cc, an empty libm.a (the SDK ships none and the helper calls no libm function) and -Wl,--fatal-warnings (the linker then refuses any NSS or other call that needs the host's glibc at run time), with the toolchain of the build image. Then runs the result, mounted read-only, in fedora:45, debian:stable-slim, ubuntu:22.04 and alpine:latest. The binary lands in the output directory (dist/gnu-static by default).

Everything runs in throw-away rootless podman containers; the glibc of the SDK is 2.42, so the binary also needs a kernel the static glibc supports, and it cannot be built for aarch64 here (CI has no leg for it either).
EOF
}

case "${1:-}" in
    -h | --help) usage; exit 0 ;;
esac
[ "$(podman info --format '{{.Host.Security.Rootless}}')" = true ] || { echo "gnu-static-fallback.sh needs rootless podman" >&2; exit 1; }
podman image exists "$build_image" || { echo "no $build_image image: run build/build-env.sh true first" >&2; exit 1; }
volume=$(podman volume inspect kensa-flatpak --format '{{.Mountpoint}}' 2>/dev/null) || { echo "no kensa-flatpak volume: run build/flatpak/build-flatpak.sh first" >&2; exit 1; }
sdk=$volume/runtime/org.kde.Sdk/x86_64/6.11/active/files
[ -d "$sdk" ] || { echo "no org.kde.Sdk//6.11 for x86_64 in the kensa-flatpak volume: run build/flatpak/build-flatpak.sh first" >&2; exit 1; }
mkdir -p "$out"
out=$(cd "$out" && pwd)

# The SDK replaces /usr of a Fedora container, so that its glibc, static libraries and gcc are the ones that link. The rustc of the build image is mounted from its image
podman run --rm --userns=keep-id --network=host --security-opt label=disable \
    --mount "type=image,source=$build_image,destination=/buildimage" \
    -v "$sdk:/usr:ro" -v kensa-buildtmp:/buildtmp -v "$root:$root" -v "$out:/out" -w "$root" \
    -e CARGO_HOME=/buildtmp/cargo -e CARGO_TARGET_DIR="/buildtmp/$(basename "$root")/gnu-static" \
    registry.fedoraproject.org/fedora:45 sh -ceu '
        toolchain=$(echo /buildimage/opt/rust/rustup/toolchains/*-x86_64-unknown-linux-gnu)
        export PATH="$toolchain/bin:$PATH"
        mkdir -p /tmp/stub && ar rc /tmp/stub/libm.a
        target=x86_64-unknown-linux-gnu
        # With --target the flags reach only the helper: build scripts and proc-macros stay dynamic
        export CARGO_TARGET_X86_64_UNKNOWN_LINUX_GNU_RUSTFLAGS="-C target-feature=+crt-static -L native=/tmp/stub -C link-arg=-Wl,--fatal-warnings"
        cargo build --offline --locked --profile helper --target $target -p kensa-helper
        cp "$CARGO_TARGET_DIR/$target/helper/kensa-helper" /out/kensa-helper
        readelf -lW /out/kensa-helper | grep -c INTERP || true
        readelf -dW /out/kensa-helper | grep -c NEEDED || true
        ls -l /out/kensa-helper
    '

status=0
for image in registry.fedoraproject.org/fedora:45 docker.io/library/debian:stable-slim docker.io/library/ubuntu:22.04 docker.io/library/alpine:latest; do
    if result=$(podman run --rm --network=none --security-opt label=disable -v "$out/kensa-helper:/kensa-helper:ro" "$image" sh -c '/kensa-helper --version && /kensa-helper self-test' 2>&1); then
        echo "ok: $image: $(echo "$result" | head -1)"
    else
        echo "FAIL: $image: $result" >&2
        status=1
    fi
done
exit "$status"
