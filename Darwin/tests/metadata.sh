#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
work=$(mktemp -d "${TMPDIR%/}/darwin-metadata.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
xcrun clang -std=gnu2x -Wall -Wextra -Werror -Iinclude tests/metadata.c "${1:-../build/macosx/libdarwin.a}" \
    -framework CoreFoundation -framework Foundation -framework Security -lAppleArchive -o "$work/test"
cd "$work"
./test 2>diagnostics || { cat diagnostics >&2; exit 1; }
test "$(grep -c 'unsupported com.swipterm.metadata version 2' diagnostics)" = 1
test "$(grep -c 'unsupported com.swipterm.metadata length 11' diagnostics)" = 1
test "$(grep -c 'unsupported com.swipterm.metadata length >16' diagnostics)" = 1
