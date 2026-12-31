package main

import (
	"bytes"
	"crypto/sha256"
	"encoding/hex"
	"flag"
	"fmt"
	"log"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"slices"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"text/template"
	"time"

	"github.com/sagernet/sing/common"
	E "github.com/sagernet/sing/common/exceptions"
	"github.com/swipt-automation/SwiptermKit/internal/artifact"
	"github.com/swipt-automation/SwiptermKit/internal/github"
	"github.com/swipt-automation/SwiptermKit/internal/submodule"
	"github.com/swipt-automation/SwiptermKit/internal/tool"

	"golang.org/x/sync/errgroup"
)

const (
	frameworkName = "CLibSwipterm"
	darwinName    = "LibSwiptermDarwin"
	workerName    = "LibSwiptermDarwinWorker"
	buildPath     = "build"
	slicesPath    = buildPath + "/frameworks"

	iosVersion   = "15.0"
	macOSVersion = "14.0"
)

type platform struct {
	sdk               string
	ffiTarget         string
	target            string
	cpu               string
	slice             string
	bundlePlatform    string
	minimumVersionKey string
	minimumVersion    string
	versioned         bool
}

var platforms = []platform{
	{
		sdk:               "macosx",
		ffiTarget:         "macos/arm64",
		target:            "arm64-apple-macos" + macOSVersion,
		cpu:               "apple-m1",
		slice:             "macos-arm64",
		bundlePlatform:    "MacOSX",
		minimumVersionKey: "LSMinimumSystemVersion",
		minimumVersion:    macOSVersion,
		versioned:         true,
	},
	{
		sdk:               "iphoneos",
		ffiTarget:         "ios/arm64",
		target:            "arm64-apple-ios" + iosVersion,
		cpu:               "apple-a7",
		slice:             "ios-arm64",
		bundlePlatform:    "iPhoneOS",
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
	archive := flag.Bool("archive", false, "write the release archives of the frameworks")
	sdk := flag.String("sdk", "", "build only for the platform of this SDK")
	flag.Parse()
	if *archive && *sdk != "" {
		log.Fatal("-archive requires all SDKs")
	}
	partial := *sdk != ""
	if partial {
		platforms = common.Filter(platforms, func(platform platform) bool { return platform.sdk == *sdk })
		if len(platforms) == 0 {
			log.Fatal("unknown SDK ", *sdk)
		}
	}
	var buildGroup errgroup.Group
	buildGroup.Go(func() error {
		err := prepareInputs()
		if err != nil {
			return err
		}
		err = buildLibraries()
		if err != nil {
			return err
		}
		return buildBindings(partial)
	})
	buildGroup.Go(func() error {
		err := nativeKernel.fetch()
		if err != nil {
			return err
		}
		return buildKernel(partial)
	})
	buildGroup.Go(func() error { return assembleDarwin(partial) })
	err := buildGroup.Wait()
	if err != nil {
		log.Fatal(err)
	}
	if !*archive {
		return
	}
	var archiveGroup errgroup.Group
	for _, name := range []string{frameworkName, kernelFrameworkName, darwinName, workerName} {
		archiveGroup.Go(func() error { return archiveXCFramework(name) })
	}
	err = archiveGroup.Wait()
	if err != nil {
		log.Fatal(err)
	}
}

func buildBindings(partial bool) error {
	if !partial {
		return tool.Run(exec.Command("go", "tool", "sing-ffi", "build", "libswipterm/ffi.json"))
	}
	target := platforms[0]
	output := filepath.Join("Frameworks", frameworkName+".xcframework")
	manifestPath := filepath.Join("Frameworks", "Package.swift")
	_, statErr := os.Stat(filepath.Join(output, "Info.plist"))
	if statErr != nil {
		return tool.Run(exec.Command("go", "tool", "sing-ffi", "build", "libswipterm/ffi.json", "--target", target.ffiTarget))
	}
	err := os.MkdirAll(buildPath, 0o755)
	if err != nil {
		return err
	}
	backupDir, err := os.MkdirTemp(buildPath, ".preserve-"+frameworkName+"-")
	if err != nil {
		return err
	}
	defer os.RemoveAll(backupDir)
	preserved := filepath.Join(backupDir, frameworkName+".xcframework")
	savedManifest, manifestErr := os.ReadFile(manifestPath)
	err = os.Rename(output, preserved)
	if err != nil {
		return err
	}
	restore := true
	defer func() {
		if !restore {
			return
		}
		_ = os.RemoveAll(output)
		_ = os.Rename(preserved, output)
		if manifestErr == nil {
			_ = os.WriteFile(manifestPath, savedManifest, 0o644)
		}
	}()
	err = tool.Run(exec.Command("go", "tool", "sing-ffi", "build", "libswipterm/ffi.json", "--target", target.ffiTarget))
	if err != nil {
		return err
	}
	newSlice := filepath.Join(output, target.slice)
	preservedSlice := filepath.Join(preserved, target.slice)
	if _, err := os.Stat(preservedSlice); err == nil {
		err = os.RemoveAll(preservedSlice)
		if err != nil {
			return err
		}
		err = os.Rename(newSlice, preservedSlice)
		if err != nil {
			return err
		}
		err = os.RemoveAll(output)
		if err != nil {
			return err
		}
		err = os.Rename(preserved, output)
		if err != nil {
			return err
		}
		if manifestErr == nil {
			err = os.WriteFile(manifestPath, savedManifest, 0o644)
			if err != nil {
				return err
			}
		}
		restore = false
		return nil
	}
	entries, err := os.ReadDir(preserved)
	if err != nil {
		return err
	}
	arguments := []string{"-create-xcframework"}
	for _, entry := range entries {
		if !entry.IsDir() {
			continue
		}
		sliceDir := filepath.Join(preserved, entry.Name())
		arguments = append(arguments,
			"-library", filepath.Join(sliceDir, "lib"+frameworkName+".a"),
			"-headers", filepath.Join(sliceDir, "Headers"),
		)
	}
	arguments = append(arguments,
		"-library", filepath.Join(newSlice, "lib"+frameworkName+".a"),
		"-headers", filepath.Join(newSlice, "Headers"),
	)
	merged := filepath.Join(backupDir, "merged.xcframework")
	err = tool.Run(exec.Command("xcodebuild", append(arguments, "-output", merged)...))
	if err != nil {
		return err
	}
	err = os.RemoveAll(output)
	if err != nil {
		return err
	}
	err = os.Rename(merged, output)
	if err != nil {
		return err
	}
	if manifestErr == nil {
		err = os.WriteFile(manifestPath, savedManifest, 0o644)
		if err != nil {
			return err
		}
	}
	restore = false
	return nil
}

func fetchGuest() error {
	const name = "initramfs.cpio.gz"
	path := filepath.Join(buildPath, name)
	if _, err := os.Stat(path); err == nil {
		return nil
	}
	tag, err := artifact.Guest.Tag()
	if err != nil {
		return err
	}
	repository, err := github.OpenOrigin()
	if err != nil {
		return err
	}
	return download(repository, tag, name)
}

func prepareInputs() error {
	var group errgroup.Group
	group.Go(func() error {
		return tool.Run(exec.Command("python3", "Tools/gen_a64/generate.py"))
	})
	group.Go(fetchGuest)
	err := group.Wait()
	if err != nil {
		return err
	}
	const initramfsAsm = ".section __DATA,__const\n.globl _swipterm_initramfs\n.balign 8\n_swipterm_initramfs:\n.incbin \"build/initramfs.cpio.gz\"\n.globl _swipterm_initramfs_end\n_swipterm_initramfs_end:\n"
	asmPath := filepath.Join(buildPath, "initramfs.S")
	existing, err := os.ReadFile(asmPath)
	if err == nil && string(existing) == initramfsAsm {
		return nil
	}
	err = os.MkdirAll(buildPath, 0o755)
	if err != nil {
		return err
	}
	return os.WriteFile(asmPath, []byte(initramfsAsm), 0o644)
}

// The decoders of the vendored libraries.
var (
	zstdSources = slices.Concat(
		sourceFiles("VMM/deps/zstd/lib/common", "debug entropy_common error_private fse_decompress xxhash zstd_common"),
		sourceFiles("VMM/deps/zstd/lib/decompress", "huf_decompress zstd_ddict zstd_decompress zstd_decompress_block"),
	)
	xzSources = slices.Concat(
		sourceFiles("VMM/deps/xz/src/common", "tuklib_cpucores"),
		sourceFiles("VMM/deps/xz/src/liblzma/check", "check crc32_fast crc64_fast sha256"),
		sourceFiles("VMM/deps/xz/src/liblzma/common", "alone_decoder auto_decoder block_decoder block_header_decoder block_util common filter_common filter_decoder filter_flags_decoder hardware_cputhreads index index_decoder index_hash outqueue stream_decoder stream_decoder_mt stream_flags_common stream_flags_decoder vli_decoder vli_size"),
		sourceFiles("VMM/deps/xz/src/liblzma/delta", "delta_common delta_decoder"),
		sourceFiles("VMM/deps/xz/src/liblzma/lz", "lz_decoder"),
		sourceFiles("VMM/deps/xz/src/liblzma/lzma", "lzma2_decoder lzma_decoder"),
		sourceFiles("VMM/deps/xz/src/liblzma/simple", "arm arm64 armthumb ia64 powerpc riscv simple_coder simple_decoder sparc x86"),
	)
)

func sourceFiles(directory string, names string) []string {
	return common.Map(strings.Fields(names), func(name string) string { return directory + "/" + name + ".c" })
}

func clangCacheFlags() ([]string, error) {
	repository, err := os.Getwd()
	if err != nil {
		return nil, err
	}
	return []string{"-fdepscan=inline", "-fdepscan-prefix-map=" + repository + "=/^src"}, nil
}

func buildLibraries() error {
	sources, err := glob("VMM/board/*.c", "VMM/cpu/*.c", "VMM/host/*.c", "VMM/mmu/*.c", "VMM/virtio/*.c", "VMM/cpu/cpu_fast_arm64.S")
	if err != nil {
		return err
	}
	err = submodule.Checkout("VMM/deps/zstd", "VMM/deps/xz")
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
	cacheFlags, err := clangCacheFlags()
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
	var group errgroup.Group
	group.SetLimit(runtime.NumCPU())
	objects := make([][]string, len(platforms))
	rebuilt := make([]atomic.Bool, len(platforms))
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
			"-include", "VMM/deps/config/zstd/namespace.h",
			"-DZSTD_LEGACY_SUPPORT=0", "-DXXH_NAMESPACE=swipterm_zstd_", statistics,
		}
		vmmPortable := append(slices.Clone(portableBase), "-std=gnu2x", "-Wall", "-Wextra", "-Werror")
		zstdPortable := append(slices.Clone(portableBase), "-std=gnu11", "-w")
		xzPortable := append(slices.Clone(portableBase), "-std=gnu11", "-w", "-fvisibility=hidden", "-DHAVE_CONFIG_H", "-DNDEBUG",
			"-IVMM/deps/config/xz", "-IVMM/deps/xz/src/common", "-IVMM/deps/xz/src/liblzma/common", "-IVMM/deps/xz/src/liblzma/check",
			"-IVMM/deps/xz/src/liblzma/lz", "-IVMM/deps/xz/src/liblzma/rangecoder", "-IVMM/deps/xz/src/liblzma/lzma",
			"-IVMM/deps/xz/src/liblzma/delta", "-IVMM/deps/xz/src/liblzma/simple",
		)
		for _, unit := range []struct{ sources, portable []string }{
			{sources, vmmPortable},
			{zstdSources, zstdPortable},
			{xzSources, xzPortable},
		} {
			compileArgs := slices.Concat(unit.portable, cacheFlags, []string{"-isysroot", sdkPath})
			signature := sdkVersion + "\n" + strings.Join(unit.portable, " ")
			for _, source := range unit.sources {
				object := filepath.Join(buildPath, platform.sdk, source+".o")
				objects[index] = append(objects[index], object)
				if objectUpToDate(object, signature, hasher) {
					continue
				}
				rebuilt[index].Store(true)
				group.Go(func() error {
					err := os.MkdirAll(filepath.Dir(object), 0o755)
					if err != nil {
						return err
					}
					err = tool.Run(exec.Command(clang, append(slices.Clone(compileArgs), "-MMD", "-MP", "-c", source, "-o", object)...))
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
	}
	err = group.Wait()
	if err != nil {
		return err
	}
	var archiveGroup errgroup.Group
	for index, platform := range platforms {
		library := filepath.Join(buildPath, platform.sdk, "libvmm.a")
		if _, err := os.Stat(library); err == nil && !rebuilt[index].Load() {
			continue
		}
		archiveGroup.Go(func() error {
			os.Remove(library)
			return tool.Run(exec.Command(libtool, append([]string{"-static", "-no_warning_for_no_symbols", "-o", library}, objects[index]...)...))
		})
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

func assembleDarwin(partial bool) error {
	var group errgroup.Group
	jobs := strconv.Itoa((runtime.NumCPU() + len(platforms) - 1) / len(platforms))
	for _, platform := range platforms {
		group.Go(func() error {
			return tool.Run(exec.Command("make", "-s", "-C", "Darwin", "SDK="+platform.sdk, "-j"+jobs, "all", "workers"))
		})
	}
	err := group.Wait()
	if err != nil {
		return err
	}
	group.Go(func() error {
		return assembleDarwinFramework(partial, darwinName, []string{"libdarwin.a", "libdarwin-host.a"}, "swipterm-darwin-runner",
			"LibSwiptermDarwin.h", "LibSwiptermDarwinExtension.h", "darwin_signer.h")
	})
	group.Go(func() error {
		return assembleDarwinFramework(partial, workerName, []string{"libdarwin-worker.a"}, "libdarwin_runner.dylib", "darwin_worker.h")
	})
	err = group.Wait()
	if err != nil {
		return err
	}
	products, err := glob(buildPath+"/*/libdarwin*", buildPath+"/*/swipterm-darwin-runner")
	if err != nil {
		return err
	}
	for _, product := range products {
		info, err := os.Stat(product)
		if err != nil {
			return err
		}
		// GNU Make 3.81 takes a source for unchanged when it was saved within the second in which its object was built.
		time.Sleep(time.Until(info.ModTime().Truncate(time.Second).Add(time.Second)))
	}
	return nil
}

func assembleDarwinFramework(partial bool, name string, libraries []string, resource string, headers ...string) error {
	headerPaths := common.Map(headers, func(header string) string { return "Darwin/include/" + header })
	return updateXCFramework(name, partial, func(platform platform) ([]string, string) {
		inputs := slices.Clone(headerPaths)
		directory := filepath.Join(buildPath, platform.sdk)
		for _, library := range libraries {
			inputs = append(inputs, filepath.Join(directory, library))
		}
		return append(inputs, filepath.Join(directory, resource)), ""
	}, func(platform platform) (string, error) {
		directory := filepath.Join(buildPath, platform.sdk)
		objects := common.Map(libraries, func(library string) string { return filepath.Join(directory, library) })
		return createFramework(name, platform, objects, func(contents, resources string) error {
			err := writeDarwinModule(name, contents, headers...)
			if err != nil {
				return err
			}
			return tool.CopyFile(filepath.Join(directory, resource), filepath.Join(resources, resource), 0o755)
		})
	})
}

func writeDarwinModule(name string, contents string, headers ...string) error {
	var moduleMap strings.Builder
	moduleMap.WriteString("framework module " + name + " {\n")
	for _, header := range headers {
		err := tool.CopyFile("Darwin/include/"+header, filepath.Join(contents, "Headers", header), 0o644)
		if err != nil {
			return err
		}
		moduleMap.WriteString("    header \"" + header + "\"\n")
	}
	err := os.MkdirAll(filepath.Join(contents, "Modules"), 0o755)
	if err != nil {
		return err
	}
	moduleMap.WriteString("    export *\n}\n")
	return os.WriteFile(filepath.Join(contents, "Modules", "module.modulemap"), []byte(moduleMap.String()), 0o644)
}

func createFramework(name string, platform platform, objects []string, populate func(contents, resources string) error) (string, error) {
	libtool, err := tool.Output(exec.Command("xcrun", "--find", "libtool"))
	if err != nil {
		return "", err
	}
	framework, err := filepath.Abs(filepath.Join(slicesPath, platform.slice, name+".framework"))
	if err != nil {
		return "", err
	}
	err = os.RemoveAll(framework)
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
	err = populate(contents, resources)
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

// updateXCFramework writes Frameworks/<name>.xcframework unless the requested slices were made from the same inputs.
func updateXCFramework(
	name string,
	partial bool,
	platformInputs func(platform platform) ([]string, string),
	create func(platform platform) (string, error),
) error {
	output := "Frameworks/" + name + ".xcframework"
	hasher := newFileHasher()
	digests := make([]string, len(platforms))
	stamps := make([]string, len(platforms))
	needsRebuild := make([]bool, len(platforms))
	anyRebuild := false
	for index, platform := range platforms {
		inputs, signature := platformInputs(platform)
		digest := sha256.New()
		fmt.Fprintf(digest, "%+v\n%s\n%s\n", platform, signature, infoPlist.Root)
		for _, input := range inputs {
			sum, err := hasher.sum(input)
			if err != nil {
				return err
			}
			fmt.Fprintf(digest, "%s=%s\n", input, sum)
		}
		digests[index] = hex.EncodeToString(digest.Sum(nil))
		stamps[index] = filepath.Join(buildPath, platform.sdk, name+".sha256")
		slicePath := filepath.Join(output, platform.slice, name+".framework")
		if _, err := os.Stat(slicePath); err != nil || readString(stamps[index]) != digests[index] {
			needsRebuild[index] = true
			anyRebuild = true
		}
	}
	canReplace := hasAllSlices(output, platforms) && (partial || hasExactSlices(output, platforms))
	if !anyRebuild && canReplace {
		return nil
	}
	if !canReplace {
		for index := range needsRebuild {
			needsRebuild[index] = true
		}
	}
	for index := range platforms {
		if needsRebuild[index] {
			err := os.RemoveAll(stamps[index])
			if err != nil {
				return err
			}
		}
	}
	frameworks := make([]string, len(platforms))
	var group errgroup.Group
	for index, platform := range platforms {
		if !needsRebuild[index] {
			continue
		}
		group.Go(func() (err error) {
			frameworks[index], err = create(platform)
			return
		})
	}
	err := group.Wait()
	if err != nil {
		return err
	}
	if canReplace {
		err = replaceSlices(output, platforms, frameworks)
	} else if partial {
		err = mergeXCFramework(output, name, platforms, frameworks)
	} else {
		err = createXCFramework(output, frameworks)
	}
	if err != nil {
		return err
	}
	for index := range platforms {
		if !needsRebuild[index] {
			continue
		}
		err = os.MkdirAll(filepath.Dir(stamps[index]), 0o755)
		if err != nil {
			return err
		}
		err = os.WriteFile(stamps[index], []byte(digests[index]), 0o644)
		if err != nil {
			return err
		}
	}
	return nil
}

func hasAllSlices(output string, wanted []platform) bool {
	if _, err := os.Stat(filepath.Join(output, "Info.plist")); err != nil {
		return false
	}
	entries, err := os.ReadDir(output)
	if err != nil {
		return false
	}
	return common.All(wanted, func(platform platform) bool {
		return slices.ContainsFunc(entries, func(entry os.DirEntry) bool { return entry.IsDir() && entry.Name() == platform.slice })
	})
}

func hasExactSlices(output string, wanted []platform) bool {
	entries, err := os.ReadDir(output)
	return err == nil && len(entries) == 1+len(wanted) && hasAllSlices(output, wanted)
}

func replaceSlices(output string, targetPlatforms []platform, frameworks []string) error {
	for index, framework := range frameworks {
		if framework == "" {
			continue
		}
		destination := filepath.Join(output, targetPlatforms[index].slice, filepath.Base(framework))
		err := os.RemoveAll(destination)
		if err != nil {
			return err
		}
		err = tool.Run(exec.Command("cp", "-Rc", framework, destination))
		if err != nil {
			return err
		}
	}
	return nil
}

func mergeXCFramework(output string, name string, updated []platform, frameworks []string) error {
	var combined []string
	entries, readErr := os.ReadDir(output)
	var preserveDir string
	if readErr == nil {
		var err error
		preserveDir, err = os.MkdirTemp(buildPath, ".preserve-"+name+"-")
		if err != nil {
			return err
		}
		defer os.RemoveAll(preserveDir)
		for _, entry := range entries {
			if !entry.IsDir() {
				continue
			}
			if slices.ContainsFunc(updated, func(platform platform) bool { return platform.slice == entry.Name() }) {
				continue
			}
			existing := filepath.Join(output, entry.Name(), name+".framework")
			if _, err := os.Stat(existing); err != nil {
				continue
			}
			copied := filepath.Join(preserveDir, entry.Name(), name+".framework")
			err = os.MkdirAll(filepath.Dir(copied), 0o755)
			if err != nil {
				return err
			}
			err = tool.Run(exec.Command("cp", "-Rc", existing, copied))
			if err != nil {
				return err
			}
			combined = append(combined, copied)
		}
	}
	for _, framework := range frameworks {
		if framework != "" {
			combined = append(combined, framework)
		}
	}
	return createXCFramework(output, combined)
}

func createXCFramework(output string, frameworks []string) error {
	err := os.RemoveAll(output)
	if err != nil {
		return err
	}
	arguments := []string{"-create-xcframework"}
	for _, framework := range frameworks {
		arguments = append(arguments, "-framework", framework)
	}
	return tool.Run(exec.Command("xcodebuild", append(arguments, "-output", output)...))
}

func archiveXCFramework(name string) error {
	archive := filepath.Join(buildPath, name+".xcframework.zip")
	err := os.RemoveAll(archive)
	if err != nil {
		return err
	}
	return tool.Run(exec.Command("ditto", "-c", "-k", "--norsrc", "--noextattr", "--keepParent", "Frameworks/"+name+".xcframework", archive))
}
