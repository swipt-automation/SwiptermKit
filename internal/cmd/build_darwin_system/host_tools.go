package main

import (
	"os"
	"path/filepath"
	"slices"
)

var hostTools = []pkg{{
	name:   "caffeinate",
	source: appleSource("PowerManagement-1846.120.8.0.1"),
	build: func(b *builder, directory, root string) error {
		file := filepath.Join(directory, "caffeinate", "caffeinate.c")
		err := edit(file, "#include <IOKit/pwr_mgt/IOPMLibPrivate.h>", `#define kIOPMAssertionUserIsActive CFSTR("UserIsActive")
#define kIOPMAssertionOnBehalfOfPID CFSTR("AssertionOnBehalfOfPID")`)
		if err != nil {
			return err
		}
		err = edit(file, "result = kIOReturnSuccess;", `if (access("/usr/local/libexec/swipterm-caffeinate", X_OK) == 0) {
        FILE *lease = popen("exec /usr/local/libexec/swipterm-caffeinate", "r+");
        if (!lease || getc(lease) != '+') {
            fprintf(stderr, "caffeinate: failed to keep the host app active\n");
            result = 1;
            goto finish;
        }
    }
    result = kIOReturnSuccess;`)
		if err != nil {
			return err
		}
		output := filepath.Join(root, "usr", "bin", "caffeinate")
		if err = os.MkdirAll(filepath.Dir(output), 0o755); err != nil {
			return err
		}
		return b.command(directory, nil, b.cc, slices.Concat(b.cflags, []string{
			"-o", output, file, "-framework", "IOKit", "-framework", "CoreFoundation",
		})...)
	},
	ship: []string{"usr/bin/caffeinate"},
}}
