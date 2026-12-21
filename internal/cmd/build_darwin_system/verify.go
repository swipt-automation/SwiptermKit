package main

import (
	"bytes"
	"compress/gzip"
	"debug/macho"
	"embed"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"maps"
	"os"
	"os/exec"
	"regexp"
	"slices"
	"strconv"
	"strings"

	E "github.com/sagernet/sing/common/exceptions"
	"github.com/swipt-automation/SwiptermKit/internal/tool"
)

const (
	loadDylib           = 0xc
	identityDylib       = 0xd
	codeSignature       = 0x1d
	loadWeakDylib       = 0x80000018
	reexportDylib       = 0x8000001f
	lazyLoadDylib       = 0x20
	loadUpwardDylib     = 0x80000023
	dyldInfo            = 0x22
	dyldInfoOnly        = 0x80000022
	dyldExportsTrie     = 0x80000033
	exportReexport      = 0x08
	dyldChainedFixups   = 0x80000034
	buildVersion        = 0x32
	platformMacOS       = 1
	subtypeMask         = 0x00ffffff
	subtypeARM64E       = 2
	chainedImport       = 1
	chainedImportAdd    = 2
	chainedImportAdd64  = 3
	chainedSymbolsPlain = 0
)

const (
	bindDone               = 0x00
	bindSetDylibOrdinal    = 0x10
	bindSetDylibOrdinalLEB = 0x20
	bindSetDylibSpecial    = 0x30
	bindSetSymbol          = 0x40
	bindSetType            = 0x50
	bindSetAddend          = 0x60
	bindSetSegment         = 0x70
	bindAddAddress         = 0x80
	bindDo                 = 0x90
	bindDoAddAddress       = 0xa0
	bindDoScaled           = 0xb0
	bindDoTimesSkipping    = 0xc0
	bindThreaded           = 0xd0
	bindWeakImport         = 0x1
)

// The deployment target as LC_BUILD_VERSION encodes it.
var minimumVersion = func() uint32 {
	var major, minor uint32
	_, err := fmt.Sscanf(deploymentTarget, "%d.%d", &major, &minor)
	if err != nil {
		panic(err)
	}
	return major<<16 | minor<<8
}()

// hostLibrary reports whether library may be an image of the host's dyld shared cache, which the runtime looks up when
// the system has no file at that path; the paths are those dyld looks up in its cache.
func hostLibrary(library string) bool {
	for _, prefix := range []string{"/usr/lib/", "/System/Library/"} {
		if strings.HasPrefix(library, prefix) {
			return true
		}
	}
	return false
}

// runtimeLibrary reports whether library is libSystem, which the runtime provides to guests rather than the host.
func runtimeLibrary(library string) bool {
	return library == "/usr/lib/libSystem.B.dylib" || strings.HasPrefix(library, "/usr/lib/system/")
}

// The runner strips the version from every framework in an install name, including nested frameworks.
var frameworkVersion = regexp.MustCompile(`\.framework/Versions/[^/]+/`)

func hostInstallName(installName string) string {
	return frameworkVersion.ReplaceAllString(installName, ".framework/")
}

type image struct {
	compatibility uint32
	exports       map[string]bool
	// What it has on the oldest host, which differs from exports for host libraries and those that re-export them.
	oldest map[string]bool
}

type symbolImport struct {
	ordinal int
	name    string
	weak    bool
}

type dependency struct {
	library string
	weak    bool
	image   *image
}

func (s *system) verify() error {
	var problems []string
	for name := range s.entries {
		for _, firmlink := range firmlinks {
			if strings.HasPrefix(name, firmlink+"/") {
				problems = append(problems, name+": belongs to the data volume")
			}
		}
	}
	for name, e := range s.entries {
		if e.source == "" {
			continue
		}
		problem, err := s.verifyFile(name, e)
		if err != nil {
			return E.Cause(err, "verify ", name)
		}
		if problem != "" {
			problems = append(problems, name+": "+problem)
		}
	}
	if len(problems) > 0 {
		slices.Sort(problems)
		return E.New("system verification failed:\n", strings.Join(problems, "\n"))
	}
	return nil
}

