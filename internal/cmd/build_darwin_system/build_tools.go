package main

import (
	_ "embed"
	"os"
	"path/filepath"
)

//go:embed source/dtrace.patch
var dtracePatch []byte

//go:embed source/mtree_apfs_fsctl.h
var mtreeAPFSHeader []byte

var buildTools = []pkg{
	{
		name:   "mtree",
		source: appleSource("file_cmds-479"),
		build: func(b *builder, directory string, root string) error {
			apfs := filepath.Join(directory, "mtree", "apfs")
			err := os.Mkdir(apfs, 0o755)
			if err == nil {
				err = os.WriteFile(filepath.Join(apfs, "apfs_fsctl.h"), mtreeAPFSHeader, 0o644)
			}
			if err != nil {
				return err
			}
			return b.xcode(directory, root, "file_cmds", []string{"mtree"}, "HEADER_SEARCH_PATHS=$(inherited) $(SRCROOT)/mtree", "OTHER_LDFLAGS=")
		},
		ship: []string{"usr/sbin/mtree"},
	},
	{
		name:   "rsync",
		source: appleSource("rsync-184"),
		build: func(b *builder, directory string, root string) error {
			for _, file := range []string{"openrsync/main.c", "rsync/rsync.h"} {
				err := edit(filepath.Join(directory, file), "#include <os/variant_private.h>", "extern _Bool os_variant_has_internal_content(const char *);")
				if err != nil {
					return err
				}
			}
			// The install phase for Apple's test suite chowns its files to root.
			err := edit(filepath.Join(directory, "rsync.xcodeproj/project.pbxproj"), "2A7979CA2CC89658001B405A /* ShellScript */,", "")
			if err == nil {
				err = b.xcode(directory, root, "rsync", []string{"openrsync", "rsync"})
			}
			if err == nil {
				err = hardlink(root, "usr/bin/rsync", "usr/libexec/rsync/rsync.openrsync")
			}
			if err != nil {
				return err
			}
			return hardlink(root, "AppleInternal/Tests/rsync/rsync.samba", "usr/libexec/rsync/rsync.samba")
		},
		ship: []string{"usr/bin/rsync", "usr/libexec/rsync/"},
	},
	{
		name:   "file",
		source: appleSource("file-106"),
		build: func(b *builder, directory string, root string) error {
			magic := filepath.Join(directory, "file/magic/Magdir")
			const arm64e = ">>>4\t\tbelong&0x00ffffff\t2\t\\be\n"
			err := edit(filepath.Join(magic, "mach"), arm64e, arm64e+">>>4\t\tbelong&0x00ffffff\t12\t\\be.x1\n")
			if err == nil {
				err = edit(filepath.Join(magic, "dyld"), "# by a variable amount of whitespace.", "# by a variable amount of whitespace, except arm64ex and arm64_32.\n")
			}
			if err == nil {
				err = edit(filepath.Join(magic, "dyld"), ">8\tstring/T\tx\t\t%s", `>>7 byte 32
>>>8 string/T x %s
>>7 string arm64ex arm64e with extensions
>>>14 byte x version %c
>>7 string arm64_32 arm64_32`)
			}
			if err != nil {
				return err
			}
			return b.xcode(directory, root, "file", []string{"magic"})
		},
		ship: []string{"usr/bin/file", "usr/share/file/"},
	},
	{
		name:   "dtrace",
		source: appleSource("dtrace-413"),
		build: func(b *builder, directory string, root string) error {
			err := os.WriteFile(filepath.Join(directory, "dtrace.patch"), dtracePatch, 0o644)
			if err == nil {
				err = b.command(directory, nil, "patch", "-p1", "-i", "dtrace.patch")
			}
			if err == nil {
				err = b.xcode(directory, root, "dtrace", []string{"dtrace"}, "RC_ProjectName=dtrace_host")
			}
			if err != nil {
				return err
			}
			return copyFiles(root, map[string]string{filepath.Join(directory, "scripts/dt_cpp.h"): "usr/lib/dtrace/dt_cpp.h"})
		},
		ship: []string{"usr/sbin/dtrace", "usr/lib/dtrace/dt_cpp.h"},
	},
}
