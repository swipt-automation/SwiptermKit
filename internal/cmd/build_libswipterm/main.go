package main

import (
	"bytes"
	"crypto/sha256"
	"debug/buildinfo"
	"encoding/hex"
	"go/build"
	"log"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"runtime/debug"
	"slices"
	"strings"
	"sync"
	"sync/atomic"
	"text/template"

	_ "github.com/sagernet/gomobile"
	"github.com/sagernet/sing/common"
	E "github.com/sagernet/sing/common/exceptions"
	"github.com/swipt-automation/SwiptermKit/internal/artifact"
	"github.com/swipt-automation/SwiptermKit/internal/elf2macho"
	"github.com/swipt-automation/SwiptermKit/internal/tool"

	"golang.org/x/sync/errgroup"
)

const (
	gomobileModule = "github.com/sagernet/gomobile"
	iosVersion     = "15.0"
	macOSVersion   = "14.0"
	frameworkName  = "LibSwipterm"
	darwinName     = "LibSwiptermDarwin"
	buildPath      = "build"
	gomobilePath   = buildPath + "/gomobile/" + frameworkName + ".xcframework"
	slicesPath     = buildPath + "/frameworks"
)

type platform struct {
	sdk               string
	target            string
	cpu               string
	kernel            elf2macho.Platform
	slice             string
	bundlePlatform    string
	minimumVersionKey string
	minimumVersion    string
	versioned         bool
}

var platforms = []platform{
	{
		sdk:               "macosx",
		target:            "arm64-apple-macos" + macOSVersion,
		cpu:               "apple-m1",
		kernel:            elf2macho.PlatformMacOS,
		slice:             "macos-arm64",
		bundlePlatform:    "MacOSX",
		minimumVersionKey: "LSMinimumSystemVersion",
		minimumVersion:    macOSVersion,
		versioned:         true,
	},
	{
		sdk:               "iphoneos",
		target:            "arm64-apple-ios" + iosVersion,
		cpu:               "apple-a7",
		kernel:            elf2macho.PlatformIOS,
		slice:             "ios-arm64",
		bundlePlatform:    "iPhoneOS",
		minimumVersionKey: "MinimumOSVersion",
		minimumVersion:    iosVersion,
	},
	{
		sdk:               "iphonesimulator",
		target:            "arm64-apple-ios" + iosVersion + "-simulator",
		cpu:               "apple-m1",
		kernel:            elf2macho.PlatformIOSSimulator,
		slice:             "ios-arm64-simulator",
		bundlePlatform:    "iPhoneSimulator",
		minimumVersionKey: "MinimumOSVersion",
		minimumVersion:    iosVersion,
	},
}

var infoPlist = template.Must(template.New("Info.plist").Parse(`<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CFBundleDevelopmentRegion</key>
	<string>en</string>
	<key>CFBundleExecutable</key>
	<string>{{.Name}}</string>
	<key>CFBundleIdentifier</key>
	<string>io.swipt.{{.Name}}</string>
	<key>CFBundleInfoDictionaryVersion</key>
	<string>6.0</string>
	<key>CFBundleName</key>
	<string>{{.Name}}</string>
	<key>CFBundlePackageType</key>
	<string>FMWK</string>
	<key>CFBundleShortVersionString</key>
	<string>1.0</string>
	<key>CFBundleSupportedPlatforms</key>
	<array>
		<string>{{.Platform}}</string>
	</array>
	<key>CFBundleVersion</key>
	<string>1</string>
	<key>{{.MinimumVersionKey}}</key>
	<string>{{.MinimumVersion}}</string>
</dict>
</plist>
`))

type fileHasher struct {
	access  sync.Mutex
	digests map[string]string
}

func newFileHasher() *fileHasher {
	return &fileHasher{digests: make(map[string]string)}
}

func (h *fileHasher) sum(path string) (string, error) {
	h.access.Lock()
	cached, ok := h.digests[path]
	h.access.Unlock()
	if ok {
		return cached, nil
	}
	data, err := os.ReadFile(path)
	if err != nil {
		return "", err
	}
	sum := sha256.Sum256(data)
	encoded := hex.EncodeToString(sum[:])
	h.access.Lock()
	h.digests[path] = encoded
	h.access.Unlock()
	return encoded, nil
}

