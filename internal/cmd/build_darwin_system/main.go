package main

import (
	"log"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"slices"
	"strconv"
	"strings"

	E "github.com/sagernet/sing/common/exceptions"
	"github.com/swipt-automation/SwiptermKit/internal/tool"
)

const (
	outputPath   = "build/darwin-system.tar.zst"
	manifestPath = "build/darwin-system.manifest"
	digestPath   = "build/darwin-system.digest"
	// The oldest macOS release a supported host maps to: iOS 15 runs the system as macOS 12.
	deploymentTarget = "12.0"
	// The image depends on the toolchain, so the toolchain is part of the sources: a different Xcode is refused rather
	// than producing a different image under the same artifact tag.
	xcodeBuildVersion     = "27B52"
	internalConfiguration = `#include "<DEVELOPER_DIR>/Makefiles/CoreOS/Xcode/BSD.xcconfig"`
)

type builder struct {
	work    string
	sdk     string
	hostSDK string
	cc      string
	jobs    string
	epoch   int64
	headers string
	deps    string
	env     []string
	cflags  []string
}

func main() {
	err := run(os.Args[1:])
	if err != nil {
		log.Fatal(err)
	}
}

func run(names []string) error {
	if runtime.GOOS != "darwin" || runtime.GOARCH != "arm64" {
		return E.New("darwin system builds on darwin/arm64")
	}
	if len(names) == 1 && names[0] == "xcode-build-version" {
		_, err := os.Stdout.WriteString(xcodeBuildVersion + "\n")
		return err
	}
	for _, name := range names {
		if !slices.ContainsFunc(packages, func(p pkg) bool { return p.name == name }) {
			return E.New("unknown package ", name)
		}
	}
	b, err := newBuilder()
	if err != nil {
		return err
	}
	err = b.fetchSources()
	if err != nil {
		return err
	}
	if len(names) == 0 {
		err = remove(b.work, "build", "root", "deps")
		if err != nil {
			return err
		}
	}
	err = b.installHeaders()
	if err != nil {
		return err
	}
	for _, p := range packages {
		if len(names) > 0 && !slices.Contains(names, p.name) {
			continue
		}
		os.Stderr.WriteString("build " + p.name + "\n")
		err = b.buildPackage(p)
		if err != nil {
			return E.Cause(err, "build ", p.name)
		}
	}
	return b.writeSystem()
}

func newBuilder() (*builder, error) {
	cache, err := os.UserCacheDir()
	if err != nil {
		return nil, err
	}
	sdk, err := tool.Output(exec.Command("xcrun", "--sdk", "macosx", "--show-sdk-path"))
	if err != nil {
		return nil, err
	}
	hostSDK, err := tool.Output(exec.Command("xcrun", "--sdk", "iphoneos", "--show-sdk-path"))
	if err != nil {
		return nil, err
	}
	cc, err := tool.Output(exec.Command("xcrun", "--sdk", "macosx", "-f", "clang"))
	if err != nil {
		return nil, err
	}
	developer, err := tool.Output(exec.Command("xcode-select", "-p"))
	if err != nil {
		return nil, err
	}
	xcode, err := tool.Output(exec.Command("xcodebuild", "-version"))
	if err != nil {
		return nil, err
	}
	if !strings.HasSuffix(xcode, "Build version "+xcodeBuildVersion) {
		return nil, E.New("the system image is built with Xcode build ", xcodeBuildVersion, ", not:\n", xcode)
	}
	work := filepath.Join(cache, "swipterm-darwin-system")
	b := &builder{
		work:    work,
		sdk:     sdk,
		hostSDK: hostSDK,
		cc:      cc,
		jobs:    strconv.Itoa(runtime.NumCPU()),
		headers: filepath.Join(work, "include"),
		deps:    filepath.Join(work, "deps"),
	}
	b.epoch, _ = strconv.ParseInt(os.Getenv("SOURCE_DATE_EPOCH"), 10, 64)
	b.cflags = []string{
		"-arch", "arm64", "-isysroot", sdk, "-mmacosx-version-min=" + deploymentTarget,
		"-Os", "-ffile-prefix-map=" + work + "=.",
	}
	home, _ := os.UserHomeDir()
	b.env = []string{
		"PATH=/usr/bin:/bin:/usr/sbin:/sbin",
		"HOME=" + home,
		"TMPDIR=" + os.TempDir(),
		"LANG=C",
		"DEVELOPER_DIR=" + developer,
		"SDKROOT=" + sdk,
		"MACOSX_DEPLOYMENT_TARGET=" + deploymentTarget,
		"ZERO_AR_DATE=1",
		"SOURCE_DATE_EPOCH=" + strconv.FormatInt(b.epoch, 10),
		"PKG_CONFIG_LIBDIR=" + filepath.Join(b.deps, "lib", "pkgconfig"),
	}
	return b, nil
}

