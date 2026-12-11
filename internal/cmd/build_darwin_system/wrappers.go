package main

import (
	"bytes"
	"embed"
	"io/fs"
	"maps"
	"os"
	"path"
	"path/filepath"
	"regexp"
	"slices"
	"strconv"
	"strings"

	E "github.com/sagernet/sing/common/exceptions"
)

// A wrapper is a library of the system at the install name of a host library, which guests load in its place. It
// implements what the container has of its own (process state, the file namespace, macOS interfaces the host library
// lacks) and re-exports the host library, named by "@host" and its install name, for everything else.
type wrapper struct {
	installName string
	// The directory of its sources under source/wrappers.
	source string
	// Compiler and linker arguments beyond those of every wrapper.
	cflags  []string
	ldflags []string
	// Wrappers of the same package that it re-exports ahead of the host library, as an umbrella framework re-exports
	// its subframeworks.
	reexports []string
	// Host libraries that it re-exports after the one it stands for, which have what that one has on some hosts.
	hosts []string
	// Objects built from upstream sources that it links in.
	objects []string
}

//go:embed source/wrappers
var wrapperSources embed.FS

// The private interface of the container's libSystem to the wrappers (source/wrappers/swipterm.h), which the runtime
// provides as a component of libSystem.
const wrapperPrivateInterface = `--- !tapi-tbd
tbd-version: 4
targets: [ arm64-macos ]
install-name: '/usr/lib/system/libsystem_swipterm.dylib'
exports:
  - targets: [ arm64-macos ]
    symbols: [ _swipterm_missing_symbol, _swipterm_objc_route, _swipterm_path_to_guest, _swipterm_path_to_host,
                _swipterm_process_object ]
...
`

var tbdInstallName = regexp.MustCompile(`(?m)^install-name:\s*'([^']*)'`)
var tbdVersion = regexp.MustCompile(`(?m)^(current|compatibility)-version:\s*([0-9.]+)`)

// wrapperPackage builds the wrappers in order and ships them, with the symbolic links of their frameworks.
func wrapperPackage(name string, wrappers ...wrapper) pkg {
	var ship []string
	for _, w := range wrappers {
		if framework := frameworkDirectory(w.installName); framework != "" {
			ship = append(ship, strings.TrimPrefix(framework, "/")+"/")
		} else {
			ship = append(ship, strings.TrimPrefix(w.installName, "/"))
		}
	}
	return pkg{
		name: name,
		build: func(b *builder, directory string, root string) error {
			for _, w := range wrappers {
				source := w.source
				if source == "" {
					source = path.Base(w.installName)
				}
				err := b.buildWrapper(filepath.Join(directory, source), root, w)
				if err != nil {
					return E.Cause(err, w.installName)
				}
			}
			return nil
		},
		ship: ship,
	}
}

// The .framework directory of a framework's install name, or "" for a library.
func frameworkDirectory(installName string) string {
	index := strings.Index(installName, ".framework/Versions/")
	if index < 0 {
		return ""
	}
	return installName[:index+len(".framework")]
}