func main() {
	err := os.RemoveAll(slicesPath)
	if err != nil {
		log.Fatal(err)
	}
	var setupGroup errgroup.Group
	setupGroup.Go(prepareInputs)
	setupGroup.Go(installGomobile)
	err = setupGroup.Wait()
	if err != nil {
		log.Fatal(err)
	}
	var buildGroup errgroup.Group
	buildGroup.Go(func() error {
		err := buildLibraries()
		if err != nil {
			return err
		}
		err = bind()
		if err != nil {
			return err
		}
		return assemble()
	})
	buildGroup.Go(buildKernel)
	err = buildGroup.Wait()
	if err != nil {
		log.Fatal(err)
	}
}

func prepareInputs() error {
	var group errgroup.Group
	group.Go(func() error {
		return tool.Run(exec.Command("python3", "Tools/gen_a64/generate.py"))
	})
	for _, input := range []struct {
		artifact  artifact.Artifact
		name      string
		directory string
	}{
		{artifact.Guest, "initramfs.cpio.gz", buildPath},
		{artifact.Kernel, "vmlinux", buildPath},
		{artifact.Kernel, "host.h", buildPath + "/asm"},
		{artifact.Kernel, "modules.cpio", buildPath},
		{artifact.DarwinSystem, "darwin-system.tar.zst", buildPath},
		{artifact.DarwinSystem, "darwin-system.manifest", buildPath},
		{artifact.DarwinSystem, "darwin-system.digest", buildPath},
	} {
		group.Go(func() error {
			path := filepath.Join(input.directory, input.name)
			tagPath := path + ".tag"
			tag, err := input.artifact.Tag()
			if err != nil {
				return err
			}
			_, err = os.Stat(path)
			if err == nil {
				current, _ := os.ReadFile(tagPath)
				switch string(current) {
				case tag, tool.LocalTag:
					return nil
				case "":
					log.Println("warning: using", path, "of unknown origin; delete it to download", tag)
					return nil
				}
			}
			err = tool.Run(exec.Command("gh", "release", "download", tag, "--pattern", input.name, "--dir", input.directory, "--clobber"))
			if err != nil {
				return E.Cause(err, "download ", tag, " for ", path, " failed")
			}
			return os.WriteFile(tagPath, []byte(tag), 0o644)
		})
	}
	err := group.Wait()
	if err != nil {
		return err
	}
	const initramfsAsm = ".section __DATA,__const\n.globl _swipterm_initramfs\n.balign 8\n_swipterm_initramfs:\n.incbin \"build/initramfs.cpio.gz\"\n.globl _swipterm_initramfs_end\n_swipterm_initramfs_end:\n"
	err = writeIfChanged(filepath.Join(buildPath, "initramfs.S"), initramfsAsm)
	if err != nil {
		return err
	}
	digest, err := os.ReadFile(filepath.Join(buildPath, "darwin-system.digest"))
	if err != nil {
		return err
	}
	if len(strings.TrimSpace(string(digest))) != 64 {
		return E.New("malformed ", filepath.Join(buildPath, "darwin-system.digest"))
	}
	// The system image, its manifest (see internal/cmd/build_darwin_system) and the digest that names its installation.
	systemAsm := ".section __TEXT,__const\n" +
		".globl _swipterm_darwin_system_archive\n.balign 8\n_swipterm_darwin_system_archive:\n.incbin \"build/darwin-system.tar.zst\"\n" +
		".globl _swipterm_darwin_system_archive_end\n_swipterm_darwin_system_archive_end:\n" +
		".globl _swipterm_darwin_system_manifest\n.balign 8\n_swipterm_darwin_system_manifest:\n.incbin \"build/darwin-system.manifest\"\n" +
		".globl _swipterm_darwin_system_manifest_end\n_swipterm_darwin_system_manifest_end:\n" +
		".globl _swipterm_darwin_system_digest_string\n_swipterm_darwin_system_digest_string:\n.asciz \"" + strings.TrimSpace(string(digest)) + "\"\n"
	return writeIfChanged(filepath.Join(buildPath, "darwin-system.S"), systemAsm)
}

