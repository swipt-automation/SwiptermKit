package main

import (
	"bytes"
	"embed"
	"io/fs"
	"os"
	"path/filepath"
	"slices"
)

//go:embed source/security/smime
var smimeSources embed.FS

func securityCMSHeaders(directory, port string) error {
	include := filepath.Join(port, "Security")
	if err := os.MkdirAll(include, 0o755); err != nil {
		return err
	}
	headers := filepath.Join(directory, "header_symlinks/Security")
	files, err := filepath.Glob(filepath.Join(headers, "SecCms*.h"))
	if err != nil {
		return err
	}
	files = append(files, filepath.Join(headers, "SecSMIME.h"))
	for _, name := range []string{"tsaSupport.h", "tsaTemplates.h"} {
		files = append(files, filepath.Join(directory, "OSX/libsecurity_smime/lib", name))
	}
	for _, file := range files {
		data, err := os.ReadFile(file)
		if err != nil {
			return err
		}
		data = bytes.ReplaceAll(data, []byte(", bridgeos,"), []byte(","))
		if err = os.WriteFile(filepath.Join(include, filepath.Base(file)), data, 0o644); err != nil {
			return err
		}
	}
	for _, name := range []string{"SecCertificatePriv.h", "SecPolicyPriv.h", "SecIdentitySearchPriv.h"} {
		if err := os.Symlink("../compat.h", filepath.Join(include, name)); err != nil {
			return err
		}
	}
	return nil
}

func (b *builder) buildSMIME(directory string) ([]string, error) {
	port := filepath.Join(directory, "smime")
	sources, err := fs.Sub(smimeSources, "source/security/smime")
	if err != nil {
		return nil, err
	}
	if err = os.CopyFS(port, sources); err != nil {
		return nil, err
	}
	if err = securityCMSHeaders(directory, port); err != nil {
		return nil, err
	}
	for _, name := range []string{
		"Security/SecKeyPriv.h", "Security/SecBasePriv.h", "Security/SecCertificateInternal.h",
		"Security/SecIdentityPriv.h", "Security/SecTrustPriv.h", "Security/SecItemPriv.h",
		"utilities/SecCFWrappers.h", "CommonCrypto/CommonRandomSPI.h",
	} {
		path := filepath.Join(port, name)
		if err = os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
			return nil, err
		}
		if err = os.Symlink("../compat.h", path); err != nil {
			return nil, err
		}
	}
	osx := filepath.Join(directory, "OSX")
	asn := filepath.Join(osx, "include/security_asn1")
	for _, name := range []string{"SecAsn1Types", "SecAsn1Templates", "SecAsn1Coder", "secasn1t", "keyTemplates", "X509Templates", "nameTemplates"} {
		if err = os.Symlink(filepath.Join(asn, name+".h"), filepath.Join(port, "Security", name+".h")); err != nil {
			return nil, err
		}
	}
	desktop := filepath.Join(osx, "libsecurity_smime/lib")
	mobile := filepath.Join(directory, "libsecurity_smime/lib")
	for _, name := range []string{"cmscipher.c", "cmspubkey.c", "crypto-embedded.c"} {
		data, err := os.ReadFile(filepath.Join(mobile, name))
		if err != nil {
			return nil, err
		}
		if err = os.WriteFile(filepath.Join(desktop, name), data, 0o644); err != nil {
			return nil, err
		}
	}
	if err = b.command(desktop, nil, "patch", "-p1", "-i", filepath.Join(port, "port.patch")); err != nil {
		return nil, err
	}
	flags := slices.Concat(b.cflags, []string{
		"-c", "-DNDEBUG", "-fvisibility=hidden", "-Wno-deprecated-declarations", "-I.", "-I../requirements",
		"-I../OSX", "-I../OSX/include", "-I" + desktop, "-I" + asn, "-isystem", b.headers,
	})
	var files []string
	for _, name := range []string{
		"nsprPortX", "plarena", "secasn1d", "secasn1e", "secasn1u", "secport", "SecAsn1TimeUtils", "SecAsn1Coder",
		"SecAsn1Templates", "X509Templates", "keyTemplates", "nameTemplates", "nssUtils",
	} {
		files = append(files, filepath.Join(asn, name+".c"))
	}
	if err = b.command(port, nil, b.cc, slices.Concat(flags, files)...); err != nil {
		return nil, err
	}
	if err = b.command(port, nil, b.cc, append(flags, "-std=c++17", "-fvisibility-inlines-hidden",
		filepath.Join(desktop, "siginfoUtils.cpp"), "../OSX/include/security_utilities/simpleprefs.cpp")...); err != nil {
		return nil, err
	}
	files, err = filepath.Glob(filepath.Join(desktop, "*.c"))
	if err != nil {
		return nil, err
	}
	files = slices.DeleteFunc(files, func(path string) bool { return filepath.Base(path) == "SecCMS.c" })
	if err = b.command(port, nil, b.cc, slices.Concat(flags, []string{"-include", "compat.h"}, files)...); err != nil {
		return nil, err
	}
	return filepath.Glob(filepath.Join(port, "*.o"))
}
