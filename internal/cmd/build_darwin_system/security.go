package main

import (
	_ "embed"
	"os"
	"path/filepath"
	"slices"
	"strconv"
)

//go:embed source/security/compat.h
var securityToolHeader []byte

//go:embed source/security/port.patch
var securityToolPatch []byte

func securityFramework() pkg {
	const installName = "/System/Library/Frameworks/Security.framework/Versions/A/Security"
	return pkg{
		name:  "libsecurity",
		extra: []source{caSource},
		build: func(b *builder, directory, root string) error {
			certificates, err := b.sourcePath(caSource)
			if err != nil {
				return err
			}
			return b.buildWrapper(directory, root, wrapper{
				installName: installName,
				source:      "Security",
				cflags: []string{
					"-Wno-deprecated-declarations", "-isystem", filepath.Join(b.deps, "include"),
					"-DSECURITY_ANCHORS=" + strconv.Quote(filepath.Join(certificates, filepath.Base(caSource.url))),
				},
				ldflags: []string{
					"-framework", "Foundation", "-framework", "CoreFoundation", "-lobjc",
					"-Wl,-load_hidden," + filepath.Join(b.deps, "lib", "libcrypto.a"), "-Wl,-dead_strip",
				},
			})
		},
		ship: []string{"System/Library/Frameworks/Security.framework/"},
	}
}

func (b *builder) buildSecurityTool(directory, root string) error {
	tool := filepath.Join(directory, "SecurityTool", "macOS")
	target := filepath.Join(root, "usr/bin/security")
	err := os.MkdirAll(filepath.Dir(target), 0o755)
	if err == nil {
		err = os.WriteFile(filepath.Join(directory, "port.patch"), securityToolPatch, 0o644)
	}
	if err == nil {
		err = b.command(directory, nil, "patch", "-p1", "-i", "port.patch")
	}
	if err == nil {
		err = os.WriteFile(filepath.Join(tool, "compat.h"), securityToolHeader, 0o644)
	}
	if err == nil {
		err = b.command(tool, nil, b.cc, slices.Concat(b.cflags, []string{
			"-c", "../../OSX/libsecurity_cdsa_utils/lib/cuPem.cpp", "-o", "cuPem.o",
		})...)
	}
	if err != nil {
		return err
	}
	return b.command(tool, nil, b.cc, slices.Concat(b.cflags, []string{
		"-fobjc-arc", "-DNDEBUG", "-Wno-deprecated-declarations", "-I../../OSX", "-I../../OSX/include",
		"-I../../OSX/sec/Security", "-include", "compat.h", "-Wl,-dead_strip",
		"security.c", "readline.c", "leaks.c", "display_error_code.c", "access_utils.c",
		"keychain_add.c", "keychain_create.c", "keychain_delete.c", "keychain_list.c", "keychain_lock.c",
		"keychain_set_settings.c", "keychain_show_info.c", "keychain_unlock.c", "keychain_utilities.c",
		"keychain_find.c", "keychain_import.c", "keychain_export.m", "identity_find.m", "trusted_cert_add.c",
		"trusted_cert_dump.c", "trusted_cert_utils.c", "trusted_cert_ssl.m", "trust_settings_impexp.c",
		"verify_cert.c", "authz.c", "../../OSX/utilities/fileIo.c", "../../OSX/sec/Security/SecBase64.c",
		"../../OSX/libsecurity_cdsa_utils/lib/cuEnc64.c", "cuPem.o", "-lc++", "-framework", "Security",
		"-framework", "Foundation", "-framework", "CoreFoundation", "-framework", "Network", "-o", target,
	})...)
}
