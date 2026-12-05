#!/bin/sh
# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
set -eu
root=$(cd "$(dirname "$0")/../.." && pwd)
image=localhost/kensa-flatpak:fedora45

usage() {
    cat <<'EOF'
usage: build/flatpak/extract-helper.sh <directory>

Copies /app/libexec/kensa-helper out of the OSTree repository that build/flatpak/build-flatpak.sh exported (dist/flatpak-repo, or $KENSA_FLATPAK_REPO) into <directory>, for the host's arch, branch stable: the binary the bundle ships, for the checks that run it outside the Flatpak (build/ci/portability.sh). It runs in a throw-away container of the Flatpak image, rootless.
EOF
}

case "${1:-}" in
    -h | --help) usage; exit 0 ;;
esac
[ "$#" -eq 1 ] || { usage >&2; exit 2; }
repo=$(readlink -f "${KENSA_FLATPAK_REPO:-$root/dist/flatpak-repo}")
[ -d "$repo" ] || { echo "no repository at $repo: run build/flatpak/build-flatpak.sh first" >&2; exit 1; }
[ "$(podman info --format '{{.Host.Security.Rootless}}')" = true ] || { echo "extract-helper.sh needs rootless podman" >&2; exit 1; }
podman image exists "$image" || { echo "no $image image: run build/flatpak/build-flatpak.sh first" >&2; exit 1; }
mkdir -p "$1"
out=$(cd "$1" && pwd)

# ostree cat reads one file of a commit, with no checkout. The ref is the one build-flatpak.sh exports
podman run --rm --security-opt label=disable -v "$repo:/repo:ro" -v "$out:/out" "$image" sh -c '
    set -eu
    ref=app/io.github.the_beper.kensa/$(flatpak --default-arch)/stable
    ostree --repo=/repo cat "$ref" /files/libexec/kensa-helper >/out/kensa-helper
    chmod 755 /out/kensa-helper
    [ -s /out/kensa-helper ] || { echo "the helper of $ref is empty" >&2; exit 1; }'
echo "Extracted $out/kensa-helper"
