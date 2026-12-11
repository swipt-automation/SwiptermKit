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

// The process table interface of macOS's libsysmon, which the process tools of adv_cmds read the process table
// through, implemented over the container's process interfaces. The exports it lacks are left out.
var sysmonAbsent = []string{
	"_SYSMON_XPC_KEY_ATTRIBUTES", "_SYSMON_XPC_KEY_FLAGS", "_SYSMON_XPC_KEY_TYPE", "_SYSMON_XPC_REPLY_KEY_HEADER",
	"_SYSMON_XPC_REPLY_KEY_TABLE", "_SYSMON_XPC_REPLY_KEY_TIMESTAMP", "_SYSMON_XPC_SERVICE_NAME",
	"__sysmon_build_reply_with_diff", "_sysmon_request_add_attributes", "_sysmon_request_alloc",
	"_sysmon_request_cancel", "_sysmon_request_create", "_sysmon_request_set_flags", "_sysmon_request_set_interval",
	"_sysmon_row_alloc", "_sysmon_row_apply", "_sysmon_table_alloc", "_sysmon_table_apply", "_sysmon_table_copy_row",
	"_sysmon_table_get_timestamp", "_OBJC_CLASS_$_OS_sysmon_object", "_OBJC_CLASS_$_OS_sysmon_request",
	"_OBJC_CLASS_$_OS_sysmon_row", "_OBJC_CLASS_$_OS_sysmon_table", "_OBJC_METACLASS_$_OS_sysmon_object",
	"_OBJC_METACLASS_$_OS_sysmon_request", "_OBJC_METACLASS_$_OS_sysmon_row", "_OBJC_METACLASS_$_OS_sysmon_table",
}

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
	known, err := b.macosExports(installName)
	if err != nil {
		return err
	}
	exports := filepath.Join(directory, "libsysmon.exp")
	err = exportList(known, sysmonAbsent, exports)
	if err != nil {
		return err
	}
	library := filepath.Join(root, "usr", "lib", "libsysmon.dylib")
	err = os.MkdirAll(filepath.Dir(library), 0o755)
	if err != nil {
		return err
	}
	err = b.command(directory, nil, b.cc, slices.Concat(b.cflags, tbdVersions(stub), []string{
		"-dynamiclib", "-install_name", installName, "-Wl,-exported_symbols_list," + exports,
		"-std=c2x", "-Wall", "-Wextra", "-Werror", "-I" + directory, "-o", library, source,
	})...)
	if err != nil {
		return err
	}
	return checkExports(library, known, sysmonAbsent)
}

func (b *builder) installSysmonHeader() error {
	return os.WriteFile(filepath.Join(b.headers, "sysmon.h"), sysmonHeader, 0o644)
}