func writeIfChanged(path string, content string) error {
	existing, err := os.ReadFile(path)
	if err == nil && string(existing) == content {
		return nil
	}
	err = os.MkdirAll(filepath.Dir(path), 0o755)
	if err != nil {
		return err
	}
	return os.WriteFile(path, []byte(content), 0o644)
}

func installGomobile() error {
	info, loaded := debug.ReadBuildInfo()
	if !loaded {
		return E.New("missing build info")
	}
	module := common.Find(info.Deps, func(module *debug.Module) bool {
		return module.Path == gomobileModule
	})
	if module == nil {
		return E.New("missing ", gomobileModule, " in build info")
	}
	binDirectory := gomobileBinDirectory()
	var missingTools []string
	for _, tool := range []string{"gomobile", "gobind"} {
		info, err := buildinfo.ReadFile(filepath.Join(binDirectory, tool))
		if err != nil || info.Path != gomobileModule+"/cmd/"+tool || info.Main.Path != gomobileModule || info.Main.Version != module.Version {
			missingTools = append(missingTools, tool)
		}
	}
	if len(missingTools) == 0 {
		return nil
	}
	install := exec.Command("go", append([]string{"install", "-v"}, common.Map(missingTools, func(tool string) string {
		return gomobileModule + "/cmd/" + tool + "@" + module.Version
	})...)...)
	install.Env = append(os.Environ(), "GOBIN="+binDirectory)
	return tool.Run(install)
}

func gomobileBinDirectory() string {
	return filepath.Join(filepath.SplitList(build.Default.GOPATH)[0], "bin")
}

