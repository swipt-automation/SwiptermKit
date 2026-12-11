package main

import (
	_ "embed"
	"os"
	"path/filepath"
	"regexp"
	"slices"
	"strings"
)

// macOS ships swift-argument-parser as the private framework ArgumentParserInternal, which tools of Xcode link and
// the host lacks; the system brings a build of the upstream sources as a compatibility library under
// DARWIN_COMPAT_ROOT (Darwin/darwin_internal.h), which takes the place of the framework.
const (
	compatRoot                = "System/Library/Swipterm/Compat"
	argumentParserInstallName = "/System/Library/PrivateFrameworks/ArgumentParserInternal.framework/Versions/A/ArgumentParserInternal"
)

// Declarations the macOS framework exports beyond the upstream sources.
//
//go:embed source/argument-parser/Compat.swift
var argumentParserCompat []byte

//go:embed source/argument-parser/AvailabilityShim.c
var argumentParserAvailability []byte

var toolInfoImport = regexp.MustCompile(`(?m)^(@_implementationOnly |internal )?import ArgumentParserToolInfo$`)

func (b *builder) buildArgumentParserInternal(directory string, root string) error {
	merged := filepath.Join(directory, "merged")
	err := os.Mkdir(merged, 0o755)
	if err != nil {
		return err
	}
	// ArgumentParserToolInfo is part of the same module, as in the macOS framework.
	for _, module := range []string{"ArgumentParser", "ArgumentParserToolInfo"} {
		err = filepath.WalkDir(filepath.Join(directory, "Sources", module), func(path string, entry os.DirEntry, err error) error {
			if err != nil || entry.IsDir() || !strings.HasSuffix(path, ".swift") {
				return err
			}
			content, err := os.ReadFile(path)
			if err != nil {
				return err
			}
			return os.WriteFile(filepath.Join(merged, entry.Name()), toolInfoImport.ReplaceAll(content, nil), 0o644)
		})
		if err != nil {
			return err
		}
	}
	err = os.WriteFile(filepath.Join(merged, "Compat.swift"), argumentParserCompat, 0o644)
	if err != nil {
		return err
	}
	shim := filepath.Join(directory, "AvailabilityShim.c")
	err = os.WriteFile(shim, argumentParserAvailability, 0o644)
	if err != nil {
		return err
	}
	shimObject := filepath.Join(directory, "AvailabilityShim.o")
	err = b.command(directory, nil, b.cc, slices.Concat(b.cflags, []string{"-Wall", "-Wextra", "-Werror", "-c", shim, "-o", shimObject})...)
	if err != nil {
		return err
	}
	output := filepath.Join(root, compatRoot, argumentParserInstallName)
	err = os.MkdirAll(filepath.Dir(output), 0o755)
	if err != nil {
		return err
	}
	sources, err := filepath.Glob(filepath.Join(merged, "*.swift"))
	if err != nil {
		return err
	}
	slices.Sort(sources)
	err = b.command(directory, nil, "xcrun", slices.Concat([]string{
		"--sdk", "macosx", "swiftc",
		"-module-name", "ArgumentParserInternal", "-swift-version", "5", "-enable-library-evolution", "-emit-library",
		"-target", "arm64-apple-macos" + deploymentTarget, "-O", "-whole-module-optimization", "-suppress-warnings", "-no-stdlib-rpath",
		// The coroutine frame allocator of Swift 6.2 is missing from the Swift 5.9 runtime of iOS 17.
		"-Xfrontend", "-disable-emit-type-malloc-for-coro-frame",
		"-file-compilation-dir", ".", "-debug-prefix-map", directory + "=.",
		"-Xlinker", "-install_name", "-Xlinker", argumentParserInstallName,
		"-Xlinker", "-compatibility_version", "-Xlinker", "1.0", "-Xlinker", "-current_version", "-Xlinker", "1.0",
		"-o", output,
	}, sources, []string{shimObject})...)
	if err != nil {
		return err
	}
	return b.command(directory, nil, "codesign", "-f", "-s", "-", output)
}