func openMachO(source string) (*os.File, *macho.File, string, error) {
	file, err := os.Open(source)
	if err != nil {
		return nil, nil, "", err
	}
	magic := make([]byte, 4)
	_, err = file.ReadAt(magic, 0)
	if errors.Is(err, io.EOF) {
		return file, nil, "", nil
	} else if err != nil {
		file.Close()
		return nil, nil, "", err
	}
	switch binary.LittleEndian.Uint32(magic) {
	case macho.Magic64:
	case macho.Magic32, macho.MagicFat, 0xbebafeca:
		return file, nil, "not a thin arm64 Mach-O", nil
	default:
		return file, nil, "", nil
	}
	f, err := macho.NewFile(file)
	if err != nil {
		file.Close()
		return nil, nil, "", err
	}
	return file, f, "", nil
}

func macOSExports(installName string) (map[string]bool, error) {
	output, err := tool.Output(exec.Command("xcrun", "dyld_info", "-exports", installName))
	if err != nil {
		return nil, err
	}
	exports := make(map[string]bool)
	for line := range strings.SplitSeq(output, "\n") {
		fields := strings.Fields(line)
		if len(fields) >= 2 && (strings.HasPrefix(fields[0], "0x") || fields[0] == "[re-export]") {
			exports[fields[1]] = true
		}
	}
	return exports, nil
}

func directExports(file *os.File, f *macho.File) (map[string]symbolImport, error) {
	for _, load := range f.Loads {
		raw := load.Raw()
		var field int
		switch binary.LittleEndian.Uint32(raw) {
		case dyldExportsTrie:
			field = 8
		case dyldInfo, dyldInfoOnly:
			field = 40
		default:
			continue
		}
		data, err := linkedit(file, raw, field)
		if err != nil {
			return nil, err
		}
		return exportTrie(data)
	}
	return nil, nil
}