func (b *builder) buildPackage(p pkg) error {
	directory := filepath.Join(b.work, "build", p.name)
	root := filepath.Join(b.work, "root", p.name)
	for _, path := range []string{directory, root} {
		err := os.RemoveAll(path)
		if err != nil {
			return err
		}
	}
	err := os.MkdirAll(filepath.Dir(directory), 0o755)
	if err != nil {
		return err
	}
	if p.source.name == "" {
		err = os.Mkdir(directory, 0o755)
	} else {
		var source string
		source, err = b.sourcePath(p.source)
		if err == nil {
			err = tool.Run(exec.Command("cp", "-c", "-R", source, directory))
		}
	}
	if err != nil {
		return err
	}
	err = os.MkdirAll(root, 0o755)
	if err != nil {
		return err
	}
	return p.build(b, directory, root)
}

func (b *builder) command(directory string, environment []string, name string, arguments ...string) error {
	command := exec.Command(name, arguments...)
	command.Dir = directory
	command.Env = append(slices.Clone(b.env), environment...)
	return tool.Run(command)
}

// swiftc builds a Swift library of the system in `directory`.
func (b *builder) swiftc(directory string, arguments ...string) error {
	return b.command(directory, nil, "xcrun", slices.Concat([]string{
		"--sdk", "macosx", "swiftc", "-parse-as-library", "-emit-library", "-target", "arm64-apple-macos" + deploymentTarget,
		"-O", "-whole-module-optimization", "-no-stdlib-rpath",
		// The coroutine frame allocator of Swift 6.2 is missing from the Swift runtimes of the supported hosts.
		"-Xfrontend", "-disable-emit-type-malloc-for-coro-frame",
		"-file-compilation-dir", ".", "-debug-prefix-map", directory + "=.",
	}, arguments)...)
}

func linkerArguments(arguments ...string) []string {
	var linker []string
	for _, argument := range arguments {
		linker = append(linker, "-Xlinker", argument)
	}
	return linker
}

func (b *builder) compilerEnvironment() []string {
	flags := strings.Join(b.cflags, " ")
	return []string{
		"CC=" + b.cc,
		"CXX=" + b.cc + "++",
		"CFLAGS=" + flags,
		"CXXFLAGS=" + flags,
		"CPPFLAGS=-I" + filepath.Join(b.deps, "include") + " -isystem " + b.headers,
		"LDFLAGS=" + b.ldflags(),
	}
}

func (b *builder) ldflags(flags ...string) string {
	return strings.Join(slices.Concat(b.cflags, []string{"-L" + filepath.Join(b.deps, "lib")}, flags), " ")
}

func (b *builder) configure(directory string, arguments ...string) error {
	return b.command(directory, b.compilerEnvironment(), "/bin/sh", append([]string{"./configure"}, arguments...)...)
}

func (b *builder) make(directory string, arguments ...string) error {
	return b.command(directory, b.compilerEnvironment(), "make", append([]string{"-j" + b.jobs}, arguments...)...)
}

