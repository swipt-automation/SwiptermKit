package main

import (
	_ "embed"
	"os"
	"path/filepath"
)

//go:embed source/tiff/tiffutil.patch
var tiffUtilPatch []byte

var akTIFFSource = gitSource("akcmds-f1be848c", "https://github.com/Remorix/AKCmds.git",
	"f1be848c53e9c8545c6dcea75451d7ab4914e551", "tiffutil")

var tiffTools = []pkg{{
	name: "tiffutil",
	source: gitSource("libtiff-4.4.0", "https://gitlab.com/libtiff/libtiff.git",
		"b6a17e567f143fab49734a9e09e5bafeb6f97354"),
	extra: []source{akTIFFSource},
	build: (*builder).buildTIFFUtil,
	ship:  []string{"usr/bin/tiffutil"},
}}

func (b *builder) buildTIFFUtil(directory, root string) error {
	source, err := b.sourcePath(akTIFFSource)
	if err != nil {
		return err
	}
	source = filepath.Join(source, "tiffutil")
	err = copyFiles(directory, map[string]string{
		filepath.Join(source, "tiffutil.m"):                          "tiffutil.m",
		filepath.Join(source, "tiffdump_wrapper.c"):                  "tiffdump_wrapper.c",
		filepath.Join(source, "overlay/libtiff/tif_print_apple.inc"): "libtiff/tif_print_apple.inc",
	})
	if err == nil {
		// macOS tiffutil still splits uncompressed strips into 8 KiB chunks.
		err = b.command(directory, nil, "patch", "-p1", "-i", filepath.Join(source, "patches/0002-tif_print-match-apple-tiffutil-output.patch"))
	}
	if err == nil {
		err = os.WriteFile(filepath.Join(directory, "port.patch"), tiffUtilPatch, 0o644)
	}
	if err == nil {
		err = b.command(directory, nil, "patch", "-p1", "-i", "port.patch")
	}
	if err == nil {
		err = b.command(directory, b.compilerEnvironment(), "cmake", "-S", ".", "-B", "obj",
			"-DBUILD_SHARED_LIBS=OFF", "-Dcxx=OFF", "-Djpeg=OFF", "-Djbig=OFF", "-Dlerc=OFF",
			"-Dlzma=OFF", "-Dzstd=OFF", "-Dwebp=OFF", "-Dlibdeflate=OFF", "-Dzlib=ON",
			"-DZLIB_LIBRARY="+filepath.Join(b.sdk, "usr/lib/libz.tbd"), "-DZLIB_INCLUDE_DIR="+filepath.Join(b.sdk, "usr/include"))
	}
	if err == nil {
		err = b.command(directory, nil, "cmake", "--build", "obj", "--target", "tiff", "--parallel", b.jobs)
	}
	if err != nil {
		return err
	}
	return b.compileTool(directory, root, "usr/bin/tiffutil",
		"-Iobj/libtiff", "-Iobj/port", "-Ilibtiff", "-Iport", `-DLOCAL_TIFFDUMP_PATH="tools/tiffdump.c"`,
		"-DTIFFUTIL_VERSION=350", "-fobjc-arc", "-Wl,-dead_strip", "tiffutil.m", "tiffdump_wrapper.c",
		"obj/libtiff/libtiff.a", "-lz", "-framework", "Foundation", "-framework", "CoreFoundation",
		"-framework", "CoreGraphics", "-framework", "ImageIO")
}
