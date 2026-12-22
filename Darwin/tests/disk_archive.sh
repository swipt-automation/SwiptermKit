#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
work=$(mktemp -d "${TMPDIR%/}/darwin-archive.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
xcrun clang -std=gnu2x -Wall -Wextra -Werror -fobjc-arc -fblocks -I. -Iinclude -Icontrol -Ishared \
    tests/disk_archive.m control/darwin_disk_archive.m -framework Foundation -o "$work/test"
mkdir "$work/source"
printf 'first\n' > "$work/source/file"
ln "$work/source/file" "$work/source/hard"
xattr -w com.example.archive value "$work/source/file"
for format in APFS HFS+; do
    hdiutil create -quiet -fs "$format" -volname 'Test Volume' -srcfolder "$work/source" "$work/$format.dmg"
    "$work/test" "$(command -v 7zz)" "$work/$format.dmg" "$work/volume"
done
