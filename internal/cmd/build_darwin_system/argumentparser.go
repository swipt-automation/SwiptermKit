package main

import (
	_ "embed"
	"os"
	"path/filepath"
	"regexp"
	"slices"
	"strings"
)

// macOS ships swift-argument-parser as the private framework ArgumentParserInternal, which the iOS cache lacks; the
// system brings a build of the upstream sources at its install name.
const argumentParserInstallName = "/System/Library/PrivateFrameworks/ArgumentParserInternal.framework/Versions/A/ArgumentParserInternal"

// Declarations the macOS framework exports beyond the upstream sources.
//
//go:embed source/argument-parser/Compat.swift
var argumentParserCompat []byte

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
	output := filepath.Join(root, argumentParserInstallName)
	err = os.MkdirAll(filepath.Dir(output), 0o755)
	if err != nil {
		return err
	}
	sources, err := filepath.Glob(filepath.Join(merged, "*.swift"))
	if err != nil {
		return err
	}
	slices.Sort(sources)
	err = b.swiftc(directory, slices.Concat([]string{
		"-module-name", "ArgumentParserInternal", "-swift-version", "5", "-enable-library-evolution", "-suppress-warnings",
		"-o", output,
	}, linkerArguments("-install_name", argumentParserInstallName, "-compatibility_version", "1.0", "-current_version", "1.0"), sources)...)
	if err != nil {
		return err
	}
	return b.command(directory, nil, "codesign", "-f", "-s", "-", output)
}
