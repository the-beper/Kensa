#!/bin/sh
# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
set -eu
cd "$(dirname "$0")/.."

usage() {
    cat <<'EOF'
usage: po/extract.sh [--check]

Extracts the strings of the files in po/POTFILES.in into po/kensa.pot and merges the template into the catalog of every language in po/LINGUAS (po/<language>.po, created when missing). It needs gettext, so run it in the build container: build/build-env.sh po/extract.sh

  --check   only verify that every extracted string is in every catalog; no file changes
EOF
}

mode=${1:-update}
case "$mode" in
    --check | update) ;;
    -h | --help) usage; exit 0 ;;
    *) usage >&2; exit 2 ;;
esac
# Check mode never edits source catalogs: CI can compare a freshly extracted template against committed translations without timestamp-only diffs
tmpdir=$(mktemp -d)
trap 'rm -rf "$tmpdir"' 0
trap 'exit 1' 1 2 3 15
pot="$tmpdir/kensa.pot"

# A source with an i18n call that is not listed would lose its strings silently
for file in $(grep -rlE '\b(kl)?i18n[a-z]*\(' src --include='*.cpp' --include='*.h' --include='*.qml' 2>/dev/null || true)
do
    grep -qx "$file" po/POTFILES.in || { echo "$file has translatable strings but is not in po/POTFILES.in" >&2; exit 1; }
done

cpp_files=$(grep -E '\.(cpp|h)$' po/POTFILES.in || true)
qml_files=$(grep -E '\.qml$' po/POTFILES.in || true)

while IFS= read -r file; do
    [ -z "$file" ] && continue
    [ -f "$file" ] || { echo "po/POTFILES.in names a missing file: $file" >&2; exit 1; }
done <<EOF
$cpp_files
$qml_files
EOF

# Two passes because xgettext takes one language per run: C++ for .cpp and .h, JavaScript for .qml (the C++ lexer would misread QML), joined into one template. The references name the file without the line, so moving code leaves the catalogs alone
if [ -n "$cpp_files" ]; then
    printf '%s\n' "$cpp_files" > "$tmpdir/potfiles"
    xgettext --from-code=UTF-8 --language=C++ --add-comments=TRANSLATORS --add-location=file \
        --keyword=i18n:1 --keyword=i18nc:1c,2 --keyword=i18np:1,2 --keyword=i18ncp:1c,2,3 \
        --keyword=kli18n:1 --keyword=kli18nc:1c,2 --keyword=kli18np:1,2 --keyword=kli18ncp:1c,2,3 \
        --files-from="$tmpdir/potfiles" \
        --package-name=kensa --copyright-holder="Kensa contributors" \
        --msgid-bugs-address=https://github.com/the-beper/Kensa/issues \
        -o "$pot"
fi
if [ -n "$qml_files" ]; then
    printf '%s\n' "$qml_files" > "$tmpdir/potfiles"
    qml_flags=--language=JavaScript
    [ -f "$pot" ] && qml_flags="$qml_flags -j"
    # shellcheck disable=SC2086
    xgettext --from-code=UTF-8 $qml_flags --add-comments=TRANSLATORS --add-location=file \
        --keyword=i18n:1 --keyword=i18nc:1c,2 --keyword=i18np:1,2 --keyword=i18ncp:1c,2,3 \
        --keyword=kli18n:1 --keyword=kli18nc:1c,2 --keyword=kli18np:1,2 --keyword=kli18ncp:1c,2,3 \
        --files-from="$tmpdir/potfiles" \
        --package-name=kensa --copyright-holder="Kensa contributors" \
        --msgid-bugs-address=https://github.com/the-beper/Kensa/issues \
        -o "$pot"
fi
[ -f "$pot" ] || { echo "no extracted messages from po/POTFILES.in; refusing a vacuous green gate" >&2; exit 1; }

# xgettext leaves placeholders in the first lines of the template: fill in the ones that are ours
sed -i \
    -e 's/^# SOME DESCRIPTIVE TITLE\./# Translation template for Kensa./' \
    -e 's/^# Copyright (C) YEAR /# Copyright (C) 2026 /' \
    -e 's/^# FIRST AUTHOR <EMAIL@ADDRESS>, YEAR\./# Kensa contributors, 2026./' \
    "$pot"
if [ "$mode" = --check ]; then
    python3 scripts/po.py verify-template "$pot"
    exit $?
fi
cp "$pot" po/kensa.pot
while read -r lang || [ -n "$lang" ]; do
    [ -n "$lang" ] || continue
    if [ ! -f "po/$lang.po" ]; then
        msginit --no-translator --locale="$lang" --input=po/kensa.pot --output-file="po/$lang.po"
        # msginit names no team; the step below writes the language's own
        sed -i '/^"Language-Team:/d' "po/$lang.po"
    fi
    msgmerge --update --backup=none --quiet "po/$lang.po" po/kensa.pot
    msgattrib --no-obsolete --output-file="po/$lang.po" "po/$lang.po"
    # msgfmt -c wants a Language-Team field; msgmerge keeps the catalog's own header, so it is added once here
    grep -q '^"Language-Team:' "po/$lang.po" || {
        case "$lang" in
            en) team=English ;;
            it) team=Italian ;;
            *) team=$lang ;;
        esac
        sed -i "s/^\"Last-Translator:.*\$/&\n\"Language-Team: $team\\\\n\"/" "po/$lang.po"
    }
done < po/LINGUAS
