#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
tool=${1:?Pass the patched 7zz executable}
work=$(mktemp -d "${TMPDIR%/}/darwin-archive.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
xcrun clang -std=gnu2x -Wall -Wextra -Werror -fobjc-arc -fblocks -I. -Iinclude -Icontrol -Ishared \
    tests/disk_archive.m control/darwin_disk_archive.m -framework Foundation -o "$work/test"
mkdir -p "$work/source/A" "$work/source/B"
cd "$work/source"
printf 'first\n' > A/one
printf 'second\n' > B/two
ln A/one B/first
ln A/one also
ln B/two A/second
ln -s ../B/two A/link
ln -s /Applications Applications
ln -s missing dangling
xattr -w com.example.folder directory A
xattr -wx com.example.archive 0001ff00 A/one
xattr -sw com.example.link link dangling
cd "$work"
for format in APFS HFS+; do
    hdiutil create -quiet -fs "$format" -volname 'Test Volume' -srcfolder source "$format.dmg"
    "$work/test" "$tool" "$work/$format.dmg" "$work/$format"
    (
        cd "$format"
        test "$(find . | wc -l)" -eq 11
        cmp A/one ../source/A/one
        cmp B/two ../source/B/two
        test A/one -ef B/first
        test A/one -ef also
        test B/two -ef A/second
        test "$(stat -f %l also)" = 3
        test "$(stat -f %l A/second)" = 2
        test "$(readlink Applications)" = /Applications
        test "$(readlink dangling)" = missing
        test "$(readlink A/link)" = ../B/two
        test "$(xattr -p com.example.folder A)" = directory
        test "$(xattr -sp com.example.link dangling)" = link
        xattr -px com.example.archive B/first > ../actual
        xattr -px com.example.archive ../source/A/one > ../expected
        cmp ../expected ../actual
    )
done
printf 'invalid\n' > invalid.dmg
if "$work/test" "$tool" "$work/invalid.dmg" "$work/invalid"; then exit 1; fi
test ! -e invalid
