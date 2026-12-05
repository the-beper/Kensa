#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail

usage() {
    cat <<'EOF'
usage: build/release/pull-pinned-image.sh

Pulls the ghcr image kensa-flatpak by the digest flatpak_image_sha256 of build/flatpak/runtime-pins.conf, never by its mutable tag, and tags it localhost/kensa-flatpak:fedora45 for the Flatpak scripts. The digest is that of an index with one image per arch: podman picks the host's, and an image of another arch is refused. GHCR_USER and GHCR_TOKEN log podman in for the pull only.
EOF
}

if [[ $# -gt 0 ]]; then
    if [[ $1 == -h || $1 == --help ]]; then usage; exit 0; fi
    usage >&2
    exit 2
fi

# The pin comes from the file alone: an inherited variable of the same name must not stand in for a missing key
unset flatpak_image_sha256
# shellcheck source=build/flatpak/runtime-pins.conf
. "$(dirname "$0")/../flatpak/runtime-pins.conf"
digest=${flatpak_image_sha256:-}

if [[ ! "$digest" =~ ^[0-9a-f]{64}$ ]]; then
    echo "release-image: flatpak_image_sha256 in build/flatpak/runtime-pins.conf must be 64 lowercase hex digits" >&2
    exit 1
fi

host=$(uname -m)
# Podman names the arches of an image as Go does
case $host in
    x86_64) want=amd64 ;;
    aarch64) want=arm64 ;;
    *)
        echo "release-image: no kensa-flatpak image for the arch $host of this host" >&2
        exit 1
        ;;
esac

if [[ -z "${GHCR_TOKEN:-}" || -z "${GHCR_USER:-}" ]]; then
    echo 'release-image: GHCR_TOKEN and GHCR_USER are required' >&2
    exit 1
fi

image="ghcr.io/the-beper/kensa-flatpak@sha256:${digest}"
# The build scripts expect the local name; only the digest reference is pulled, the mutable tag is never looked up
printf '%s\n' "$GHCR_TOKEN" | podman login ghcr.io -u "$GHCR_USER" --password-stdin >/dev/null
# The token stays in podman's auth file only while this script runs, whatever its outcome
trap 'podman logout ghcr.io >/dev/null' EXIT
podman pull "$image"
# A pin of a single-arch image, or an index without the host's arch, gives an image that runs only under emulation, if at all
arch=$(podman image inspect --format '{{.Architecture}}' "$image")
if [[ "$arch" != "$want" ]]; then
    echo "release-image: $image is $arch, this $host host needs $want" >&2
    exit 1
fi
podman tag "$image" localhost/kensa-flatpak:fedora45

if [[ -n "${GITHUB_STEP_SUMMARY:-}" ]]; then
    # shellcheck disable=SC2016 # the backticks are Markdown code in the step summary, not a command substitution
    printf 'Flatpak build image: `%s`\n' "$image" >> "$GITHUB_STEP_SUMMARY"
fi
# The digest the build used, as an output of the step
if [[ -n "${GITHUB_OUTPUT:-}" ]]; then
    printf 'digest=sha256:%s\n' "$digest" >> "$GITHUB_OUTPUT"
fi
printf 'Using Flatpak build image %s\n' "$image"
