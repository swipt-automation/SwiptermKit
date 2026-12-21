package main

import (
	_ "embed"
	"os"
	"path/filepath"
	"slices"
)

//go:embed source/sh.c
var shSource []byte

//go:embed source/su.patch
var suPatch []byte

var unixTools = []pkg{
	{
		name: "su",
		// This pre-PAM release uses crypt(3), backed by the container's local directory.
		source: appleSource("shell_cmds-18"),
		build: func(b *builder, directory, root string) error {
			err := os.WriteFile(filepath.Join(directory, "su.patch"), suPatch, 0o644)
			if err == nil {
				err = b.command(directory, nil, "patch", "-p1", "-i", "su.patch")
			}
			if err != nil {
				return err
			}
			return b.compileTool(directory, root, "usr/bin/su", "-std=gnu17", "su/su.c")
		},
		ship: []string{"usr/bin/su"},
	},
	{
		name:   "iconv",
		source: appleSource("libiconv-115.120.2"),
		build: func(b *builder, directory, root string) error {
			// Older iOS libiconv exposes the public interface but lacks Citrus' __iconv.
			err := edit(filepath.Join(directory, "iconv/iconv.c"), "ret = __iconv(cd, &in, &inbytes, &out, &outbytes,\n\t\t\t    0, &inval);",
				"ret = iconv(cd, &in, &inbytes, &out, &outbytes);\n\t\t\tinval = ret == (size_t)-1 ? 0 : ret;")
			if err != nil {
				return err
			}
			return b.compileTool(directory, root, "usr/bin/iconv", "iconv/iconv.c", "-liconv")
		},
		ship: []string{"usr/bin/iconv"},
	},
	{
		name:   "logger",
		source: appleSource("remote_cmds-308"),
		build: func(b *builder, directory, root string) error {
			return b.xcode(directory, root, "remote_cmds", []string{"logger"})
		},
		ship: []string{"usr/bin/logger"},
	},
}

func (b *builder) compileTool(directory, root, name string, arguments ...string) error {
	output := filepath.Join(root, name)
	if err := os.MkdirAll(filepath.Dir(output), 0o755); err != nil {
		return err
	}
	return b.command(directory, nil, b.cc, slices.Concat(b.cflags, []string{"-isystem", b.headers, "-o", output}, arguments)...)
}
