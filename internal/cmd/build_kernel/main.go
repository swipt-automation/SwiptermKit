package main

import (
	"flag"
	"log"
	"path/filepath"
	"runtime"

	"github.com/swipt-automation/SwiptermKit/internal/kernelbuild"
	"github.com/swipt-automation/SwiptermKit/internal/tool"
)

const (
	headerPath       = "arch/swipterm/include/asm/host.h"
	outputPath       = "build/vmlinux"
	headerOutputPath = "build/asm/host.h"
	modulesPath      = "build/modules.cpio"
)

func main() {
	android := flag.Bool("android", false, "build the Android ELF kernel on macOS")
	flag.Parse()
	if runtime.GOOS == "darwin" && !*android {
		err := kernelbuild.BuildApple(flag.Arg(0))
		if err != nil {
			log.Fatal(err)
		}
		return
	}
	kernelbuild.Main("internal/cmd/build_kernel", "build", flag.Arg(0), build)
}

func build(tree kernelbuild.Tree) error {
	err := tree.BuildKernel("aarch64-linux-gnu")
	if err != nil {
		return err
	}
	err = tool.CopyFile(filepath.Join(tree.Output, "vmlinux"), outputPath, 0o644)
	if err != nil {
		return err
	}
	err = tool.CopyFile(filepath.Join(tree.Source, headerPath), headerOutputPath, 0o644)
	if err != nil {
		return err
	}
	return tree.PackageModules(modulesPath)
}