func buildLibraries() error {
	sources, err := glob("VMM/board/*.c", "VMM/cpu/*.c", "VMM/host/*.c", "VMM/mmu/*.c", "VMM/virtio/*.c", "VMM/cpu/cpu_fast_arm64.S")
	if err != nil {
		return err
	}
	// The flat core is the CPU of the Darwin interpreter, built a second time into the Darwin runtime with its symbols
	// hidden.
	flatSources := []string{
		"VMM/cpu/cpu_exec.c", "VMM/cpu/cpu_fp_simd.c", "VMM/cpu/cpu_ldst.c", "VMM/cpu/cpu_pool.c", "VMM/cpu/cpu_sysreg.c",
		"VMM/cpu/cpu_flat.c", "VMM/cpu/cpu_fast_arm64.S",
	}
	sources = slices.DeleteFunc(sources, func(source string) bool { return source == "VMM/cpu/cpu_flat.c" })
	darwinSources, err := glob("Darwin/*.c", "Darwin/*.m", "Darwin/*.cc", "Darwin/*.swift", "Darwin/darwin_arm64.S")
	if err != nil {
		return err
	}
	// Xcode tools that render through private host frameworks stay out of the runtime object, as members of their own
	// that only apps calling swipterm_darwin_link_xcode_tools load.
	xcodeToolSources := []string{"Darwin/darwin_actool.m"}
	darwinSources = slices.DeleteFunc(darwinSources, func(source string) bool { return slices.Contains(xcodeToolSources, source) })
	zstdSources, err := glob("VMM/deps/zstd/lib/common/*.c", "VMM/deps/zstd/lib/decompress/*.c")
	if err != nil {
		return err
	}
	xzSources, err := glob("VMM/deps/xz/src/common/*.c", "VMM/deps/xz/src/liblzma/*/*.c")
	if err != nil {
		return err
	}
	clang, err := tool.Output(exec.Command("xcrun", "--find", "clang"))
	if err != nil {
		return err
	}
	libtool, err := tool.Output(exec.Command("xcrun", "--find", "libtool"))
	if err != nil {
		return err
	}
	linker, err := tool.Output(exec.Command("xcrun", "--find", "ld"))
	if err != nil {
		return err
	}
	swiftc, err := tool.Output(exec.Command("xcrun", "--find", "swiftc"))
	if err != nil {
		return err
	}
	statistics := "-UCPU_STATS"
	if os.Getenv("SWIPTERM_CPU_STATS") == "1" {
		statistics = "-DCPU_STATS"
	}
	hasher := newFileHasher()
	initramfsSum, err := hasher.sum(filepath.Join(buildPath, "initramfs.cpio.gz"))
	if err != nil {
		return err
	}
	var systemSum strings.Builder
	for _, name := range []string{"darwin-system.S", "darwin-system.tar.zst", "darwin-system.manifest"} {
		sum, err := hasher.sum(filepath.Join(buildPath, name))
		if err != nil {
			return err
		}
		systemSum.WriteString(sum)
	}
	var group errgroup.Group
	group.SetLimit(runtime.NumCPU())
	objects := make([][]string, len(platforms))
	darwinObjects := make([][]string, len(platforms))
	xcodeToolObjects := make([][]string, len(platforms))
	rebuilt := make([]atomic.Bool, len(platforms))
	darwinRebuilt := make([]atomic.Bool, len(platforms))
	for index, platform := range platforms {
		sdkPath, err := tool.Output(exec.Command("xcrun", "--sdk", platform.sdk, "--show-sdk-path"))
		if err != nil {
			return err
		}
		sdkVersion, err := tool.Output(exec.Command("xcrun", "--sdk", platform.sdk, "--show-sdk-version"))
		if err != nil {
			return err
		}
		portableBase := []string{
			"-target", platform.target, "-mcpu=" + platform.cpu, "-O3", "-g", "-fno-common",
			"-Ibuild", "-IVMM/include/CSwiptermKit", "-IVMM/deps/zstd/lib", "-IVMM/deps/zstd/lib/common", "-IVMM/deps/xz/src/liblzma/api",
			"-DZSTD_LEGACY_SUPPORT=0", "-DXXH_NAMESPACE=swipterm_zstd_", statistics,
		}
		vmmPortable := append(slices.Clone(portableBase), "-std=gnu2x", "-Wall", "-Wextra", "-Werror")
		flatPortable := append(slices.Clone(vmmPortable), "-DCPU_FLAT=1", "-fvisibility=hidden")
		zstdPortable := append(slices.Clone(portableBase), "-std=gnu11", "-w")
		xzPortable := append(slices.Clone(portableBase), "-std=gnu11", "-w", "-fvisibility=hidden", "-DHAVE_CONFIG_H", "-DNDEBUG",
			"-IVMM/deps/xz", "-IVMM/deps/xz/src/common", "-IVMM/deps/xz/src/liblzma/common", "-IVMM/deps/xz/src/liblzma/check",
			"-IVMM/deps/xz/src/liblzma/lz", "-IVMM/deps/xz/src/liblzma/rangecoder", "-IVMM/deps/xz/src/liblzma/lzma",
			"-IVMM/deps/xz/src/liblzma/delta", "-IVMM/deps/xz/src/liblzma/simple",
		)
		for _, unit := range []struct {
			sources, portable []string
			directory         string
			objects           *[]string
			rebuilt           *atomic.Bool
		}{
			{sources, vmmPortable, "", &objects[index], &rebuilt[index]},
			{darwinSources, vmmPortable, "", &darwinObjects[index], &darwinRebuilt[index]},
			{xcodeToolSources, vmmPortable, "", &xcodeToolObjects[index], &darwinRebuilt[index]},
			{flatSources, flatPortable, "flat", &darwinObjects[index], &darwinRebuilt[index]},
			{zstdSources, zstdPortable, "", &objects[index], &rebuilt[index]},
			{xzSources, xzPortable, "", &objects[index], &rebuilt[index]},
		} {
			compileArgs := append(slices.Clone(unit.portable), "-isysroot", sdkPath)
			signature := sdkVersion + "\n" + strings.Join(unit.portable, " ")
			for _, source := range unit.sources {
				object := filepath.Join(buildPath, platform.sdk, unit.directory, source+".o")
				*unit.objects = append(*unit.objects, object)
				if objectUpToDate(object, signature, hasher) {
					continue
				}
				unit.rebuilt.Store(true)
				target := platform.target
				group.Go(func() error {
					err := os.MkdirAll(filepath.Dir(object), 0o755)
					if err != nil {
						return err
					}
					if filepath.Ext(source) == ".swift" {
						err = tool.Run(exec.Command(swiftc, "-target", target, "-sdk", sdkPath, "-swift-version", "5", "-parse-as-library", "-O", "-g",
							"-module-name", "SwiptermDarwinRuntime", "-c", source, "-o", object))
						if err != nil {
							return err
						}
						err = os.WriteFile(strings.TrimSuffix(object, ".o")+".d", []byte(object+": "+source+"\n"), 0o644)
						if err != nil {
							return err
						}
						return writeObjectStamp(object, signature, hasher)
					}
					arguments := slices.Clone(compileArgs)
					switch filepath.Ext(source) {
					case ".m":
						arguments = append(arguments, "-fobjc-arc")
					case ".cc":
						arguments[slices.Index(arguments, "-std=gnu2x")] = "-std=gnu++23"
					}
					err = tool.Run(exec.Command(clang, append(arguments, "-MMD", "-MP", "-c", source, "-o", object)...))
					if err != nil {
						return err
					}
					return writeObjectStamp(object, signature, hasher)
				})
			}
		}
		initramfsObj := filepath.Join(buildPath, platform.sdk, "initramfs.o")
		initramfsStamp := filepath.Join(buildPath, platform.sdk, "initramfs.sha256")
		initramfsKey := sdkVersion + ":" + platform.target + ":" + initramfsSum
		objects[index] = append(objects[index], initramfsObj)
		if _, err := os.Stat(initramfsObj); err != nil || readString(initramfsStamp) != initramfsKey {
			rebuilt[index].Store(true)
			target := platform.target
			group.Go(func() error {
				err := os.MkdirAll(filepath.Dir(initramfsObj), 0o755)
				if err != nil {
					return err
				}
				err = tool.Run(exec.Command(clang, "-target", target, "-isysroot", sdkPath, "-c", filepath.Join(buildPath, "initramfs.S"), "-o", initramfsObj))
				if err != nil {
					return err
				}
				return os.WriteFile(initramfsStamp, []byte(initramfsKey), 0o644)
			})
		}
		systemObject := filepath.Join(buildPath, platform.sdk, "darwin-system.o")
		systemStamp := filepath.Join(buildPath, platform.sdk, "darwin-system.sha256")
		systemKey := sdkVersion + ":" + platform.target + ":" + systemSum.String()
		if _, err := os.Stat(systemObject); err != nil || readString(systemStamp) != systemKey {
			darwinRebuilt[index].Store(true)
			target := platform.target
			group.Go(func() error {
				err := os.MkdirAll(filepath.Dir(systemObject), 0o755)
				if err != nil {
					return err
				}
				err = tool.Run(exec.Command(clang, "-target", target, "-isysroot", sdkPath, "-c", filepath.Join(buildPath, "darwin-system.S"), "-o", systemObject))
				if err != nil {
					return err
				}
				return os.WriteFile(systemStamp, []byte(systemKey), 0o644)
			})
		}
	}
	err = group.Wait()
	if err != nil {
		return err
	}
	var archiveGroup errgroup.Group
	for index, platform := range platforms {
		library := filepath.Join(buildPath, platform.sdk, "libvmm.a")
		if _, err := os.Stat(library); err != nil || rebuilt[index].Load() {
			archiveGroup.Go(func() error {
				os.Remove(library)
				return tool.Run(exec.Command(libtool, append([]string{"-static", "-no_warning_for_no_symbols", "-o", library}, objects[index]...)...))
			})
		}
		// One object, so that linking the framework loads all of the runtime, with the system image and the Xcode tools
		// next to it.
		darwinLibrary := filepath.Join(buildPath, platform.sdk, "libdarwin.a")
		if _, err := os.Stat(darwinLibrary); err != nil || darwinRebuilt[index].Load() {
			archiveGroup.Go(func() error {
				darwinObject := filepath.Join(buildPath, platform.sdk, "darwin.o")
				err := tool.Run(exec.Command(linker, append([]string{"-r", "-o", darwinObject}, darwinObjects[index]...)...))
				if err != nil {
					return err
				}
				os.Remove(darwinLibrary)
				return tool.Run(exec.Command(libtool, append([]string{"-static", "-o", darwinLibrary, darwinObject, filepath.Join(buildPath, platform.sdk, "darwin-system.o")}, xcodeToolObjects[index]...)...))
			})
		}
	}
	return archiveGroup.Wait()
}