func (s *system) verifyFile(name string, e *entry) (string, error) {
	file, f, problem, err := openMachO(e.source)
	if err != nil {
		return "", err
	}
	defer file.Close()
	if f == nil {
		return problem, nil
	}
	if f.Cpu != macho.CpuArm64 || f.SubCpu&subtypeMask == subtypeARM64E {
		return "architecture is not arm64", nil
	}
	if f.Type != macho.TypeExec && f.Type != macho.TypeDylib && f.Type != macho.TypeBundle {
		return "unexpected Mach-O type " + f.Type.String(), nil
	}
	var (
		problems     []string
		dependencies []dependency
		imports      []symbolImport
	)
	if e.wrapper {
		exports, err := directExports(file, f)
		if err != nil {
			return "", err
		}
		if len(exports) > 0 {
			native, err := macOSExports("/" + name)
			if err != nil {
				return "", err
			}
			for symbol := range exports {
				if !native[symbol] {
					problems = append(problems, "not exported here on macOS: "+symbol)
				}
			}
		}
	}
	platform, signed := false, false
	for _, load := range f.Loads {
		raw := load.Raw()
		command := binary.LittleEndian.Uint32(raw)
		switch command {
		case identityDylib:
			offset := binary.LittleEndian.Uint32(raw[8:])
			library, _, _ := bytes.Cut(raw[offset:], []byte{0})
			if e.wrapper && string(library) != "/"+name {
				problems = append(problems, "unexpected install name "+string(library))
			}
		case codeSignature:
			signed = binary.LittleEndian.Uint32(raw[12:]) != 0
		case buildVersion:
			platform = binary.LittleEndian.Uint32(raw[8:]) == platformMacOS
			if binary.LittleEndian.Uint32(raw[12:]) > minimumVersion {
				problems = append(problems, "requires a newer macOS than "+deploymentTarget)
			}
		case loadDylib, loadWeakDylib, reexportDylib, lazyLoadDylib, loadUpwardDylib:
			offset := binary.LittleEndian.Uint32(raw[8:])
			library, _, _ := bytes.Cut(raw[offset:], []byte{0})
			d := dependency{library: string(library), weak: command == loadWeakDylib}
			d.image, err = s.image(d.library)
			if err != nil {
				return "", E.Cause(err, "load ", d.library)
			}
			if d.image == nil && command == reexportDylib && strings.HasPrefix(d.library, "@host/") {
				d.image = &image{}
			} else if d.image == nil && !d.weak && !runtimeLibrary(d.library) {
				problems = append(problems, "missing "+d.library)
			} else if d.image != nil && !d.weak && d.image.oldest == nil {
				problems = append(problems, "missing "+d.library+" on iOS 15")
			} else if d.image != nil && d.image.compatibility < binary.LittleEndian.Uint32(raw[20:]) {
				problems = append(problems, "incompatible "+d.library)
			}
			dependencies = append(dependencies, d)
		case dyldChainedFixups:
			fixups, err := linkedit(file, raw, 8)
			if err == nil {
				imports, err = chainedImports(fixups)
			}
			if err != nil {
				return "", err
			}
		case dyldInfo, dyldInfoOnly:
			for _, offset := range []int{16, 32} {
				stream, err := linkedit(file, raw, offset)
				if err == nil {
					imports, err = boundImports(stream, imports)
				}
				if err != nil {
					return "", err
				}
			}
		}
	}
	if !signed {
		problems = append(problems, "missing code signature")
	}
	if !platform {
		problems = append(problems, "not built for macOS")
	}
	for _, i := range imports {
		if i.weak || i.ordinal < 1 || i.ordinal > len(dependencies) {
			continue
		}
		d := dependencies[i.ordinal-1]
		if d.image != nil && !d.weak && !d.image.exports[i.name] {
			problems = append(problems, "missing "+i.name+" in "+d.library)
		} else if d.image != nil && !d.weak && d.image.oldest != nil && !d.image.oldest[i.name] {
			problems = append(problems, "missing "+i.name+" in "+d.library+" on iOS 15")
		}
	}
	slices.Sort(problems)
	problems = slices.Compact(problems)
	return strings.Join(problems, ", "), nil
}

func (s *system) image(library string) (*image, error) {
	if host, found := strings.CutPrefix(library, "@host"); found {
		return s.hostImage(host)
	}
	if !strings.HasPrefix(library, "/") {
		return nil, nil
	}
	if library == "/usr/lib/system/libsystem_swipterm.dylib" {
		exports, _ := tbdExports([]byte(wrapperPrivateInterface), platformGuest)
		return &image{compatibility: 1 << 16, exports: exports, oldest: exports}, nil
	}
	e := s.resolve(strings.TrimPrefix(library, "/"))
	if e != nil && e.node != nil {
		e = e.node
	}
	if e == nil && hostLibrary(library) && !runtimeLibrary(library) {
		return s.hostImage(library)
	}
	if e == nil || e.source == "" {
		return nil, nil
	}
	loaded, cached := s.images[e.source]
	if cached {
		return loaded, nil
	}
	file, f, _, err := openMachO(e.source)
	if err != nil {
		return nil, err
	}
	defer file.Close()
	if f == nil || f.Type != macho.TypeDylib {
		s.images[e.source] = nil
		return nil, nil
	}
	loaded = &image{}
	s.images[e.source] = loaded
	var reexports []*image
	var libraries []string
	for _, load := range f.Loads {
		raw := load.Raw()
		switch binary.LittleEndian.Uint32(raw) {
		case identityDylib:
			loaded.compatibility = binary.LittleEndian.Uint32(raw[20:])
		case loadDylib, loadWeakDylib, reexportDylib, lazyLoadDylib, loadUpwardDylib:
			offset := binary.LittleEndian.Uint32(raw[8:])
			library, _, _ := bytes.Cut(raw[offset:], []byte{0})
			libraries = append(libraries, string(library))
			if binary.LittleEndian.Uint32(raw) != reexportDylib {
				continue
			}
			reexported, err := s.image(string(library))
			if err != nil {
				return nil, err
			}
			if reexported != nil {
				reexports = append(reexports, reexported)
			}
		}
	}
	direct, err := directExports(file, f)
	if err != nil {
		return nil, err
	}
	loaded.exports = make(map[string]bool, len(direct))
	loaded.oldest = make(map[string]bool, len(direct))
	for name, target := range direct {
		loaded.exports[name] = true
		if target.ordinal > len(libraries) {
			return nil, E.New("invalid re-export ordinal for ", name)
		}
		if target.ordinal > 0 {
			if host, ok := strings.CutPrefix(libraries[target.ordinal-1], "@host"); ok {
				if available := s.oldest[hostInstallName(host)]; available != nil && !available[target.name] {
					continue
				}
			}
		}
		loaded.oldest[name] = true
	}
	for _, reexported := range reexports {
		maps.Copy(loaded.exports, reexported.exports)
		maps.Copy(loaded.oldest, reexported.oldest)
	}
	return loaded, nil
}

