package main

import (
	"embed"
	"os"
	"path/filepath"
	"slices"
)

//go:embed source/archive
var archiveSources embed.FS

func (b *builder) prepareArchiveTool(directory, root, name string) error {
	patch, err := archiveSources.ReadFile("source/archive/" + name + ".patch")
	if err == nil {
		err = os.WriteFile(filepath.Join(directory, "port.patch"), patch, 0o644)
	}
	if err == nil {
		err = b.command(directory, nil, "patch", "-p1", "-i", "port.patch")
	}
	if err != nil {
		return err
	}
	return os.MkdirAll(root, 0o755)
}

func (b *builder) buildArchiveCommand(directory, output string, args ...string) error {
	archive := filepath.Join(b.work, "root/libarchive/usr")
	return b.command(directory, nil, b.cc, slices.Concat(b.cflags, args, []string{
		"-I" + filepath.Join(archive, "include"), filepath.Join(archive, "lib/libarchive.a"),
		"-lexpat", "-llzma", "-lbz2", "-lz", "-liconv", "-o", output,
	})...)
}

var archiveTools = []pkg{
	{
		name: "bomcmds",
		source: gitSource("bomcmds-1", "https://github.com/LibreDarwin/BomCmds.git",
			"bomcmds-1", "src/libbom", "src/lsbom", "src/mkbom"),
		build: func(b *builder, directory, root string) error {
			bin := filepath.Join(root, "usr/bin")
			if err := b.prepareArchiveTool(directory, bin, "bomcmds"); err != nil {
				return err
			}
			flags := append(slices.Clone(b.cflags), "-std=c2x", "-D_DARWIN_C_SOURCE", "-Isrc", "-Wl,-dead_strip")
			err := b.command(directory, nil, b.cc, append(flags, "-o", filepath.Join(bin, "lsbom"),
				"src/lsbom/lsbom.c", "src/libbom/bom_read.c")...)
			if err != nil {
				return err
			}
			files, err := filepath.Glob(filepath.Join(directory, "src/libbom/*.c"))
			if err != nil {
				return err
			}
			return b.command(directory, nil, b.cc, slices.Concat(flags, files, []string{
				"src/mkbom/mkbom.c", "-framework", "CoreFoundation", "-o", filepath.Join(bin, "mkbom"),
			})...)
		},
		ship: []string{"usr/bin/lsbom", "usr/bin/mkbom"},
	},
	{
		name: "ditto",
		source: gitSource("darling-50579a09", "https://github.com/darlinghq/darling.git",
			"50579a09a3fe15e34b2dc660cacd26ca75ed1bec", "src/ditto"),
		build: func(b *builder, directory, root string) error {
			bin := filepath.Join(root, "usr/bin")
			if err := b.prepareArchiveTool(directory, bin, "ditto"); err != nil {
				return err
			}
			return b.buildArchiveCommand(directory, filepath.Join(bin, "ditto"), "src/ditto/ditto.c")
		},
		ship: []string{"usr/bin/ditto"},
	},
	{
		name: "xip",
		build: func(b *builder, directory, root string) error {
			content, err := archiveSources.ReadFile("source/archive/xip.c")
			if err == nil {
				err = os.WriteFile(filepath.Join(directory, "xip.c"), content, 0o644)
			}
			output := filepath.Join(root, "usr/bin/xip")
			if err == nil {
				err = os.MkdirAll(filepath.Dir(output), 0o755)
			}
			if err != nil {
				return err
			}
			return b.buildArchiveCommand(directory, output, "xip.c", "-std=c2x", "-Wall", "-Wextra", "-Werror",
				"-Wno-deprecated-declarations", "-I"+filepath.Join(b.work, "build/libxar/xar/include"),
				"-lxar", "-lcompression", "-framework", "Security", "-framework", "CoreFoundation")
		},
		ship: []string{"usr/bin/xip"},
	},
	{
		name: "pkgutil",
		source: gitSource("darling-installer-c95fb2af", "https://github.com/darlinghq/darling-installer.git",
			"c95fb2af16babef6284eb853e6f24c8f1a7a8df7", "src"),
		build: func(b *builder, directory, root string) error {
			bin := filepath.Join(root, "usr/sbin")
			if err := b.prepareArchiveTool(directory, bin, "pkgutil"); err != nil {
				return err
			}
			return b.command(filepath.Join(directory, "src"), nil, b.cc+"++", append(slices.Clone(b.cflags),
				"-std=c++14", "-I.", "-Dmain_pkgutil=main", `-DRECEIPTS_DIR="/private/var/db/receipts"`,
				"main-pkgutil.cpp", "pkg/ReceiptsDb.cpp", "archive/FileReader.cpp",
				"bom/BOMBTree.cpp", "bom/BOMFilesBTree.cpp", "bom/BOMStore.cpp",
				"-framework", "CoreFoundation", "-Wl,-dead_strip", "-o", filepath.Join(bin, "pkgutil"))...)
		},
		ship: []string{"usr/sbin/pkgutil"},
	},
}
