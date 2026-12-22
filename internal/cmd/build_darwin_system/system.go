package main

import (
	"archive/tar"
	"crypto/sha256"
	"embed"
	"encoding/hex"
	"io"
	"io/fs"
	"os"
	"os/exec"
	"path"
	"path/filepath"
	"slices"
	"strings"
	"syscall"
	"time"

	E "github.com/sagernet/sing/common/exceptions"
	"github.com/swipt-automation/SwiptermKit/internal/tool"
)

// The system is laid out like the macOS system volume and every container shows it read-only: its root entries make
// the root directory of a container, the data volume of a container is mounted at each firmlink, and
// System/Library/Templates/Data holds what a new data volume starts with.

//go:embed all:template
var templateFiles embed.FS

const (
	templateRoot  = "System/Library/Templates/Data"
	firmlinksPath = "usr/share/firmlinks"
)

// The guest paths backed by the data volume, each by the data volume directory of the same name.
var firmlinks = []string{
	"Applications", "Library", "System/Library/Caches", "Users", "Volumes", "cores", "opt", "private", "usr/local",
}

var systemDirectories = []string{
	"System", "System/Library", "System/Library/AssetsV2", "System/Library/CoreServices", "System/Library/Templates", "bin", "dev", "sbin", "usr",
	"usr/bin", "usr/lib", "usr/libexec", "usr/sbin", "usr/share",
}

var systemFileMounts = []string{
	"System/Library/CoreServices/SystemVersion.plist",
	"System/Library/CoreServices/SystemVersionCompat.plist",
}

const browserContents = "System/Applications/Swipterm Browser.app/Contents/"

//go:embed source/browser.plist
var browserInfo []byte

var systemSymlinks = map[string]string{
	templateRoot + "/private/var/select/sh": "/bin/bash",
	browserContents + "MacOS/open":          "/usr/local/bin/open",
	"usr/bin/open":                          "../local/bin/open",
	"usr/bin/pbcopy":                        "../local/bin/pbcopy",
	"usr/bin/pbpaste":                       "../local/bin/pbpaste",
	"System/Library/CoreServices/.SystemVersionPlatform.plist": "SystemVersion.plist",
	// Xcode's optional system components live on the writable data volume.
	"System/Library/CoreServices/CoreTypes.bundle": "../../../Library/Apple/System/Library/CoreServices/CoreTypes.bundle",
	"usr/bin/rvictl":     "../../Library/Apple/usr/bin/rvictl",
	"usr/libexec/rpmuxd": "../../Library/Apple/usr/libexec/rpmuxd",
	"etc":                "private/etc",
	"tmp":                "private/tmp",
	"var":                "private/var",
}

// Directories of the data volume template beyond the firmlinks and the parents of its files.
var templateDirectories = []string{
	"Library/Application Support", "Library/Caches", "Library/Keychains", "Library/Preferences", "Users/Shared",
	"private/etc/paths.d", "private/etc/sudoers.d", "private/tmp", "private/var/db", "private/var/empty",
	"private/var/folders", "private/var/log", "private/var/root", "private/var/run", "private/var/tmp",
}

type attributes struct {
	uid  int
	gid  int
	mode int64
}

// Owners and permissions that differ from root:wheel and the installed permissions.
var attributeOverrides = map[string]attributes{
	"usr/bin/su":                                                  {0, 0, 0o4755},
	"usr/bin/chfn":                                                {0, 0, 0o4755},
	"usr/bin/passwd":                                              {0, 0, 0o4755},
	"usr/bin/sudo":                                                {0, 0, 0o4755},
	templateRoot + "/Applications":                                {0, 80, 0o775},
	templateRoot + "/Users":                                       {0, 80, 0o755},
	templateRoot + "/Users/Shared":                                {0, 0, 0o1777},
	templateRoot + "/private/etc/sudoers":                         {0, 0, 0o440},
	templateRoot + "/private/tmp":                                 {0, 0, 0o1777},
	templateRoot + "/private/var/db/dslocal":                      {0, 0, 0o700},
	templateRoot + "/private/var/empty":                           {0, 3, 0o755},
	templateRoot + "/private/var/root":                            {0, 0, 0o750},
	templateRoot + "/private/var/run":                             {0, 1, 0o775},
	templateRoot + "/private/var/tmp":                             {0, 0, 0o1777},
	templateRoot + "/private/var/db/dslocal/nodes":                {0, 0, 0o700},
	templateRoot + "/private/var/db/dslocal/nodes/Default":        {0, 0, 0o700},
	templateRoot + "/private/var/db/dslocal/nodes/Default/groups": {0, 0, 0o700},
	templateRoot + "/private/var/db/dslocal/nodes/Default/users":  {0, 0, 0o700},
}

