package main

import (
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"sync"

	"github.com/sagernet/sing/common"
	"github.com/swipt-automation/SwiptermKit/internal/tool"

	"golang.org/x/sync/errgroup"
)

const (
	kernelFrameworkName = "LibSwiptermKernel"
	kernelRuntimePath   = "Kernel/runtime"
	kernelPath          = buildPath + "/kernel"
)

var kernelRuntimeSources = []string{
	kernelRuntimePath + "/runtime.c",
	kernelRuntimePath + "/image.c",
	kernelRuntimePath + "/stack.S",
	kernelRuntimePath + "/modules.S",
}

var kernelFlags = []string{"-O2", "-g", "-Wall", "-Wextra", "-Werror", "-fvisibility=hidden"}

func buildKernel() error {
	archive := filepath.Join(buildPath, nativeKernel.files[0])
	inputs, err := glob(kernelRuntimePath+"/*", kernelRuntimePath+"/include/*")
	if err != nil {
		return err
	}
	inputs = append(common.Filter(inputs, func(path string) bool { return filepath.Ext(path) != "" }), archive)
	signature := []string{strings.Join(kernelFlags, " ")}
	for _, platform := range platforms {
		sdkVersion, err := tool.Output(exec.Command("xcrun", "--sdk", platform.sdk, "--show-sdk-version"))
		if err != nil {
			return err
		}
		signature = append(signature, sdkVersion)
	}
	extract := sync.OnceValue(func() error {
		err := os.MkdirAll(kernelPath, 0o755)
		if err != nil {
			return err
		}
		return tool.Run(exec.Command("tar", "-xf", archive, "-C", kernelPath))
	})
	return updateXCFramework(kernelFrameworkName, inputs, strings.Join(signature, "\n"), func(platform platform) (string, error) {
		err := extract()
		if err != nil {
			return "", err
		}
		objects, err := buildKernelObjects(platform)
		if err != nil {
			return "", err
		}
		return createFramework(kernelFrameworkName, platform, objects, func(contents, _ string) error {
			header := kernelFrameworkName + ".h"
			err := tool.CopyFile(filepath.Join(kernelRuntimePath, "include", header), filepath.Join(contents, "Headers", header), 0o644)
			if err != nil {
				return err
			}
			err = os.MkdirAll(filepath.Join(contents, "Modules"), 0o755)
			if err != nil {
				return err
			}
			return os.WriteFile(filepath.Join(contents, "Modules", "module.modulemap"), []byte(
				"framework module "+kernelFrameworkName+" {\n    umbrella header \""+header+"\"\n    export *\n}\n"), 0o644)
		})
	})
}

func buildKernelObjects(platform platform) ([]string, error) {
	sdkPath, err := tool.Output(exec.Command("xcrun", "--sdk", platform.sdk, "--show-sdk-path"))
	if err != nil {
		return nil, err
	}
	input := filepath.Join(kernelPath, platform.target)
	directory := filepath.Join(buildPath, platform.sdk, "kernel")
	err = os.MkdirAll(directory, 0o755)
	if err != nil {
		return nil, err
	}
	objects := make([]string, 1+len(kernelRuntimeSources))
	objects[0] = filepath.Join(input, "vmlinux.a")
	var group errgroup.Group
	for index, source := range kernelRuntimeSources {
		output := filepath.Join(directory, filepath.Base(source)+".o")
		objects[1+index] = output
		group.Go(func() error {
			arguments := append([]string{
				"--sdk", platform.sdk, "clang", "-target", platform.target, "-isysroot", sdkPath,
				"-I" + kernelRuntimePath + "/include", "-I" + input,
			}, kernelFlags...)
			if filepath.Ext(source) == ".c" {
				arguments = append(arguments, "-std=gnu2x")
			}
			return tool.Run(exec.Command("xcrun", append(arguments, "-c", source, "-o", output)...))
		})
	}
	err = group.Wait()
	if err != nil {
		return nil, err
	}
	return objects, nil
}
