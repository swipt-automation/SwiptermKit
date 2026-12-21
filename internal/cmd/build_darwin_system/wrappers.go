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
// implements what the container has of its own (the file namespace, macOS interfaces the host library
// lacks) and re-exports the host library, named by "@host" and its install name, for everything else.
type wrapper struct {
	installName string
	// The directory of its sources under source/wrappers.
	source string
	// A framework supplied entirely by the guest has no corresponding host image.
	standalone bool
	from       string
	// Compiler and linker arguments beyond those of every wrapper.
	cflags    []string
	ldflags   []string
	links     []string
	reexports []string
	// Host libraries that it re-exports after the one it stands for, which have what that one has on some hosts.
	hosts []string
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
    symbols: [ _swipterm_crash_reporting, _swipterm_distributed_listen, _swipterm_distributed_post, _swipterm_launch_job, _swipterm_missing_symbol, _swipterm_objc_route, _swipterm_path_to_guest, _swipterm_path_to_host, _swipterm_storage_request, _swipterm_xpc_register_listener ]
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
		name:     name,
		wrappers: true,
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

func coreServicesPackage() pkg {
	const base = "/System/Library/Frameworks/CoreServices.framework/Versions/A/"
	const library = base + "CoreServices"
	var children []wrapper
	parent := wrapper{
		installName: library,
		source:      "CoreServices",
		standalone:  true,
		ldflags:     []string{"-Wl,-reexport_framework,CoreFoundation", "-Wl,-reexported_symbols_list,math.exp"},
		hosts:       []string{"/System/Library/Frameworks/CFNetwork.framework/Versions/A/CFNetwork"},
	}
	for _, name := range []string{"FSEvents", "CarbonCore", "Metadata", "OSServices", "AE", "LaunchServices"} {
		child := wrapper{
			installName: base + "Frameworks/" + name + ".framework/Versions/A/" + name,
			from:        library,
			source:      name,
			ldflags:     []string{"-framework", "CoreFoundation", "-framework", "Foundation", "-lobjc"},
		}
		if name == "LaunchServices" {
			child.ldflags = append(child.ldflags, "-framework", "Security")
			child.links = []string{base + "Frameworks/CarbonCore.framework/Versions/A/CarbonCore"}
		}
		if name == "OSServices" {
			child.source = ""
		}
		children = append(children, child)
		parent.reexports = append(parent.reexports, child.installName)
	}
	return wrapperPackage("CoreServices", append(children, parent)...)
}

// The .framework directory of a framework's install name, or "" for a library.
func frameworkDirectory(installName string) string {
	index := strings.LastIndex(installName, ".framework/Versions/")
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
	headers, err := fs.Glob(wrapperSources, "source/wrappers/*.h")
	if err != nil {
		return err
	}
	for _, header := range headers {
		content, err := wrapperSources.ReadFile(header)
		if err != nil {
			return err
		}
		err = os.WriteFile(filepath.Join(directory, path.Base(header)), content, 0o644)
		if err != nil {
			return err
		}
	}
	err = os.WriteFile(filepath.Join(directory, "libsystem_swipterm.tbd"), []byte(wrapperPrivateInterface), 0o644)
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
	var objects, swiftSources []string
	if w.source == "Foundation" {
		w.cflags = append(slices.Clone(w.cflags), "-isystem", filepath.Join(b.sdk, "usr/include/libxml2"))
	}
	for _, entry := range entries {
		source := filepath.Join(directory, entry.Name())
		var language []string
		switch filepath.Ext(entry.Name()) {
		case ".swift":
			swiftSources = append(swiftSources, source)
			continue
		case ".c":
			language = []string{"-std=c2x"}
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
	if len(swiftSources) > 0 {
		// Import the SDK module under its real name, but emit its ABI for the guest.
		// Use the wrapper's explicit host reexports instead of autolinking the SDK.
		object := filepath.Join(directory, "Guest"+w.source+".o")
		err = b.swiftc(directory, append([]string{
			"-emit-object", "-module-name", "Guest" + w.source, "-module-abi-name", w.source,
			"-Xfrontend", "-disable-all-autolinking", "-Xfrontend", "-disable-force-load-symbols", "-o", object,
		}, swiftSources...)...)
		if err != nil {
			return err
		}
		objects = append(objects, object)
		w.ldflags = append(slices.Clone(w.ldflags), "-lswiftCore")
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
	for _, library := range w.links {
		link = append(link, filepath.Join(root, library))
	}
	for _, reexport := range w.reexports {
		link = append(link, "-reexport_library", filepath.Join(root, reexport))
	}
	if w.from != "" {
		exports, err := macOSExports(w.installName)
		if err != nil {
			return err
		}
		link, err = reexportSymbols(directory, link, "@host"+w.from, slices.Sorted(maps.Keys(exports)))
		if err != nil {
			return err
		}
	} else if !w.standalone {
		link = append(link, "-reexport_library", host)
	}
	for _, stub := range hosts {
		link = append(link, "-reexport_library", stub)
	}
	link = append(link, filepath.Join(directory, "libsystem_swipterm.tbd"))
	var linker []string
	for _, argument := range link {
		linker = append(linker, "-Wl,"+argument)
	}
	err = b.command(directory, nil, b.cc, slices.Concat(b.cflags, []string{"-dynamiclib", "-o", output},
		linker, w.ldflags, objects)...)
	if err != nil {
		return err
	}
	err = b.command(directory, nil, "codesign", "-f", "-s", "-", output)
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
	if err != nil {
		return err
	}
	for _, subframework := range w.reexports {
		err = b.linkParentSubframeworkDirectory(root, subframework)
		if err != nil {
			return err
		}
	}
	return nil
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

// SDK stubs can inline re-exported symbols. Stubs from the shared cache use the libraries' install names.
func tbdExports(content []byte, platform string) (map[string]bool, []string) {
	known := make(map[string]bool)
	var libraries []string
	sections := tbdSection.FindAllSubmatchIndex(content, -1)
	for index, section := range sections {
		key := string(content[section[2]:section[3]])
		if key != "exports" && key != "reexports" && key != "reexported-libraries" {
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
					case "libraries":
						libraries = append(libraries, name)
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
	return known, libraries
}

func tbdTargets(targets string, platform string) bool {
	for _, target := range strings.Split(targets, ",") {
		architecture, targetPlatform, _ := strings.Cut(strings.Trim(strings.TrimSpace(target), "'"), "-")
		if strings.HasPrefix(architecture, "arm64") && targetPlatform == platform {
			return true
		}
	}
	return false
}