type entry struct {
	header  tar.Header
	source  string
	data    []byte
	node    *entry
	wrapper bool
}

type system struct {
	entries map[string]*entry
	links   map[[2]uint64]string
	images  map[string]*image
	hostSDK string
	oldest  map[string]map[string]bool
	runner  map[string]map[string]bool
}

func (b *builder) writeSystem() error {
	s := &system{
		entries: make(map[string]*entry),
		links:   make(map[[2]uint64]string),
		images:  make(map[string]*image),
		hostSDK: b.hostSDK,
	}
	var err error
	s.runner, err = runnerExports()
	if err != nil {
		return err
	}
	s.oldest, err = oldestHostExports()
	if err != nil {
		return err
	}
	for _, name := range slices.Concat(systemDirectories, firmlinks) {
		err = s.directory(name, 0o755)
		if err != nil {
			return err
		}
	}
	for _, name := range systemFileMounts {
		err = s.file(name, 0o644, nil)
		if err != nil {
			return err
		}
	}
	for _, name := range []string{"AirTrafficHost", "CryptexKitHost", "DeviceLink", "Mercury", "MobileDevice", "RemotePairing"} {
		framework := "System/Library/PrivateFrameworks/" + name + ".framework"
		err = s.add(framework, &entry{header: tar.Header{
			Typeflag: tar.TypeSymlink, Linkname: "../../../Library/Apple/" + framework, Mode: 0o755,
		}})
		if err != nil {
			return err
		}
	}
	hierarchy, err := b.classHierarchy()
	if err != nil {
		return err
	}
	err = s.file("usr/share/objc-classes", 0o644, hierarchy.encode())
	if err != nil {
		return err
	}
	err = s.file(browserContents+"Info.plist", 0o644, browserInfo)
	if err != nil {
		return err
	}
	for name, target := range systemSymlinks {
		err = s.add(name, &entry{header: tar.Header{Typeflag: tar.TypeSymlink, Linkname: target, Mode: 0o755}})
		if err != nil {
			return err
		}
	}
	var table strings.Builder
	for _, name := range firmlinks {
		table.WriteString("/" + name + "\t" + name + "\n")
	}
	err = s.file(firmlinksPath, 0o644, []byte(table.String()))
	if err != nil {
		return err
	}
	err = s.writeTemplate()
	if err != nil {
		return err
	}
	for _, p := range packages {
		root := filepath.Join(b.work, "root", p.name)
		if _, err = os.Stat(root); os.IsNotExist(err) {
			return E.New("package ", p.name, " is not built, run a full build")
		}
		err = s.addPackage(p, root)
		if err != nil {
			return E.Cause(err, "collect ", p.name)
		}
	}
	s.orderLinks()
	for name, override := range attributeOverrides {
		e := s.entries[name]
		if e == nil {
			return E.New("attributes for missing path ", name)
		}
		e.header.Uid = override.uid
		e.header.Gid = override.gid
		e.header.Mode = override.mode
	}
	err = s.verify()
	if err != nil {
		return err
	}
	if err := s.reportClassCollisions(hierarchy); err != nil {
		return err
	}
	return s.write(b.epoch)
}

// orderLinks makes the first name of every hard-linked file in archive order hold its content, so that extraction
// meets each link after its target.
func (s *system) orderLinks() {
	groups := make(map[*entry][]string)
	for name, e := range s.entries {
		if e.node != nil {
			groups[e.node] = append(groups[e.node], name)
		}
	}
	for primary, names := range groups {
		var primaryName string
		for name, e := range s.entries {
			if e == primary {
				primaryName = name
			}
		}
		first := slices.Min(names)
		if first > primaryName {
			continue
		}
		content := s.entries[first]
		content.header.Typeflag = tar.TypeReg
		content.header.Linkname = ""
		content.header.Size = primary.header.Size
		content.header.Mode = primary.header.Mode
		content.source = primary.source
		content.node = nil
		for _, name := range append(names, primaryName) {
			if name == first {
				continue
			}
			e := s.entries[name]
			e.header = tar.Header{Typeflag: tar.TypeLink, Linkname: first, Mode: content.header.Mode}
			e.source = ""
			e.node = content
		}
	}
}

