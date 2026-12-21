package main

import (
	_ "embed"
	"os"
	"path/filepath"
)

//go:embed source/dstools.patch
var dsToolsPatch []byte

var directoryFiles = appleSource("files-974.120.2")

var directoryTools = []pkg{
	{
		name:   "DSTools",
		source: appleSource("DSTools-162"),
		extra:  []source{libinfoSource, directoryFiles},
		build: func(b *builder, directory, root string) error {
			libinfo, err := b.sourcePath(libinfoSource)
			if err != nil {
				return err
			}
			files, err := b.sourcePath(directoryFiles)
			if err != nil {
				return err
			}
			err = os.WriteFile(filepath.Join(directory, "port.patch"), dsToolsPatch, 0o644)
			if err == nil {
				err = b.command(directory, nil, "patch", "-p1", "-i", "port.patch")
			}
			if err == nil {
				err = b.compileTool(directory, root, "usr/bin/dsmemberutil", "dsmbrutil/dsmbrutil.c")
			}
			if err != nil {
				return err
			}
			// iOS has no RPC database. Use Libinfo's file backend so lookups read the guest's /etc/rpc.
			err = copyFiles(directory, map[string]string{filepath.Join(libinfo, "rpc.subproj/getrpcent.c"): "getrpcent.c"})
			if err == nil {
				err = edit(filepath.Join(directory, "getrpcent.c"), "_old_", "")
			}
			if err == nil {
				err = b.compileTool(directory, root, "usr/bin/dscacheutil", "-std=gnu17", "-Wno-deprecated-non-prototype",
					"dscacheutil/dscacheutil.m", "getrpcent.c")
			}
			if err != nil {
				return err
			}
			return copyFiles(root, map[string]string{filepath.Join(files, "private/etc/rpc"): "private/etc/rpc"})
		},
		ship: []string{"usr/bin/dsmemberutil", "usr/bin/dscacheutil", "private/etc/rpc"},
	},
}
