package main

import (
	"embed"
	"io/fs"
	"os"
	"path/filepath"
	"slices"
	"strconv"
)

//go:embed source/security/compat.h
var securityToolHeader []byte

//go:embed source/security/port.patch
var securityToolPatch []byte

//go:embed source/security/keychain.patch
var keychainPatch []byte

//go:embed source/security/requirements
var requirementSources embed.FS

func securityUtilities(directory, port string) error {
	sources, err := fs.Sub(requirementSources, "source/security/requirements")
	if err != nil {
		return err
	}
	if err = os.CopyFS(port, sources); err != nil {
		return err
	}
	return os.Symlink(filepath.Join(directory, "OSX/utilities/simulatecrash_assert.h"), filepath.Join(port, "security_utilities/simulatecrash_assert.h"))
}

func (b *builder) buildSecuritySupport(directory string) ([]string, error) {
	port := filepath.Join(directory, "requirements")
	err := securityUtilities(directory, port)
	if err != nil {
		return nil, err
	}
	osx := filepath.Join(directory, "OSX")
	keychain := filepath.Join(osx, "libsecurity_keychain/lib")
	if err = os.WriteFile(filepath.Join(port, "keychain.patch"), keychainPatch, 0o644); err != nil {
		return nil, err
	}
	if err = b.command(keychain, nil, "patch", "-p1", "-i", filepath.Join(port, "keychain.patch")); err != nil {
		return nil, err
	}
	utilities := filepath.Join(osx, "include/security_utilities")
	signing := filepath.Join(osx, "libsecurity_codesigning/lib")
	antlr := filepath.Join(osx, "libsecurity_codesigning/antlr2")
	err = b.command(signing, nil, "patch", "-p1", "-i", filepath.Join(port, "port.patch"))
	if err != nil {
		return nil, err
	}
	err = os.Symlink("security_utilities", filepath.Join(port, "utilities"))
	if err != nil {
		return nil, err
	}
	files, err := filepath.Glob(filepath.Join(antlr, "src/*.cpp"))
	if err != nil {
		return nil, err
	}
	files = slices.DeleteFunc(files, func(file string) bool { return filepath.Base(file) == "dll.cpp" })
	for _, name := range []string{"antlrplugin", "RequirementLexer", "RequirementParser", "reqmaker", "drmaker", "reqdumper", "reqinterp", "reqreader", "requirement", "csutilities", "SecRequirement"} {
		files = append(files, filepath.Join(signing, name+".cpp"))
	}
	for _, name := range []string{"alloc", "errors", "cfutilities", "threading", "globalizer", "hashing", "unix++", "blob"} {
		files = append(files, filepath.Join(utilities, name+".cpp"))
	}
	files = append(files, filepath.Join(keychain, "SecIdentity.cpp"), filepath.Join(keychain, "SecPolicy.cpp"), filepath.Join(keychain, "IdentityCursor.cpp"))
	files = append(files, filepath.Join(osx, "include/security_cdsa_utilities/cssmdata.cpp"), "api.cpp")
	err = b.command(port, nil, b.cc, slices.Concat(b.cflags, []string{
		"-DNDEBUG", "-DSECURITY_REQUIREMENTS_ONLY", "-std=c++17", "-fvisibility=hidden", "-fvisibility-inlines-hidden",
		"-Wno-deprecated-declarations", "-Wno-vla-cxx-extension", "-I.", "-isystem", b.headers, "-I" + filepath.Join(osx, "include"),
		"-I" + antlr, "-I" + signing, "-I" + osx, "-c",
	}, files)...)
	if err != nil {
		return nil, err
	}
	return filepath.Glob(filepath.Join(port, "*.o"))
}

func securityFramework() pkg {
	const installName = "/System/Library/Frameworks/Security.framework/Versions/A/Security"
	return pkg{
		name:     "libsecurity",
		wrappers: true,
		source:   securitySource,
		extra:    []source{caSource},
		build: func(b *builder, directory, root string) error {
			certificates, err := b.sourcePath(caSource)
			if err != nil {
				return err
			}
			objects, err := b.buildSecuritySupport(directory)
			if err != nil {
				return err
			}
			cms, err := b.buildSMIME(directory)
			if err != nil {
				return err
			}
			objects = append(objects, cms...)
			return b.buildWrapper(filepath.Join(directory, "wrapper"), root, wrapper{
				installName: installName,
				source:      "Security",
				cflags: []string{
					"-Wno-deprecated-declarations", "-isystem", b.headers, "-isystem", filepath.Join(b.deps, "include"),
					"-DSECURITY_ANCHORS=" + strconv.Quote(filepath.Join(certificates, filepath.Base(caSource.url))),
				},
				ldflags: append(objects, "-lc++",
					"-framework", "Foundation", "-framework", "CoreFoundation", "-lobjc",
					"-Wl,-load_hidden,"+filepath.Join(b.deps, "lib", "libcrypto.a"), "-Wl,-dead_strip",
				),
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
		err = securityUtilities(directory, filepath.Join(directory, "requirements"))
	}
	if err == nil {
		err = securityCMSHeaders(directory, tool)
	}
	if err == nil {
		err = os.Symlink(filepath.Join(directory, "OSX/include/security_keychain/TrustSettingsSchema.h"), filepath.Join(tool, "Security/TrustSettingsSchema.h"))
	}
	if err == nil {
		err = b.command(tool, nil, b.cc, slices.Concat(b.cflags, []string{
			"-c", "-DNDEBUG", "-std=c++17", "-Wno-deprecated-declarations", "-I.", "-I../../requirements", "-I../../OSX/include", "-isystem", b.headers,
			"../../OSX/libsecurity_cdsa_utils/lib/cuPem.cpp", "../../OSX/include/security_utilities/simpleprefs.cpp",
			"../../OSX/include/security_utilities/errors.cpp", "user_trust_enable.cpp",
		})...)
	}
	if err != nil {
		return err
	}
	return b.command(tool, nil, b.cc, slices.Concat(b.cflags, []string{
		"-fobjc-arc", "-DNDEBUG", "-Wno-deprecated-declarations", "-I../../OSX", "-I../../OSX/include",
		"-I.", "-I../../OSX/utilities", "-I../../OSX/sec/Security", "-isystem", b.headers, "-include", "compat.h", "-Wl,-dead_strip",
		"security.c", "readline.c", "leaks.c", "display_error_code.c", "access_utils.c",
		"keychain_add.c", "keychain_create.c", "keychain_delete.c", "keychain_list.c", "keychain_lock.c",
		"keychain_set_settings.c", "keychain_show_info.c", "keychain_unlock.c", "keychain_utilities.c",
		"key_create.c", "identity_prefs.c", "cmsutil.c", "../../OSX/include/security_asn1/secErrorStr.c",
		"keychain_find.c", "keychain_import.c", "keychain_export.m", "identity_find.m", "trusted_cert_add.c",
		"trusted_cert_dump.c", "trusted_cert_utils.c", "trusted_cert_ssl.m", "trust_settings_impexp.c",
		"verify_cert.c", "authz.c", "requirement.c", "../../OSX/utilities/fileIo.c", "../../OSX/sec/Security/SecBase64.c",
		"../../OSX/libsecurity_cdsa_utils/lib/cuEnc64.c", "cuPem.o", "simpleprefs.o", "errors.o", "user_trust_enable.o", "smartcards.m",
		"-lc++", "-framework", "Security",
		"-framework", "Foundation", "-framework", "CoreFoundation", "-framework", "Network", "-o", target,
	})...)
}