func (s *system) add(name string, e *entry) error {
	existing := s.entries[name]
	if existing != nil {
		if existing.header.Typeflag == tar.TypeDir && e.header.Typeflag == tar.TypeDir {
			return nil
		}
		return E.New("conflicting path ", name)
	}
	parent := path.Dir(name)
	if parent != "." && s.entries[parent] == nil {
		err := s.directory(parent, 0o755)
		if err != nil {
			return err
		}
	}
	s.entries[name] = e
	return nil
}

func (s *system) directory(name string, mode int64) error {
	return s.add(name, &entry{header: tar.Header{Typeflag: tar.TypeDir, Mode: mode}})
}

func (s *system) file(name string, mode int64, data []byte) error {
	return s.add(name, &entry{header: tar.Header{Typeflag: tar.TypeReg, Mode: mode}, data: data})
}

func (s *system) writeTemplate() error {
	for _, name := range slices.Concat(firmlinks, templateDirectories) {
		err := s.directory(templateRoot+"/"+name, 0o755)
		if err != nil {
			return err
		}
	}
	err := fs.WalkDir(templateFiles, "template", func(name string, item fs.DirEntry, err error) error {
		if err != nil || item.IsDir() {
			return err
		}
		data, err := templateFiles.ReadFile(name)
		if err != nil {
			return err
		}
		return s.file(templateRoot+"/"+strings.TrimPrefix(name, "template/"), 0o644, data)
	})
	if err != nil {
		return err
	}
	for name, data := range accountFiles() {
		mode := int64(0o644)
		if strings.HasPrefix(name, dslocalPath) {
			mode = 0o600
		}
		err = s.file(templateRoot+"/"+name, mode, data)
		if err != nil {
			return err
		}
	}
	return nil
}

func (p pkg) ships(name string) bool {
	shipped := false
	for _, pattern := range p.ship {
		negated := strings.HasPrefix(pattern, "!")
		if shipPatternMatches(strings.TrimPrefix(pattern, "!"), name) {
			shipped = !negated
		}
	}
	return shipped
}

func shipPatternMatches(pattern string, name string) bool {
	if strings.HasSuffix(pattern, "/") {
		return strings.HasPrefix(name+"/", pattern)
	}
	matched, _ := path.Match(pattern, name)
	return matched
}

// systemPath places an installed path: defaults under private/ belong to the data volume template.
func systemPath(name string) string {
	for _, directory := range []string{"etc", "tmp", "var"} {
		if name == directory || strings.HasPrefix(name, directory+"/") {
			name = "private/" + name
		}
	}
	if name == "private" || strings.HasPrefix(name, "private/") {
		return templateRoot + "/" + name
	}
	return name
}

func (s *system) addPackage(p pkg, root string) error {
	matched := make(map[string]bool)
	commands := make(map[string]bool)
	err := filepath.WalkDir(root, func(file string, item fs.DirEntry, err error) error {
		if err != nil || file == root {
			return err
		}
		relative, err := filepath.Rel(root, file)
		if err != nil {
			return err
		}
		installed := filepath.ToSlash(relative)
		shipped := p.ships(installed)
		switch path.Dir(installed) {
		case "bin", "sbin", "usr/bin", "usr/sbin", "usr/libexec":
			if shipped {
				commands[item.Name()] = true
			}
		case "usr/share/man/man1", "usr/share/man/man8":
			page := strings.TrimSuffix(item.Name(), ".gz")
			shipped = shipped || commands[strings.TrimSuffix(page, path.Ext(page))]
		}
		if item.IsDir() {
			// A shipped directory keeps its permissions; others appear only as parents of shipped files.
			if !shipped {
				return nil
			}
		} else if !shipped {
			return nil
		}
		for _, pattern := range p.ship {
			if !strings.HasPrefix(pattern, "!") && shipPatternMatches(pattern, installed) {
				matched[pattern] = true
			}
		}
		name := systemPath(installed)
		info, err := item.Info()
		if err != nil {
			return err
		}
		e := &entry{header: tar.Header{Mode: int64(info.Mode().Perm())}}
		if info.Mode()&fs.ModeSetuid != 0 {
			e.header.Mode |= 0o4000
		}
		if info.Mode()&fs.ModeSetgid != 0 {
			e.header.Mode |= 0o2000
		}
		if info.Mode()&fs.ModeSticky != 0 {
			e.header.Mode |= 0o1000
		}
		switch {
		case info.IsDir():
			e.header.Typeflag = tar.TypeDir
		case info.Mode()&fs.ModeSymlink != 0:
			e.header.Typeflag = tar.TypeSymlink
			e.header.Linkname, err = os.Readlink(file)
			if err != nil {
				return err
			}
		case info.Mode().IsRegular():
			stat := info.Sys().(*syscall.Stat_t)
			node := [2]uint64{uint64(stat.Dev), stat.Ino}
			if first, loaded := s.links[node]; loaded {
				e.header.Typeflag = tar.TypeLink
				e.header.Linkname = first
				e.node = s.entries[first]
			} else {
				s.links[node] = name
				e.header.Typeflag = tar.TypeReg
				e.header.Size = info.Size()
				e.source = file
				e.wrapper = p.wrappers
			}
		default:
			return E.New("unsupported file type ", file)
		}
		return s.add(name, e)
	})
	if err != nil {
		return err
	}
	for _, pattern := range p.ship {
		if !strings.HasPrefix(pattern, "!") && !matched[pattern] {
			return E.New("nothing installed matches ", pattern)
		}
	}
	return nil
}

