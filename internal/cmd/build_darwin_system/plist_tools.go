package main

import (
	"os"
	"path/filepath"
	"slices"
)

var plistTools = []pkg{
	{
		name: "PlistBuddy",
		source: gitSource("PlistBuddy-13cb78b0", "https://github.com/LibreDarwin/PlistBuddy.git",
			"13cb78b0cc7636ec6277fe675a37e4f3d1b6e767", "src/PlistBuddy.c"),
		build: func(b *builder, directory, root string) error {
			output := filepath.Join(root, "usr/libexec/PlistBuddy")
			if err := os.MkdirAll(filepath.Dir(output), 0o755); err != nil {
				return err
			}
			return b.command(directory, nil, b.cc, append(slices.Clone(b.cflags),
				"src/PlistBuddy.c", "-framework", "CoreFoundation", "-o", output)...)
		},
		ship: []string{"usr/libexec/PlistBuddy"},
	},
	{
		name: "plutil",
		source: gitSource("swift-corelibs-foundation-a8b50edd", "https://github.com/swiftlang/swift-corelibs-foundation.git",
			"a8b50edda6d730571f491f5889bace2c6d4fece4", "Sources/plutil"),
		build: func(b *builder, directory, root string) error {
			directory = filepath.Join(directory, "Sources/plutil")
			output := filepath.Join(root, "usr/bin/plutil")
			if err := os.MkdirAll(filepath.Dir(output), 0o755); err != nil {
				return err
			}
			if err := edit(filepath.Join(directory, "PLUContext.swift"), "URL(filePath: self)", "URL(fileURLWithPath: self)"); err != nil {
				return err
			}
			if err := edit(filepath.Join(directory, "PLUContext_KeyPaths.swift"), "self.replacing(", "self.replacingOccurrences(of: "); err != nil {
				return err
			}
			const header = `#include <CoreFoundation/CoreFoundation.h>
CFDictionaryRef _Nullable _CFBundleCopyInfoDictionaryForExecutableFileData(CFDataRef _Nonnull data, bool * _Nonnull canContainInfoPlist) CF_RETURNS_RETAINED;
`
			if err := os.WriteFile(filepath.Join(directory, "CoreFoundationSPI.h"), []byte(header), 0o644); err != nil {
				return err
			}
			sources, err := filepath.Glob(filepath.Join(directory, "*.swift"))
			if err != nil {
				return err
			}
			return b.swiftc(directory, append([]string{
				"-emit-executable", "-D", "FOUNDATION_FRAMEWORK", "-import-objc-header", "CoreFoundationSPI.h", "-o", output,
			}, sources...)...)
		},
		ship: []string{"usr/bin/plutil"},
	},
}
