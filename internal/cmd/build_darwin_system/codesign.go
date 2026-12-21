package main

import (
	"embed"
	"io/fs"
	"os"
	"path"
	"path/filepath"
	"slices"
)

//go:embed source/codesign source/derq source/wrappers/Security/codesign_settings.h
var securitySources embed.FS

func securityTool(name string, shared ...string) pkg {
	output := path.Join("usr", "bin", name)
	return pkg{
		name: name,
		build: func(b *builder, directory string, root string) error {
			sources, err := fs.Glob(securitySources, path.Join("source", name, "*"))
			if err != nil {
				return err
			}
			var files []string
			for _, source := range append(sources, shared...) {
				content, err := securitySources.ReadFile(source)
				if err != nil {
					return err
				}
				target := filepath.Join(directory, path.Base(source))
				if path.Ext(source) == ".m" {
					files = append(files, target)
				}
				err = os.WriteFile(target, content, 0o644)
				if err != nil {
					return err
				}
			}
			target := filepath.Join(root, filepath.FromSlash(output))
			err = os.MkdirAll(filepath.Dir(target), 0o755)
			if err != nil {
				return err
			}
			xnu, err := b.sourcePath(xnuSource)
			if err != nil {
				return err
			}
			var crypto []string
			if name == "codesign" {
				crypto = []string{
					"-isystem", filepath.Join(b.deps, "include"),
					"-Wl,-load_hidden," + filepath.Join(b.deps, "lib", "libcrypto.a"), "-Wl,-dead_strip",
				}
			}
			return b.command(directory, nil, b.cc, slices.Concat(b.cflags, crypto, []string{
				"-std=c2x", "-Wall", "-Wextra", "-Werror", "-fobjc-arc",
				"-isystem", b.headers, "-idirafter", filepath.Join(xnu, "EXTERNAL_HEADERS"),
				"-framework", "CoreFoundation", "-framework", "Foundation", "-framework", "Security",
				"-lCoreEntitlements", "-o", target,
			}, files)...)
		},
		ship: []string{output},
	}
}