// CoreServices combines several macOS subframeworks on iOS. Its private exports differ
// between the 19H390, 20H392 and 21D61 shared caches and are absent from SDK stubs.
//
//go:embed source/ios15 source/ios16 source/ios17
var hostStubs embed.FS

// DARWIN_OVERRIDE entries and the class groups in darwin_appkit_classes.m augment the host framework
// with these symbols. Some frameworks, including AppKit, have no corresponding image on iOS.
//
//go:embed source/runner.tbd
var runnerStubs []byte

func runnerExports() (map[string]map[string]bool, error) {
	exports := make(map[string]map[string]bool)
	for stub := range bytes.SplitSeq(runnerStubs, []byte("\n--- !tapi-tbd")) {
		name := tbdInstallName.FindSubmatch(stub)
		if name == nil {
			return nil, E.New("no install name in source/runner.tbd")
		}
		exports[string(name[1])], _ = tbdExports(stub, platformHost)
	}
	return exports, nil
}

func hostStubContents(name string) ([]byte, error) {
	compressed, err := hostStubs.ReadFile(name)
	if err != nil {
		return nil, err
	}
	reader, err := gzip.NewReader(bytes.NewReader(compressed))
	if err != nil {
		return nil, err
	}
	defer reader.Close()
	return io.ReadAll(reader)
}

func oldestHostExports() (map[string]map[string]bool, error) {
	exports := make(map[string]map[string]bool)
	reexports := make(map[string][]string)
	err := fs.WalkDir(hostStubs, "source/ios15", func(name string, entry fs.DirEntry, err error) error {
		if err != nil || entry.IsDir() {
			return err
		}
		content, err := hostStubContents(name)
		if err != nil {
			return err
		}
		match := tbdInstallName.FindSubmatch(content)
		if match == nil {
			return E.New("no install name in ", name)
		}
		library := hostInstallName(string(match[1]))
		exports[library], reexports[library] = tbdExports(content, platformHost)
		return nil
	})
	if err != nil {
		return nil, err
	}
	var merge func(string) error
	merge = func(library string) error {
		dependencies := reexports[library]
		delete(reexports, library)
		for _, dep := range dependencies {
			if exports[dep] == nil {
				return E.New("missing iOS 15 exports of ", dep, " re-exported by ", library)
			}
			err := merge(dep)
			if err != nil {
				return err
			}
			maps.Copy(exports[library], exports[dep])
		}
		return nil
	}
	for library := range reexports {
		err = merge(library)
		if err != nil {
			return nil, err
		}
	}
	return exports, nil
}

