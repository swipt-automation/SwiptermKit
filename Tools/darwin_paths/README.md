# Foundation file paths

The input is the Objective-C method list and the exports of **both** Foundation and CoreFoundation on the host.
A class can be implemented in one image with methods in the other. Collect the implementations with a small native
program in a fresh process. Do not run it through the container, which would include the guest wrappers.

## Updating the inventory

From the repository root, set `work` to a scratch directory and `images` to a directory containing the two
individual extracted binaries, named Foundation and CoreFoundation, for the same device build. Run these commands
on the Mac, moving the signed collector to the device and bringing back its stdout as `methods.tsv`.

```sh
xcrun --sdk iphoneos clang -target arm64-apple-ios15.0 -framework Foundation \
    Tools/darwin_paths/methods.m -o "$work/methods"
codesign -f -s - --timestamp=none "$work/methods"
# On the device, in the collector directory
./methods >methods.tsv
```

Set `guest` to the built system's System/Library/Frameworks directory. The check uses the symbols defined by
the wrappers themselves, so a reexport alone cannot satisfy it.

```sh
for library in Foundation CoreFoundation; do
    xcrun nm -gUj "$images/$library"
done >"$work/host.exports"
for library in Foundation CoreFoundation; do
    xcrun nm -gUj "$guest/$library.framework/$library"
done >"$work/guest.exports"
python3 Tools/darwin_paths/generate.py "$work/methods.tsv" "$work/host.exports" \
    --surface "$work/surface.txt" --check "$work/guest.exports" \
    >"$work/file_paths.inc" 2>"$work/audit.tsv"
diff -u internal/cmd/build_darwin_system/source/wrappers/Foundation/file_paths.inc "$work/file_paths.inc"
diff -u Tools/darwin_paths/surface.txt "$work/surface.txt"
python3 -B Tools/darwin_paths/generate_urls.py "$work/methods.tsv" "$work/host.exports" \
    >"$work/url_paths.inc" 2>"$work/url-audit.tsv"
diff -u internal/cmd/build_darwin_system/source/wrappers/Foundation/url_paths.inc "$work/url_paths.inc"
```

Review the audit diff against the previous build, including newly introduced names outside the recognized
families. For new C or Swift functions, verify the argument types and provide a typed wrapper before accepting
the new surface. Regenerate the checked-in outputs after review. The generators and symbol inspection run
offline. The guest never examines caller symbol names.

## File URLs

The Objective-C URL inventory on 21D61 has 73 methods. The generator checks the discovered methods against
`url_semantics.tsv` before emitting 69 routes. Four methods have dedicated handlers in Foundation. The policy
for each method comes from running a macOS client on both systems. A selector alone does not identify whether
the operation follows the last link.

* `entry` operates on the final directory entry. `follow` resolves that entry in the guest namespace.
* `atomic` uses the write options. An atomic write replaces the link and leaves its target intact.
* `create_directory` checks intermediate-directory behavior. `wrapper_write` also depends on the kind of
  NSFileWrapper being written and the original contents URL.
* `custom` covers bundle initialization, creating a symbolic link or link wrapper, and selecting the search
  directory for a relationship query.

When checking a change, use a fresh destination for each call. Include files, directories, missing paths and
relative and guest-absolute links to all three. Exercise both operand positions for two-URL operations and
both atomic modes. Compare the URL path, standardized and resolved paths, return value, and the contents and
types of the link, target and destination using `lstat` and `readlink`. A successful return alone can hide a
write to the wrong location. Also run the direct Swift and CoreFoundation entry points, which can bypass
Objective-C dispatch.

## String paths

* The table covers file operations on exported classes and their class clusters. Argument labels select the
  path slots. The generator checks the arm64 method encoding before emitting register masks and an error slot.
  The target text of a symlink is preserved. Atomic writes replace the link, ordinary writes follow it.
* A convenience method may tail-call a second routed method. During that call, the forwarded objects and
  the physical path strings of forwarded file URLs have already been translated. The scope ends when the
  original method returns. A matching path in a later guest call goes through normal translation.
* NSFileManager executable checks and directory changes use the guest POSIX implementation. NSBundle resource
  searches have separate handling for relative resource names. URL arguments, path formatting, delegate
  callbacks, document keys and internal helper classes without a public class symbol are outside this table.
* The reference host is iOS 17.3.1 (21D61). Its generated table has 115 routes. Seven C and five Swift entries
  are listed in `surface.txt`. The Swift compiler supplies the calling conventions. CharacterSet uses its
  original initializer's export name because compiling an extension adds a separate extension context.

For a behavioral comparison, run the same macOS client on macOS and in an independent container with the
runner inside the localized app. Exercise both creation and initialization, mutable variants, non-ASCII
and relative paths, both atomic modes, symlinks, missing parents and invalid encodings. Check actual file
contents and error domains, codes and file paths. For SwiftPM, pre-create the scratch directory and verify
that two successful package descriptions update its PID file. Compare the complete Xcode settings output
against the original image, then build the target and inspect an asset catalog.
