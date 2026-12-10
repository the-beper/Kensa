#!/bin/sh
# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
# Writes the flags that decide the jobs of ci.yml (code, packaging, images, gates) to $GITHUB_OUTPUT, from the paths that the pull request or the push changed
set -eu

out=${GITHUB_OUTPUT:-/dev/stdout}
code=false
packaging=false
images=false
gates=false

# Prose and templates need no build, only the gates, which check their links, anchors and licence headers
is_doc() {
    case $1 in
        *.md | LICENSE | .github/ISSUE_TEMPLATE/* | .gitignore) return 0 ;;
    esac
    return 1
}

# The files build/license-files.txt installs with the app: prose to look at, but part of the bundle
is_shipped_notice() {
    case $1 in
        LICENSE | THIRD_PARTY.md | third_party/*) return 0 ;;
    esac
    return 1
}

# Every input that can change the bundle or the way it is built: the C++, QML and Rust sources, CMake, the data files, the catalogs, the licences, the build scripts and the workflows
is_packaging() {
    case $1 in
        build/* | .github/* | cmake/* | CMakeLists.txt | */CMakeLists.txt | src/* | helper/* | protocol/*.proto | Cargo.toml | Cargo.lock | rust-toolchain.toml | data/* | po/* | REUSE.toml | LICENSES/*) return 0 ;;
    esac
    return 1
}

# The paths that make ci.yml publish the build images (images.yml) on a push to main
is_image_input() {
    case $1 in
        build/Containerfile | build/flatpak/Containerfile | .github/workflows/images.yml) return 0 ;;
    esac
    return 1
}

if [ "${EVENT_NAME:-}" = schedule ]; then
    # The weekly run is `deny` and the long `check`, both on the code flag: no packaging, images or gates
    code=true
elif [ "${EVENT_NAME:-}" != pull_request ]; then
    code=true
    packaging=true
    gates=true
    # Only a push to main publishes the images, and only when it changed one of those paths: judged by the pushed range, as GitHub's path filter does. After a force-push, a new branch or the first push the previous head is not in the checkout, so the range is unknown: images=maybe publishes them to be safe
    if [ "${EVENT_NAME:-}" = push ]; then
        if [ -z "${BEFORE_SHA:-}" ] || ! git cat-file -e "${BEFORE_SHA}^{commit}" 2>/dev/null; then
            echo "changes.sh: previous commit '${BEFORE_SHA:-}' not available, cannot tell whether the push changed an image input (images=maybe)" >&2
            images=maybe
        else
            pushed=$(git -c core.quotePath=false diff --name-only "$BEFORE_SHA" HEAD)
            while IFS= read -r f; do
                if is_image_input "$f"; then images=true; fi
            done <<EOF
$pushed
EOF
        fi
    fi
elif [ -z "${BASE_SHA:-}" ] || ! git cat-file -e "${BASE_SHA}^{commit}" 2>/dev/null; then
    echo "changes.sh: base commit '${BASE_SHA:-}' not available, running everything" >&2
    code=true
    packaging=true
    gates=true
else
    files=$(git -c core.quotePath=false diff --name-only "$BASE_SHA" HEAD)
    echo "Changed files:"
    printf '%s\n' "$files" | sed 's/^/  /'
    # The loop reads a here-document, not a pipe, so the variables it sets are kept
    while IFS= read -r f; do
        [ -n "$f" ] || continue
        gates=true
        if is_shipped_notice "$f"; then
            code=true
            packaging=true
            continue
        fi
        is_doc "$f" && continue
        code=true
        if is_packaging "$f"; then packaging=true; fi
    done <<EOF
$files
EOF
fi

printf 'code=%s\npackaging=%s\nimages=%s\ngates=%s\n' "$code" "$packaging" "$images" "$gates" >>"$out"
echo "code=$code packaging=$packaging images=$images gates=$gates"