func (s *system) hostImage(installName string) (*image, error) {
	name := hostInstallName(installName)
	key := "@host" + name
	if loaded, cached := s.images[key]; cached {
		return loaded, nil
	}
	overrides := s.runner[name]
	content, err := os.ReadFile(sdkStub(s.hostSDK, name))
	if errors.Is(err, os.ErrNotExist) {
		// A runner-only framework has no compatibility version to compare with the guest's load command.
		var loaded *image
		if overrides != nil {
			loaded = &image{compatibility: ^uint32(0), exports: overrides, oldest: overrides}
		}
		s.images[key] = loaded
		return loaded, nil
	} else if err != nil {
		return nil, err
	}
	exports, _ := tbdExports(content, platformHost)
	loaded := &image{compatibility: 1 << 16, exports: exports, oldest: s.oldest[name]}
	// The iOS runner also tries ColorSync's original install name on older hosts.
	if loaded.oldest == nil && name == "/System/Library/Frameworks/ColorSync.framework/ColorSync" {
		loaded.oldest = s.oldest["/System/Library/PrivateFrameworks/ColorSync.framework/ColorSync"]
	}
	for _, match := range tbdVersion.FindAllSubmatch(tbdLibrary(content), -1) {
		if string(match[1]) == "compatibility" {
			loaded.compatibility = packedVersion(string(match[2]))
		}
	}
	maps.Copy(loaded.exports, overrides)
	if loaded.oldest != nil {
		maps.Copy(loaded.oldest, overrides)
	}
	s.images[key] = loaded
	return loaded, nil
}

// packedVersion encodes "X.Y.Z" as Mach-O load commands do.
func packedVersion(version string) uint32 {
	var packed uint32
	parts := strings.SplitN(version, ".", 3)
	for index, shift := range []int{16, 8, 0} {
		if index < len(parts) {
			value, _ := strconv.ParseUint(parts[index], 10, 32)
			packed |= uint32(value) << shift
		}
	}
	return packed
}

func linkedit(file *os.File, raw []byte, field int) ([]byte, error) {
	data := make([]byte, binary.LittleEndian.Uint32(raw[field+4:]))
	_, err := file.ReadAt(data, int64(binary.LittleEndian.Uint32(raw[field:])))
	return data, err
}

func exportTrie(data []byte) (map[string]symbolImport, error) {
	exports := make(map[string]symbolImport)
	var walk func(offset uint64, prefix string) error
	walk = func(offset uint64, prefix string) error {
		if offset >= uint64(len(data)) {
			return E.New("malformed export trie")
		}
		size, n := binary.Uvarint(data[offset:])
		if n <= 0 {
			return E.New("malformed export trie")
		}
		offset += uint64(n)
		if size >= uint64(len(data))-offset {
			return E.New("malformed export trie")
		}
		if size > 0 {
			terminal := data[offset : offset+size]
			flags, n := binary.Uvarint(terminal)
			if n <= 0 {
				return E.New("malformed export trie")
			}
			var target symbolImport
			if flags&exportReexport != 0 {
				ordinal, m := binary.Uvarint(terminal[n:])
				if m <= 0 || ordinal == 0 || ordinal > 0xffff {
					return E.New("malformed re-export")
				}
				name, _, found := bytes.Cut(terminal[n+m:], []byte{0})
				if !found {
					return E.New("malformed re-export")
				}
				target.ordinal = int(ordinal)
				target.name = string(name)
				if target.name == "" {
					target.name = prefix
				}
			}
			exports[prefix] = target
		}
		offset += size
		count := int(data[offset])
		offset++
		for range count {
			edge, _, found := bytes.Cut(data[offset:], []byte{0})
			if !found {
				return E.New("malformed export trie")
			}
			offset += uint64(len(edge)) + 1
			child, n := binary.Uvarint(data[offset:])
			if n <= 0 {
				return E.New("malformed export trie")
			}
			offset += uint64(n)
			err := walk(child, prefix+string(edge))
			if err != nil {
				return err
			}
		}
		return nil
	}
	if len(data) == 0 {
		return exports, nil
	}
	return exports, walk(0, "")
}