func glob(patterns ...string) ([]string, error) {
	var matches []string
	for _, pattern := range patterns {
		patternMatches, err := filepath.Glob(pattern)
		if err != nil {
			return nil, err
		}
		matches = append(matches, patternMatches...)
	}
	return matches, nil
}

func readString(path string) string {
	data, err := os.ReadFile(path)
	if err != nil {
		return ""
	}
	return string(data)
}

func objectDigest(object string, signature string, hasher *fileHasher) (string, bool) {
	dependencies, err := os.ReadFile(strings.TrimSuffix(object, ".o") + ".d")
	if err != nil {
		return "", false
	}
	rule, _, _ := strings.Cut(strings.ReplaceAll(string(dependencies), "\\\n", " "), "\n")
	_, prerequisites, found := strings.Cut(rule, ":")
	if !found {
		return "", false
	}
	digest := sha256.New()
	digest.Write([]byte(signature))
	digest.Write([]byte{0})
	for path := range strings.FieldsSeq(prerequisites) {
		sum, err := hasher.sum(path)
		if err != nil {
			return "", false
		}
		digest.Write([]byte(path))
		digest.Write([]byte{'='})
		digest.Write([]byte(sum))
		digest.Write([]byte{'\n'})
	}
	return hex.EncodeToString(digest.Sum(nil)), true
}