// write produces the image archive, its digest and the manifest describing every node of the system.
func (s *system) write(epoch int64) error {
	err := os.MkdirAll(filepath.Dir(outputPath), 0o755)
	if err != nil {
		return err
	}
	temporary := outputPath + ".partial"
	file, err := os.Create(temporary)
	if err != nil {
		return err
	}
	compressor := exec.Command("zstd", "-q", "-19", "-T0", "-c")
	compressor.Stdout = file
	compressor.Stderr = os.Stderr
	input, err := compressor.StdinPipe()
	if err == nil {
		err = compressor.Start()
	}
	hash := sha256.New()
	if err == nil {
		err = E.Errors(s.writeTar(io.MultiWriter(input, hash), time.Unix(epoch, 0)), input.Close(), compressor.Wait())
	}
	err = E.Errors(err, file.Close())
	if err == nil {
		err = os.Rename(temporary, outputPath)
	}
	if err != nil {
		os.Remove(temporary)
		return err
	}
	err = os.WriteFile(digestPath, []byte(hex.EncodeToString(hash.Sum(nil))), 0o644)
	if err != nil {
		return err
	}
	err = os.WriteFile(manifestPath, s.manifest(), 0o644)
	if err != nil {
		return err
	}
	return tool.MarkLocal(outputPath, manifestPath, digestPath)
}

func (s *system) names() []string {
	names := make([]string, 0, len(s.entries))
	for name := range s.entries {
		names = append(names, name)
	}
	slices.Sort(names)
	return names
}

func (s *system) writeTar(output io.Writer, mtime time.Time) error {
	writer := tar.NewWriter(output)
	for _, name := range s.names() {
		e := s.entries[name]
		header := e.header
		if e.node != nil {
			header.Uid, header.Gid, header.Mode = e.node.header.Uid, e.node.header.Gid, e.node.header.Mode
		}
		header.Name = name
		if header.Typeflag == tar.TypeDir {
			header.Name += "/"
		}
		header.Size = int64(len(e.data))
		if e.source != "" {
			header.Size = e.header.Size
		}
		header.ModTime = mtime
		header.Format = tar.FormatPAX
		err := writer.WriteHeader(&header)
		if err != nil {
			return err
		}
		switch {
		case e.source != "":
			file, err := os.Open(e.source)
			if err != nil {
				return err
			}
			_, err = io.Copy(writer, file)
			err = E.Errors(err, file.Close())
			if err != nil {
				return err
			}
		case e.data != nil:
			_, err = writer.Write(e.data)
			if err != nil {
				return err
			}
		}
	}
	return writer.Close()
}

func (s *system) resolve(name string) *entry {
	for range 16 {
		e := s.entries[name]
		if e == nil || e.header.Typeflag != tar.TypeSymlink {
			return e
		}
		target := e.header.Linkname
		if !path.IsAbs(target) {
			target = path.Join(path.Dir(name), target)
		}
		name = strings.TrimPrefix(path.Clean(target), "/")
	}
	return nil
}