func chainedImports(fixups []byte) ([]symbolImport, error) {
	if len(fixups) < 28 {
		return nil, E.New("malformed chained fixups")
	}
	importsOffset := binary.LittleEndian.Uint32(fixups[8:])
	symbolsOffset := binary.LittleEndian.Uint32(fixups[12:])
	count := binary.LittleEndian.Uint32(fixups[16:])
	format := binary.LittleEndian.Uint32(fixups[20:])
	if binary.LittleEndian.Uint32(fixups[24:]) != chainedSymbolsPlain {
		return nil, E.New("compressed chained fixup symbols")
	}
	var stride uint32
	switch format {
	case chainedImport:
		stride = 4
	case chainedImportAdd:
		stride = 8
	case chainedImportAdd64:
		stride = 16
	default:
		return nil, E.New("unknown chained import format ", format)
	}
	if uint64(importsOffset)+uint64(count)*uint64(stride) > uint64(len(fixups)) {
		return nil, E.New("malformed chained fixups")
	}
	imports := make([]symbolImport, 0, count)
	for index := range count {
		item := fixups[importsOffset+index*stride:]
		var i symbolImport
		var nameOffset uint32
		if format == chainedImportAdd64 {
			value := binary.LittleEndian.Uint64(item)
			i.ordinal = int(int16(value))
			i.weak = value>>16&1 != 0
			nameOffset = uint32(value >> 32)
		} else {
			value := binary.LittleEndian.Uint32(item)
			i.ordinal = int(int8(value))
			i.weak = value>>8&1 != 0
			nameOffset = value >> 9
		}
		position := uint64(symbolsOffset) + uint64(nameOffset)
		if position >= uint64(len(fixups)) {
			return nil, E.New("malformed chained fixups")
		}
		name, _, _ := bytes.Cut(fixups[position:], []byte{0})
		i.name = string(name)
		imports = append(imports, i)
	}
	return imports, nil
}

func boundImports(stream []byte, imports []symbolImport) ([]symbolImport, error) {
	var current symbolImport
	offset := 0
	skip := func(count int) error {
		for range count {
			for {
				if offset >= len(stream) {
					return E.New("malformed bind opcodes")
				}
				offset++
				if stream[offset-1]&0x80 == 0 {
					break
				}
			}
		}
		return nil
	}
	for offset < len(stream) {
		opcode, immediate := stream[offset]&0xf0, stream[offset]&0x0f
		offset++
		var err error
		switch opcode {
		case bindDone, bindSetType:
		case bindSetDylibOrdinal:
			current.ordinal = int(immediate)
		case bindSetDylibOrdinalLEB:
			value, n := binary.Uvarint(stream[offset:])
			if n <= 0 {
				return nil, E.New("malformed bind opcodes")
			}
			current.ordinal = int(value)
			offset += n
		case bindSetDylibSpecial:
			current.ordinal = 0
			if immediate != 0 {
				current.ordinal = int(int8(0xf0 | immediate))
			}
		case bindSetSymbol:
			name, _, found := bytes.Cut(stream[offset:], []byte{0})
			if !found {
				return nil, E.New("malformed bind opcodes")
			}
			current.name = string(name)
			current.weak = immediate&bindWeakImport != 0
			offset += len(name) + 1
		case bindSetAddend, bindSetSegment, bindAddAddress:
			err = skip(1)
		case bindDo, bindDoScaled:
			imports = append(imports, current)
		case bindDoAddAddress:
			imports = append(imports, current)
			err = skip(1)
		case bindDoTimesSkipping:
			imports = append(imports, current)
			err = skip(2)
		case bindThreaded:
			if immediate == 0 {
				err = skip(1)
			}
		default:
			err = E.New("unknown bind opcode ", opcode)
		}
		if err != nil {
			return nil, err
		}
	}
	return imports, nil
}