func (b *builder) buildWrapper(directory string, root string, w wrapper) error {
	err := os.MkdirAll(directory, 0o755)
	if err == nil && w.source != "" {
		var sources fs.FS
		sources, err = fs.Sub(wrapperSources, "source/wrappers/"+w.source)
		if err == nil {
			err = os.CopyFS(directory, sources)
		}
	}
	if err != nil {
		return err
	}
	header, err := wrapperSources.ReadFile("source/wrappers/swipterm.h")
	if err != nil {
		return err
	}
	err = os.WriteFile(filepath.Join(directory, "swipterm.h"), header, 0o644)
	if err == nil {
		err = os.WriteFile(filepath.Join(directory, "libsystem_swipterm.tbd"), []byte(wrapperPrivateInterface), 0o644)
	}
	if err != nil {
		return err
	}
	host, versions, err := b.hostStub(directory, w.installName, "host.tbd")
	if err != nil {
		return err
	}
	var hosts []string
	for index, installName := range w.hosts {
		var stub string
		stub, _, err = b.hostStub(directory, installName, "host"+strconv.Itoa(index+1)+".tbd")
		if err != nil {
			return err
		}
		hosts = append(hosts, stub)
	}
	entries, err := os.ReadDir(directory)
	if err != nil {
		return err
	}
	objects := slices.Clone(w.objects)
	var swift []string
	for _, entry := range entries {
		source := filepath.Join(directory, entry.Name())
		var language []string
		switch filepath.Ext(entry.Name()) {
		case ".swift":
			swift = append(swift, source)
			continue
		case ".c":
			language = []string{"-std=c2x"}
		case ".cc":
			language = []string{"-std=c++20"}
		case ".m":
			language = []string{"-std=c2x", "-fobjc-arc"}
		default:
			continue
		}
		object := strings.TrimSuffix(source, filepath.Ext(source)) + ".o"
		err = b.command(directory, nil, b.cc, slices.Concat(b.cflags, language, []string{
			"-Wall", "-Wextra", "-Werror", "-fvisibility=hidden", "-I" + directory, "-c", source, "-o", object,
		}, w.cflags)...)
		if err != nil {
			return err
		}
		objects = append(objects, object)
	}
	output := filepath.Join(root, w.installName)
	err = os.MkdirAll(filepath.Dir(output), 0o755)
	if err != nil {
		return err
	}
	// Install names under /usr/lib and /System/Library would otherwise make the linker hold the library to the rules
	// of the dyld shared cache, which "@host" names break.
	link := []string{"-install_name", w.installName, "-not_for_dyld_shared_cache"}
	link = append(link, versions...)
	for _, reexport := range w.reexports {
		link = append(link, "-reexport_library", filepath.Join(root, reexport))
	}
	link = append(link, "-reexport_library", host)
	for _, stub := range hosts {
		link = append(link, "-reexport_library", stub)
	}
	link = append(link, filepath.Join(directory, "libsystem_swipterm.tbd"))
	if len(swift) > 0 {
		err = b.swiftc(directory, slices.Concat([]string{
			"-module-name", strings.TrimSuffix(strings.TrimPrefix(path.Base(w.installName), "lib"), ".dylib"),
			"-I", directory, "-o", output,
		}, linkerArguments(slices.Concat(link, w.ldflags)...), swift, objects)...)
	} else {
		var linker []string
		for _, argument := range link {
			linker = append(linker, "-Wl,"+argument)
		}
		driver := b.cc
		if slices.ContainsFunc(entries, func(entry os.DirEntry) bool { return filepath.Ext(entry.Name()) == ".cc" }) {
			driver += "++"
		}
		err = b.command(directory, nil, driver, slices.Concat(b.cflags, []string{"-dynamiclib", "-o", output},
			linker, w.ldflags, objects)...)
	}
	if err != nil {
		return err
	}
	err = checkWrapperExports(output, host)
	if err == nil {
		err = b.command(directory, nil, "codesign", "-f", "-s", "-", output)
	}
	if err != nil {
		return err
	}
	framework := frameworkDirectory(w.installName)
	if framework == "" {
		return nil
	}
	// Foo.framework/Foo -> Versions/Current/Foo and Versions/Current -> the version, as macOS lays frameworks out.
	version := strings.Split(strings.TrimPrefix(w.installName, framework+"/Versions/"), "/")[0]
	current := filepath.Join(root, framework, "Versions", "Current")
	err = os.Symlink(version, current)
	if err == nil {
		leaf := path.Base(w.installName)
		err = os.Symlink(filepath.Join("Versions", "Current", leaf), filepath.Join(root, framework, leaf))
	}
	return err
}

func sdkStub(sdk string, installName string) string {
	return filepath.Join(sdk, strings.TrimSuffix(installName, ".dylib")+".tbd")
}

