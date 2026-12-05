#!/bin/sh
# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
set -eu

# The distributions the helper must run on besides the one that built it, by the digest of their multi-arch index (fedora:45, debian:stable-slim, ubuntu:22.04 and alpine:latest when it was written), so that a run never changes under an unchanged commit; the Docker Official Images come from Google's mirror of Docker Hub, which does not throttle runners. Bumping one is a reviewed commit: read the new digest from the registry's index
images="registry.fedoraproject.org/fedora@sha256:bf8b6c0544f23a3d17843aad2a5d9d9b5f5be9ace103ff3988adcb90e76d9e9a mirror.gcr.io/library/debian@sha256:a64d9dbf633e2a2503afac76be521dc25d9b5765150b30d31a3914d4ae969cab mirror.gcr.io/library/ubuntu@sha256:b000e69a50ff940390233025e7a337fb8469b509e2334fa4d018ac30f3e18cdb mirror.gcr.io/library/alpine@sha256:69447917796609cfd4bc55d0e4989e311549510ca3c5ee4eb768e25dce5f78bc"

usage() {
    cat <<'EOF'
usage: build/ci/portability.sh elf <helper>
       build/ci/portability.sh run <helper>

elf  fails unless the helper asks for no program interpreter and needs no shared library, and, when it is built for aarch64, its LOAD segments are aligned to 64 KiB (needs readelf)
run  runs `--version` and `self-test` of the helper on this host and, with no network, in fedora:45, debian:stable-slim, ubuntu:22.04 and alpine:latest containers (pinned by digest in this script) (needs rootless podman and the network), fails unless every one of them answers for this arch, and prints the cost of a scan on this host (in a CI run, also in the step summary)

<helper> is the kensa-helper that the Flatpak build installs, which build/flatpak/extract-helper.sh copies out of the repository of a build.
EOF
}

fail() { echo "portability: $*" >&2; exit 1; }

elf() {
    helper=$1
    header=$(readelf -hW "$helper") || fail "readelf cannot read $helper"
    headers=$(readelf -lW "$helper") || fail "readelf cannot read the program headers of $helper"
    dynamic=$(readelf -dW "$helper") || fail "readelf cannot read the dynamic section of $helper"
    if printf '%s\n' "$headers" | awk '$1 == "INTERP" { found = 1 } END { exit !found }'; then
        fail "the helper asks for a program interpreter"
    fi
    if printf '%s\n' "$dynamic" | grep -q '(NEEDED)'; then
        fail "the helper needs shared libraries: $(printf '%s\n' "$dynamic" | grep '(NEEDED)')"
    fi
    echo "ok: the helper is static"
    if printf '%s\n' "$header" | grep -q '^ *Machine: *AArch64$'; then
        aligns=$(printf '%s\n' "$headers" | awk '$1 == "LOAD" { print $NF }' | sort -u)
        [ "$aligns" = 0x10000 ] || fail "the helper's LOAD segments are aligned to '$aligns', not 0x10000"
        echo "ok: the helper's segments are aligned to 64 KiB"
    fi
}

# The helper must answer for the arch of this host, which is the arch it was built for
check_report() { # check_report NAME REPORT VERSION
    printf '%s\n' "$2" | grep -qx "arch=$(uname -m)" || fail "the self-test of $1 does not name the arch $(uname -m): $2"
    printf '%s\n' "$3" | grep -q '^kensa-helper [0-9]' || fail "the --version of $1 is not the helper's: $3"
}

# The cost of a scan on this host, as the self-test measured it
scan_summary() { # scan_summary REPORT
    processes=$(printf '%s\n' "$1" | sed -n 's/^scan_processes=//p')
    median=$(printf '%s\n' "$1" | sed -n 's/^scan_median_ms=//p')
    p95=$(printf '%s\n' "$1" | sed -n 's/^scan_p95_ms=//p')
    runs=$(printf '%s\n' "$1" | sed -n 's/^scan_runs=//p')
    [ -n "$processes" ] && [ -n "$median" ] && [ -n "$p95" ] && [ -n "$runs" ] || fail "the self-test reports no scan timing: $1"
    printf 'Scan of %s processes on this %s runner: median %s ms, 95th percentile %s ms, over %s scans\n' "$processes" "$(uname -m)" "$median" "$p95" "$runs"
}

# The podman of the Ubuntu 24.04 runners has no --retry: three tries, 10 s apart
pull() {
    for try in 1 2 3; do
        podman pull --quiet "$1" >/dev/null && return 0
        [ "$try" = 3 ] || sleep 10
    done
    return 1
}

in_container() { # in_container IMAGE ARGS...
    image=$1
    shift
    # label=disable: on an SELinux host the bind-mounted file would be unreadable in the container. The helper needs no network
    podman run --rm --pull=never --network=none --security-opt label=disable -v "$dir/kensa-helper:/kensa-helper:ro" "$image" /kensa-helper "$@"
}

run() {
    helper=$(readlink -f "$1")
    [ "$(podman info --format '{{.Host.Security.Rootless}}')" = true ] || fail "podman must be rootless"
    dir=$(mktemp -d)
    trap 'rm -rf "$dir"' EXIT
    # An artifact download keeps no mode, and the bind mount of in_container is read-only
    install -m 0755 "$helper" "$dir/kensa-helper"

    version=$("$dir/kensa-helper" --version) || fail "the --version of the host failed"
    report=$("$dir/kensa-helper" self-test) || fail "the self-test of the host failed: $report"
    check_report host "$report" "$version"
    echo "ok: host"
    printf '%s\n' "$report"
    summary=$(scan_summary "$report")

    for image in $images; do
        pull "$image" || fail "cannot pull $image"
        version=$(in_container "$image" --version) || fail "the --version of the helper failed in $image"
        report=$(in_container "$image" self-test) || fail "the self-test of the helper failed in $image: $report"
        check_report "$image" "$report" "$version"
        echo "ok: $image"
        printf '%s\n' "$report"
    done

    echo "$summary"
    if [ -n "${GITHUB_STEP_SUMMARY:-}" ]; then
        printf '%s\n' "$summary" >>"$GITHUB_STEP_SUMMARY"
    fi
}

case "${1:-}" in
    -h | --help) usage; exit 0 ;;
    elf | run)
        [ "$#" -eq 2 ] || { usage >&2; exit 2; }
        [ -f "$2" ] || fail "no such file: $2"
        "$1" "$2"
        ;;
    *) usage >&2; exit 2 ;;
esac
