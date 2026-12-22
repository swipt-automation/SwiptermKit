package main

import (
	_ "embed"
	"os"
	"path/filepath"
)

//go:embed source/icon/iconutil.m
var iconutilSource []byte

var iconTools = []pkg{{
	name: "iconutil",
	source: gitSource("darling-iconutil-50579a09", "https://github.com/darlinghq/darling.git",
		"50579a09a3fe15e34b2dc660cacd26ca75ed1bec", "src/buildtools/iconset2icns.c"),
	build: func(b *builder, directory, root string) error {
		err := b.command(directory, nil, "sed", "-i", "", "-e", "/^int main/,$d", "-e", `s/"icp4"/"ic04"/`,
			"-e", `s/"icp5"/"ic05"/`, "src/buildtools/iconset2icns.c")
		if err != nil {
			return err
		}
		header, err := wrapperSources.ReadFile("source/wrappers/icns.h")
		if err != nil {
			return err
		}
		if err = os.WriteFile(filepath.Join(directory, "icns.h"), header, 0o644); err != nil {
			return err
		}
		if err = os.WriteFile(filepath.Join(directory, "iconutil.m"), iconutilSource, 0o644); err != nil {
			return err
		}
		return b.compileTool(directory, root, "usr/bin/iconutil", "iconutil.m", "-fobjc-arc",
			"-framework", "Foundation", "-framework", "CoreGraphics", "-framework", "ImageIO")
	},
	ship: []string{"usr/bin/iconutil"},
}}
