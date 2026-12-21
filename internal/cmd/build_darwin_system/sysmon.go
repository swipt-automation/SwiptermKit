package main

import (
	_ "embed"
	"os"
	"path/filepath"
	"slices"
)

//go:embed source/libsysmon/sysmon.h
var sysmonHeader []byte

//go:embed source/libsysmon/sysmon.c
var sysmonSource []byte

func (b *builder) buildSysmon(directory string, root string) error {
	const installName = "/usr/lib/libsysmon.dylib"
	err := os.MkdirAll(directory, 0o755)
	if err != nil {
		return err
	}
	source := filepath.Join(directory, "sysmon.c")
	err = os.WriteFile(source, sysmonSource, 0o644)
	if err == nil {
		err = os.WriteFile(filepath.Join(directory, "sysmon.h"), sysmonHeader, 0o644)
	}
	if err != nil {
		return err
	}
	stub, err := os.ReadFile(sdkStub(b.sdk, installName))
	if err != nil {
		return err
	}
	library := filepath.Join(root, "usr", "lib", "libsysmon.dylib")
	err = os.MkdirAll(filepath.Dir(library), 0o755)
	if err != nil {
		return err
	}
	return b.command(directory, nil, b.cc, slices.Concat(b.cflags, tbdVersions(stub), []string{
		"-dynamiclib", "-install_name", installName,
		"-std=c2x", "-Wall", "-Wextra", "-Werror", "-I" + directory, "-o", library, source,
	})...)
}

func (b *builder) installSysmonHeader() error {
	return os.WriteFile(filepath.Join(b.headers, "sysmon.h"), sysmonHeader, 0o644)
}