// hostStub writes the SDK's stub of the host library at `installName` under its "@host" name, and returns it with
// the linker arguments for the versions guests link against.
func (b *builder) hostStub(directory string, installName string, name string) (string, []string, error) {
	source := sdkStub(b.sdk, installName)
	content, err := os.ReadFile(source)
	if err != nil {
		return "", nil, err
	}
	if !tbdInstallName.Match(content) {
		return "", nil, E.New("no install name in ", source)
	}
	content = tbdInstallName.ReplaceAll(content, []byte("install-name: '@host$1'"))
	stub := filepath.Join(directory, name)
	return stub, tbdVersions(content), os.WriteFile(stub, content, 0o644)
}

// tbdLibrary returns the document of a text stub that declares the library itself, before those of the libraries it
// re-exports.
func tbdLibrary(content []byte) []byte {
	documents := bytes.SplitAfterN(content, []byte("\n--- !tapi-tbd"), 2)
	return documents[0]
}

// tbdVersions returns the linker arguments for the versions of the library a text stub declares.
func tbdVersions(content []byte) []string {
	versions := []string{"-current_version", "1", "-compatibility_version", "1"}
	for _, match := range tbdVersion.FindAllSubmatch(tbdLibrary(content), -1) {
		if string(match[1]) == "current" {
			versions[1] = string(match[2])
		} else {
			versions[3] = string(match[2])
		}
	}
	return versions
}

var (
	tbdSection = regexp.MustCompile(`(?m)^([a-z-]+):`)
	tbdList    = regexp.MustCompile(`(?s)([a-z-]+):\s*\[([^\]]*)\]`)
)

// The platforms of text stub targets: guests are built for macOS, and host libraries are those of iOS.
const (
	platformGuest = "macos"
	platformHost  = "ios"
)

// tbdExports returns the symbols that a text stub declares for arm64 on `platform`, with those of the libraries it
// re-exports.
func tbdExports(content []byte, platform string) map[string]bool {
	return tbdSymbols(content, platform, "exports", "reexports")
}

// tbdSymbols returns the symbols that the sections named `keys` of a text stub declare for arm64 on `platform`.
func tbdSymbols(content []byte, platform string, keys ...string) map[string]bool {
	known := make(map[string]bool)
	sections := tbdSection.FindAllSubmatchIndex(content, -1)
	for index, section := range sections {
		if !slices.Contains(keys, string(content[section[2]:section[3]])) {
			continue
		}
		end := len(content)
		if index+1 < len(sections) {
			end = sections[index+1][0]
		}
		for _, item := range strings.Split(string(content[section[1]:end]), "\n  - ")[1:] {
			lists := tbdList.FindAllStringSubmatch(item, -1)
			if len(lists) == 0 || lists[0][1] != "targets" || !tbdTargets(lists[0][2], platform) {
				continue
			}
			for _, list := range lists[1:] {
				for _, token := range strings.Split(list[2], ",") {
					name := strings.Trim(strings.TrimSpace(token), "'")
					switch list[1] {
					case "symbols", "weak-symbols", "thread-local-symbols":
						known[name] = true
					case "objc-classes":
						known["_OBJC_CLASS_$_"+name] = true
						known["_OBJC_METACLASS_$_"+name] = true
					case "objc-eh-types":
						known["_OBJC_EHTYPE_$_"+name] = true
					case "objc-ivars":
						known["_OBJC_IVAR_$_"+name] = true
					}
				}
			}
		}
	}
	return known
}

// tbdReexportedLibraries returns the install names of the libraries that a text stub re-exports for arm64 on
// `platform`.
func tbdReexportedLibraries(content []byte, platform string) []string {
	var libraries []string
	sections := tbdSection.FindAllSubmatchIndex(content, -1)
	for index, section := range sections {
		if string(content[section[2]:section[3]]) != "reexported-libraries" {
			continue
		}
		end := len(content)
		if index+1 < len(sections) {
			end = sections[index+1][0]
		}
		for _, item := range strings.Split(string(content[section[1]:end]), "\n  - ")[1:] {
			lists := tbdList.FindAllStringSubmatch(item, -1)
			if len(lists) < 2 || lists[0][1] != "targets" || !tbdTargets(lists[0][2], platform) {
				continue
			}
			for _, token := range strings.Split(lists[1][2], ",") {
				libraries = append(libraries, strings.Trim(strings.TrimSpace(token), "'"))
			}
		}
	}
	return libraries
}