func (b *builder) xcode(directory string, root string, project string, targets []string, settings ...string) error {
	configurations, err := filepath.Glob(filepath.Join(directory, "*", "*.xcconfig"))
	if err != nil {
		return err
	}
	toplevel, err := filepath.Glob(filepath.Join(directory, "*.xcconfig"))
	if err != nil {
		return err
	}
	for _, configuration := range append(configurations, toplevel...) {
		content, err := os.ReadFile(configuration)
		if err != nil {
			return err
		}
		content = []byte(strings.ReplaceAll(string(content), internalConfiguration, ""))
		err = os.WriteFile(configuration, content, 0o644)
		if err != nil {
			return err
		}
	}
	arguments := []string{
		"install", "-quiet",
		"-project", project + ".xcodeproj",
		"-configuration", "Release",
		"-xcconfig", filepath.Join(b.work, "base.xcconfig"),
		"-parallelizeTargets", "-jobs", b.jobs, "-IDEBuildingContinueBuildingAfterErrors=YES",
		"DSTROOT=" + root,
		"OBJROOT=" + filepath.Join(directory, ".obj"),
		"SYMROOT=" + filepath.Join(directory, ".sym"),
	}
	for _, target := range targets {
		arguments = append(arguments, "-target", target)
	}
	return b.command(directory, nil, "xcodebuild", append(arguments, settings...)...)
}

func (b *builder) script(directory string, root string, script string, environment ...string) error {
	return b.command(directory, append([]string{
		"DSTROOT=" + root, "SRCROOT=" + directory, "PROJECT_DIR=" + directory, "PLATFORM_NAME=macosx",
	}, environment...), "/bin/bash", "-e", script)
}

func (b *builder) exportDependencies(root string) error {
	for _, pattern := range []string{"usr/include/*", "usr/lib/*.a", "usr/lib/*.dylib"} {
		files, err := filepath.Glob(filepath.Join(root, pattern))
		if err != nil {
			return err
		}
		for _, file := range files {
			relative := strings.TrimPrefix(pattern[:strings.LastIndex(pattern, "/")], "usr/")
			destination := filepath.Join(b.deps, relative)
			err = os.MkdirAll(destination, 0o755)
			if err == nil {
				err = tool.Run(exec.Command("cp", "-R", file, destination))
			}
			if err != nil {
				return err
			}
		}
	}
	return nil
}

func hardlink(root string, source string, targets ...string) error {
	for _, target := range targets {
		path := filepath.Join(root, target)
		err := os.MkdirAll(filepath.Dir(path), 0o755)
		if err != nil {
			return err
		}
		os.Remove(path)
		err = os.Link(filepath.Join(root, source), path)
		if err != nil {
			return err
		}
	}
	return nil
}

func remove(root string, paths ...string) error {
	for _, path := range paths {
		err := os.RemoveAll(filepath.Join(root, path))
		if err != nil {
			return err
		}
	}
	return nil
}

func copyFiles(root string, files map[string]string) error {
	for source, target := range files {
		err := tool.CopyFile(source, filepath.Join(root, target), 0o644)
		if err != nil {
			return err
		}
	}
	return nil
}

func (b *builder) writeXcodeConfiguration() error {
	content := strings.Join([]string{
		"SDKROOT = macosx",
		"ARCHS = arm64",
		"ONLY_ACTIVE_ARCH = NO",
		"MACOSX_DEPLOYMENT_TARGET = " + deploymentTarget,
		"GCC_TREAT_WARNINGS_AS_ERRORS = NO",
		"CODE_SIGN_IDENTITY = -",
		"CODE_SIGN_ENTITLEMENTS =",
		"CODE_SIGN_INJECT_BASE_ENTITLEMENTS = NO",
		"DEBUG_INFORMATION_FORMAT = dwarf",
		"SUPPORTS_TEXT_BASED_API = NO",
		"INSTALL_OWNER = ",
		"INSTALL_GROUP = ",
		"SYSTEM_HEADER_SEARCH_PATHS = $(inherited) " + b.headers,
		"OTHER_CFLAGS = $(inherited) -Wno-error -ffile-prefix-map=" + b.work + "=.",
		"",
	}, "\n")
	return os.WriteFile(filepath.Join(b.work, "base.xcconfig"), []byte(content), 0o644)
}

func edit(file string, old string, new string) error {
	content, err := os.ReadFile(file)
	if err != nil {
		return err
	}
	if !strings.Contains(string(content), old) {
		return E.New("patch ", file, ": missing ", old)
	}
	return os.WriteFile(file, []byte(strings.ReplaceAll(string(content), old, new)), 0o644)
}