func objectUpToDate(object string, signature string, hasher *fileHasher) bool {
	if _, err := os.Stat(object); err != nil {
		return false
	}
	saved := readString(strings.TrimSuffix(object, ".o") + ".sha256")
	if saved == "" {
		return false
	}
	current, ok := objectDigest(object, signature, hasher)
	return ok && current == saved
}

func writeObjectStamp(object string, signature string, hasher *fileHasher) error {
	current, ok := objectDigest(object, signature, hasher)
	if !ok {
		return E.New("missing dependency digest for ", object)
	}
	return os.WriteFile(strings.TrimSuffix(object, ".o")+".sha256", []byte(current), 0o644)
}

func bind() error {
	err := os.RemoveAll(gomobilePath)
	if err == nil {
		err = os.MkdirAll(filepath.Dir(gomobilePath), 0o755)
	}
	if err != nil {
		return err
	}
	binDirectory := gomobileBinDirectory()
	command := exec.Command(filepath.Join(binDirectory, "gomobile"),
		"bind",
		"-v",
		"-target", "ios/arm64,iossimulator/arm64,macos/arm64",
		"-iosversion", iosVersion,
		"-macosversion", macOSVersion,
		"-trimpath",
		"-buildvcs=false",
		"-ldflags", "-s -w -buildid= -checklinkname=0",
		"-o", gomobilePath,
		"./libswipterm",
	)
	command.Env = append(os.Environ(), "PATH="+binDirectory+string(os.PathListSeparator)+os.Getenv("PATH"))
	return tool.Run(command)
}

func assemble() error {
	frameworks := make([]string, len(platforms))
	var group errgroup.Group
	for index, platform := range platforms {
		group.Go(func() error {
			source := filepath.Join(gomobilePath, platform.slice, frameworkName+".framework", "Versions", "A")
			framework, err := createFramework(frameworkName, platform, []string{
				filepath.Join(source, frameworkName), filepath.Join(buildPath, platform.sdk, "libvmm.a"),
			}, func(contents string) error {
				for _, directory := range []string{"Headers", "Modules"} {
					err := os.CopyFS(filepath.Join(contents, directory), os.DirFS(filepath.Join(source, directory)))
					if err != nil {
						return err
					}
				}
				return nil
			})
			if err != nil {
				return err
			}
			frameworks[index] = framework
			return nil
		})
	}
	err := group.Wait()
	if err != nil {
		return err
	}
	err = createXCFramework(frameworkName, frameworks)
	if err != nil {
		return err
	}
	return assembleDarwin()
}

