package kernelbuild

import (
	"debug/macho"
	"encoding/binary"
	"os"
	"path/filepath"
	"slices"
	"strings"

	E "github.com/sagernet/sing/common/exceptions"
	"github.com/swipt-automation/SwiptermKit/internal/cpio"
)

func (t Tree) PackageModules(destination string) error {
	builtin, err := os.ReadFile(filepath.Join(t.Output, "modules.builtin"))
	if err != nil {
		return err
	}
	info, err := os.ReadFile(filepath.Join(t.Output, "modules.builtin.modinfo"))
	if err != nil {
		return err
	}
	return t.packageBuiltinModules(destination, builtin, info)
}

func (t Tree) PackageMachOModules(destination string) error {
	kernel, err := macho.Open(filepath.Join(t.Output, "vmlinux.kernel.o"))
	if err != nil {
		return err
	}
	defer kernel.Close()
	section := kernel.Section("__modinfo")
	if section == nil {
		return E.New("missing kernel __modinfo section")
	}
	info, err := section.Data()
	if err != nil {
		return err
	}
	var builtin strings.Builder
	var previous string
	for record := range strings.SplitSeq(string(info), "\x00") {
		_, field, _ := strings.Cut(record, ".")
		files, found := strings.CutPrefix(field, "file=")
		if !found {
			continue
		}
		for file := range strings.FieldsSeq(files) {
			if file != previous {
				builtin.WriteString("kernel/" + file + ".ko\n")
				previous = file
			}
		}
	}
	return t.packageBuiltinModules(destination, []byte(builtin.String()), info)
}

func (t Tree) packageBuiltinModules(destination string, builtin, info []byte) error {
	release, err := os.ReadFile(filepath.Join(t.Output, "include", "config", "kernel.release"))
	if err != nil {
		return err
	}
	var names, aliases []moduleIndexEntry
	for file := range strings.FieldsSeq(string(builtin)) {
		name, _, _ := strings.Cut(filepath.Base(file), ".")
		names = append(names, moduleIndexEntry{key: strings.ReplaceAll(name, "-", "_")})
	}
	for record := range strings.SplitSeq(string(info), "\x00") {
		name, field, _ := strings.Cut(record, ".")
		if alias, found := strings.CutPrefix(field, "alias="); found {
			aliases = append(aliases, moduleIndexEntry{key: normalizeAlias(alias), value: name})
		}
	}
	empty := moduleIndex(nil)
	directory := "swipterm/lib/modules/" + strings.TrimSpace(string(release))
	var entries []cpio.Entry
	for _, name := range []string{"swipterm", "swipterm/lib", "swipterm/lib/modules", directory} {
		entries = append(entries, cpio.Entry{Name: name, Mode: cpio.Directory | 0o755})
	}
	add := func(name string, data []byte) {
		entries = append(entries, cpio.Entry{Name: directory + "/" + name, Mode: cpio.Regular | 0o644, Data: data})
	}
	add("modules.alias", []byte("# Aliases extracted from modules themselves.\n"))
	add("modules.alias.bin", empty)
	add("modules.builtin", builtin)
	add("modules.builtin.alias.bin", moduleIndex(aliases))
	add("modules.builtin.bin", moduleIndex(names))
	add("modules.builtin.modinfo", info)
	add("modules.dep", nil)
	add("modules.dep.bin", empty)
	add("modules.devname", nil)
	add("modules.order", nil)
	add("modules.softdep", []byte("# Soft dependencies extracted from modules themselves.\n"))
	add("modules.symbols", []byte("# Aliases for symbols, used by symbol_request().\n"))
	add("modules.symbols.bin", empty)
	add("modules.weakdep", []byte("# Weak dependencies extracted from modules themselves.\n"))
	archive, err := os.Create(destination)
	if err != nil {
		return err
	}
	err = E.Errors(cpio.Write(archive, entries, t.Time.Unix()), archive.Close())
	if err != nil {
		os.Remove(destination)
	}
	return err
}

func normalizeAlias(alias string) string {
	data := []byte(alias)
	var inRange bool
	for i, c := range data {
		switch c {
		case '[':
			inRange = true
		case ']':
			inRange = false
		case '-':
			if !inRange {
				data[i] = '_'
			}
		}
	}
	return string(data)
}

type moduleIndexEntry struct {
	key   string
	value string
}

// libkmod stores a compressed trie with big-endian offsets and node flags in the upper three bits.
func moduleIndex(entries []moduleIndexEntry) []byte {
	slices.SortStableFunc(entries, func(a, b moduleIndexEntry) int {
		return strings.Compare(a.key, b.key)
	})
	data := binary.BigEndian.AppendUint32(nil, 0xb007f457)
	data = binary.BigEndian.AppendUint32(data, 0x00020001)
	data = binary.BigEndian.AppendUint32(data, 12)
	if len(entries) == 0 {
		return data
	}
	return appendIndexNode(data, 8, entries, 0)
}

func appendIndexNode(data []byte, offset int, entries []moduleIndexEntry, depth int) []byte {
	node := uint32(len(data))
	first, last := entries[0].key, entries[len(entries)-1].key
	end := depth
	if depth > 0 {
		for end < len(first) && first[end] == last[end] {
			end++
		}
		if end > depth {
			node |= 0x80000000
			data = append(data, first[depth:end]...)
			data = append(data, 0)
		}
	}
	count := 0
	for count < len(entries) && len(entries[count].key) == end {
		count++
	}
	children := entries[count:]
	var low byte
	var table int
	if len(children) > 0 {
		node |= 0x20000000
		low = children[0].key[end]
		high := last[end]
		data = append(data, low, high)
		table = len(data)
		data = append(data, make([]byte, (int(high-low)+1)*4)...)
	}
	if count > 0 {
		node |= 0x40000000
		data = binary.BigEndian.AppendUint32(data, uint32(count))
		// depmod prepends values of equal priority.
		for _, entry := range slices.Backward(entries[:count]) {
			data = binary.BigEndian.AppendUint32(data, 0)
			data = append(data, entry.value...)
			data = append(data, 0)
		}
	}
	binary.BigEndian.PutUint32(data[offset:], node)
	for len(children) > 0 {
		c := children[0].key[end]
		n := 1
		for n < len(children) && children[n].key[end] == c {
			n++
		}
		data = appendIndexNode(data, table+int(c-low)*4, children[:n], end+1)
		children = children[n:]
	}
	return data
}
