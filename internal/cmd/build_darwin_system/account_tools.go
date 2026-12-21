package main

import (
	"embed"
	"io/fs"
	"os"
	"path/filepath"

	"github.com/swipt-automation/SwiptermKit/Darwin/shared/account"
)

//go:embed source/accounts
var accountFilesFS embed.FS

var accountTools = pkg{
	name:   "account_tools",
	source: appleSource("system_cmds-1042.120.1"),
	build:  (*builder).buildAccountTools,
	ship:   []string{"usr/bin/*", "usr/share/man/man1/"},
}

func (b *builder) buildAccountTools(directory, root string) error {
	files, err := fs.Sub(accountFilesFS, "source/accounts")
	if err != nil {
		return err
	}
	if err = os.CopyFS(directory, files); err != nil {
		return err
	}
	err = os.WriteFile(filepath.Join(directory, "password.h"), account.PasswordHeader, 0o644)
	if err == nil {
		err = b.command(directory, nil, "patch", "-p1", "-i", "local.patch")
	}
	if err == nil {
		err = b.command(directory, nil, "sed", "-i", "", "-e", "/^#include <OpenDirectory/d",
			"-e", `/^static CFStringRef/,$c\
#endif`, "chpass/open_directory.c")
	}
	if err == nil {
		err = b.compileTool(directory, root, "usr/bin/chpass", "-std=gnu2x", "-I.", "-framework", "CoreFoundation",
			"chpass/chpass.c", "chpass/edit.c", "chpass/field.c", "chpass/table.c", "chpass/util.c", "chpass/open_directory.c", "local.c")
	}
	if err == nil {
		err = hardlink(root, "usr/bin/chpass", "usr/bin/chsh", "usr/bin/chfn")
	}
	if err == nil {
		err = b.compileTool(directory, root, "usr/bin/passwd", "-std=gnu2x", "-framework", "CoreFoundation",
			"passwd/passwd.c", "local_passwd.c")
	}
	if err == nil {
		err = copyFiles(root, map[string]string{
			filepath.Join(directory, "chpass/chpass.1"): "usr/share/man/man1/chpass.1",
			filepath.Join(directory, "passwd/passwd.1"): "usr/share/man/man1/passwd.1",
		})
	}
	if err != nil {
		return err
	}
	return hardlink(root, "usr/share/man/man1/chpass.1", "usr/share/man/man1/chsh.1", "usr/share/man/man1/chfn.1")
}