// macosExports returns the exports of the macOS library at `installName` as the SDK's text stubs declare them, with
// those of the libraries it re-exports, which guests import from it.
func (b *builder) macosExports(installName string) (map[string]bool, error) {
	content, err := os.ReadFile(sdkStub(b.sdk, installName))
	if err != nil {
		return nil, err
	}
	known := tbdExports(content, platformGuest)
	for _, library := range tbdReexportedLibraries(content, platformGuest) {
		exports, err := b.macosExports(library)
		if os.IsNotExist(err) {
			// A library whose stub is a document of this one.
			continue
		}
		if err != nil {
			return nil, err
		}
		maps.Copy(known, exports)
	}
	return known, nil
}

// tbdTargets reports whether a list of text stub targets ("arm64e-macos", "arm64e.x1-ios", "arm64-ios-simulator")
// has arm64 on `platform`. Every arm64 variant counts: some stubs of the macOS SDK list only arm64e-macos, and arm64
// guests link against them all the same.
func tbdTargets(targets string, platform string) bool {
	for _, target := range strings.Split(targets, ",") {
		architecture, targetPlatform, _ := strings.Cut(strings.Trim(strings.TrimSpace(target), "'"), "-")
		if strings.HasPrefix(architecture, "arm64") && targetPlatform == platform {
			return true
		}
	}
	return false
}

// exportList writes the exports of a macOS library, but for `absent`, as a list for the linker: what a library built
// from sources has beyond them stays its own, and what it lacks fails the link.
func exportList(known map[string]bool, absent []string, file string) error {
	var names []string
	for name := range known {
		if !strings.HasPrefix(name, "$ld$") && !slices.Contains(absent, name) {
			names = append(names, name)
		}
	}
	slices.Sort(names)
	return os.WriteFile(file, []byte(strings.Join(names, "\n")+"\n"), 0o644)
}

// checkExports makes sure a library built from sources exports what the macOS library it stands for does (`known`),
// which guests may import, but for `absent`: what no source release has; and nothing else.
func checkExports(library string, known map[string]bool, absent []string) error {
	exports, err := libraryExports(library)
	if err != nil {
		return err
	}
	var missing, unknown []string
	for name := range known {
		if !exports[name] && !strings.HasPrefix(name, "$ld$") && !slices.Contains(absent, name) {
			missing = append(missing, name)
		}
	}
	for name := range exports {
		if !known[name] {
			unknown = append(unknown, name)
		}
	}
	if len(missing) > 0 {
		slices.Sort(missing)
		return E.New("missing exports of the macOS library:\n", strings.Join(missing, "\n"))
	}
	if len(unknown) > 0 {
		slices.Sort(unknown)
		return E.New("exports beyond the macOS library:\n", strings.Join(unknown, "\n"))
	}
	return nil
}

// checkWrapperExports makes sure a wrapper exports nothing of its own that the library it stands for does not:
// everything it defines replaces an export of the host library, under the same name.
func checkWrapperExports(library string, stub string) error {
	content, err := os.ReadFile(stub)
	if err != nil {
		return err
	}
	known := tbdExports(content, platformGuest)
	exports, err := libraryExports(library)
	if err != nil {
		return err
	}
	var unknown []string
	for name := range exports {
		if !known[name] {
			unknown = append(unknown, name)
		}
	}
	if len(unknown) > 0 {
		slices.Sort(unknown)
		return E.New("exports beyond the host library: ", strings.Join(unknown, " "))
	}
	return nil
}
