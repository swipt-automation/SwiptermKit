package main

import (
	_ "embed"
	"os"
	"path/filepath"
	"strconv"
	"strings"

	"github.com/swipt-automation/SwiptermKit/internal/tool"
)

var freebsdSource = gitSource("freebsd-src-13.2.0", "https://github.com/freebsd/freebsd-src.git", "release/13.2.0",
	"sys/kern/subr_sbuf.c", "sys/kern/subr_prf.c", "sys/sys/ctype.h", "usr.bin/man", "contrib/mandoc")

//go:embed source/vim.patch
var vimPatch []byte

//go:embed source/man.patch
var manPatch []byte

var terminalTools = []pkg{
	{
		name:   "vim",
		source: appleSource("vim-167"),
		build: func(b *builder, directory, root string) error {
			err := os.WriteFile(filepath.Join(directory, "vim.patch"), vimPatch, 0o644)
			if err == nil {
				err = b.command(directory, nil, "patch", "-p1", "-i", "vim.patch")
			}
			if err != nil {
				return err
			}
			return b.xcode(directory, root, "vim", []string{"all"}, "ALTERNATE_OWNER="+strconv.Itoa(os.Getuid()),
				"ALTERNATE_GROUP="+strconv.Itoa(os.Getgid()), "ALTERNATE_MODE=u+rwX,go+rX")
		},
		ship: []string{"usr/bin/*", "usr/share/vim/", "usr/share/man/"},
	},
	{
		name:   "pico",
		source: gitSource("alpine-2.26", "https://repo.or.cz/alpine.git", "v2.26"),
		build:  (*builder).buildPico,
		ship:   []string{"usr/bin/*", "usr/share/man/"},
	},
	{
		name:   "screen",
		source: appleSource("screen-29"),
		build: func(b *builder, directory, root string) error {
			return b.xcode(directory, root, "screen", []string{"screen"}, "GCC_PREPROCESSOR_DEFINITIONS=")
		},
		ship: []string{"usr/bin/screen", "usr/share/screen/", "usr/share/man/"},
	},
	{
		name:   "man",
		source: freebsdSource,
		build:  (*builder).buildMan,
		ship:   []string{"usr/bin/*", "usr/share/man/"},
	},
	{
		name:   "doc_cmds",
		source: appleSource("doc_cmds-69"),
		build: func(b *builder, directory, root string) error {
			return b.xcode(directory, root, "doc_cmds", []string{"makewhatis"})
		},
		ship: []string{"usr/libexec/makewhatis*", "usr/share/man/"},
	},
}

func (b *builder) buildPico(directory, root string) error {
	err := b.configure(directory, "--prefix=/usr", "--disable-nls", "--disable-dependency-tracking",
		"--without-ssl", "--without-ldap", "--without-krb5", "--without-smime", "--without-tcl",
		"alpine_os_credential_cache=no", "ac_cv_func_qsort_argtype=void")
	if err == nil {
		err = b.make(directory, "-j1", "c-client.d", "c-client", "BINARIES=utf8.o")
	}
	if err == nil {
		err = b.make(filepath.Join(directory, "pith"), "helptext.h")
	}
	for _, subdir := range []string{"pith/osdep", "pith/charconv", "pico/osdep"} {
		if err != nil {
			return err
		}
		err = b.make(filepath.Join(directory, subdir))
	}
	if err == nil {
		err = b.make(filepath.Join(directory, "pico"), "pico", "LIBS=-lncurses")
	}
	if err == nil {
		err = tool.CopyFile(filepath.Join(directory, "pico", "pico"), filepath.Join(root, "usr/bin/pico"), 0o755)
	}
	if err == nil {
		err = tool.CopyFile(filepath.Join(directory, "doc/man1/pico.1"), filepath.Join(root, "usr/share/man/man1/pico.1"), 0o644)
	}
	if err == nil {
		err = os.Symlink("pico", filepath.Join(root, "usr/bin/nano"))
	}
	if err != nil {
		return err
	}
	return os.Symlink("pico.1", filepath.Join(root, "usr/share/man/man1/nano.1"))
}

func (b *builder) buildMan(directory, root string) error {
	mandoc := filepath.Join(directory, "contrib/mandoc")
	config := "PREFIX=/usr\nOSNAME=macOS\nCFLAGS='" + strings.Join(b.cflags, " ") + "'\n"
	err := edit(filepath.Join(mandoc, "msec.in"), `"FreeBSD `, `"`)
	if err == nil {
		err = os.WriteFile(filepath.Join(mandoc, "configure.local"), []byte(config), 0o644)
	}
	if err == nil {
		err = b.configure(mandoc)
	}
	if err == nil {
		err = b.make(mandoc, "mandoc")
	}
	if err == nil {
		err = tool.CopyFile(filepath.Join(mandoc, "mandoc"), filepath.Join(root, "usr/bin/mandoc"), 0o755)
	}
	if err == nil {
		err = os.WriteFile(filepath.Join(directory, "man.patch"), manPatch, 0o644)
	}
	if err == nil {
		err = b.command(directory, nil, "patch", "-p1", "-i", "man.patch")
	}
	man := filepath.Join(directory, "usr.bin/man")
	if err == nil {
		err = tool.CopyFile(filepath.Join(man, "man.sh"), filepath.Join(root, "usr/bin/man"), 0o755)
	}
	if err == nil {
		err = hardlink(root, "usr/bin/man", "usr/bin/manpath", "usr/bin/whatis", "usr/bin/apropos")
	}
	if err != nil {
		return err
	}
	return copyFiles(root, map[string]string{
		filepath.Join(mandoc, "mandoc.1"): "usr/share/man/man1/mandoc.1",
		filepath.Join(man, "man.1"):       "usr/share/man/man1/man.1",
		filepath.Join(man, "manpath.1"):   "usr/share/man/man1/manpath.1",
		filepath.Join(man, "man.conf.5"):  "usr/share/man/man5/man.conf.5",
	})
}