const darwinModuleMap = `framework module LibSwiptermDarwin {
    umbrella header "LibSwiptermDarwin.h"
    export *
}
`

func assembleDarwin() error {
	frameworks := make([]string, len(platforms))
	var group errgroup.Group
	for index, platform := range platforms {
		group.Go(func() error {
			framework, err := createFramework(darwinName, platform, []string{
				filepath.Join(buildPath, platform.sdk, "libdarwin.a"),
			}, func(contents string) error {
				err := tool.CopyFile("Darwin/include/"+darwinName+".h", filepath.Join(contents, "Headers", darwinName+".h"), 0o644)
				if err != nil {
					return err
				}
				err = os.MkdirAll(filepath.Join(contents, "Modules"), 0o755)
				if err != nil {
					return err
				}
				return os.WriteFile(filepath.Join(contents, "Modules", "module.modulemap"), []byte(darwinModuleMap), 0o644)
			})
			if err != nil {
				return err
			}
			frameworks[index] = framework
			return nil
		})
	}
	err := group.Wait()
	if err != nil {
		return err
	}
	return createXCFramework(darwinName, frameworks)
}

// createFramework links objects into a static framework for platform under slicesPath, and lets
// populate add Headers and Modules to its contents directory.
func createFramework(name string, platform platform, objects []string, populate func(contents string) error) (string, error) {
	libtool, err := tool.Output(exec.Command("xcrun", "--find", "libtool"))
	if err != nil {
		return "", err
	}
	framework, err := filepath.Abs(filepath.Join(slicesPath, platform.slice, name+".framework"))
	if err != nil {
		return "", err
	}
	contents := framework
	resources := framework
	if platform.versioned {
		contents = filepath.Join(framework, "Versions", "A")
		resources = filepath.Join(contents, "Resources")
	}
	err = os.MkdirAll(resources, 0o755)
	if err != nil {
		return "", err
	}
	err = tool.Run(exec.Command(libtool, append([]string{"-static", "-no_warning_for_no_symbols", "-o", filepath.Join(contents, name)}, objects...)...))
	if err != nil {
		return "", err
	}
	err = populate(contents)
	if err != nil {
		return "", err
	}
	var plist bytes.Buffer
	err = infoPlist.Execute(&plist, map[string]string{
		"Name":              name,
		"Platform":          platform.bundlePlatform,
		"MinimumVersionKey": platform.minimumVersionKey,
		"MinimumVersion":    platform.minimumVersion,
	})
	if err != nil {
		return "", err
	}
	err = os.WriteFile(filepath.Join(resources, "Info.plist"), plist.Bytes(), 0o644)
	if err != nil {
		return "", err
	}
	if platform.versioned {
		err = os.Symlink("A", filepath.Join(framework, "Versions", "Current"))
		if err != nil {
			return "", err
		}
		for _, entry := range []string{name, "Headers", "Modules", "Resources"} {
			err = os.Symlink(filepath.Join("Versions", "Current", entry), filepath.Join(framework, entry))
			if err != nil {
				return "", err
			}
		}
	}
	return framework, nil
}

// createXCFramework writes Frameworks/<name>.xcframework and its release archive in buildPath.
func createXCFramework(name string, frameworks []string) error {
	output := "Frameworks/" + name + ".xcframework"
	archive := filepath.Join(buildPath, name+".xcframework.zip")
	err := os.RemoveAll(output)
	if err != nil {
		return err
	}
	arguments := []string{"-create-xcframework"}
	for _, framework := range frameworks {
		arguments = append(arguments, "-framework", framework)
	}
	err = tool.Run(exec.Command("xcodebuild", append(arguments, "-output", output)...))
	if err != nil {
		return err
	}
	err = os.RemoveAll(archive)
	if err != nil {
		return err
	}
	return tool.Run(exec.Command("ditto", "-c", "-k", "--norsrc", "--noextattr", "--keepParent", output, archive))
}
