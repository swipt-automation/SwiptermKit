package main

import (
	_ "embed"
	"os"
	"path/filepath"
)

//go:embed source/defaults/guest.patch
var defaultsPatch []byte

var defaultsTools = []pkg{{
	name: "defaults",
	source: gitSource("foundation_cmds-4b899353", "https://github.com/Remorix/foundation_cmds.git",
		"4b89935396749f390324b162c65a531ae5c52334", "defaults/defaults.m", "defaults/defaults.1"),
	build: func(b *builder, directory, root string) error {
		err := b.command(directory, nil, "unifdef", "-x2", "-UTARGET_OS_OSX", "-o", "defaults.m", "defaults/defaults.m")
		if err == nil {
			err = edit(filepath.Join(directory, "defaults.m"), "NSLog(", "DefaultsError(")
		}
		if err == nil {
			err = os.WriteFile(filepath.Join(directory, "guest.patch"), defaultsPatch, 0o644)
		}
		if err == nil {
			err = b.command(directory, nil, "patch", "-p1", "-i", "guest.patch")
		}
		if err == nil {
			err = b.compileTool(directory, root, "usr/bin/defaults", "-fobjc-arc", "defaults.m",
				"-framework", "Foundation", "-framework", "CoreFoundation")
		}
		if err != nil {
			return err
		}
		return copyFiles(root, map[string]string{filepath.Join(directory, "defaults/defaults.1"): "usr/share/man/man1/defaults.1"})
	},
	ship: []string{"usr/bin/defaults"},
}}
