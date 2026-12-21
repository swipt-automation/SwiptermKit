package main

import (
	"bytes"
	"cmp"
	_ "embed"
	"encoding/binary"
	"os/exec"
	"path/filepath"
	"slices"
	"strings"

	E "github.com/sagernet/sing/common/exceptions"
	"github.com/swipt-automation/SwiptermKit/internal/tool"
)

//go:embed source/class_hierarchy.c
var classHierarchySource []byte

type macClass struct {
	address, parent, library, name string
}

type classHierarchy []macClass

// Read the same live macOS cache as macOSExports. The SDK's text stubs have no superclass information.
func (b *builder) classHierarchy() (classHierarchy, error) {
	program := filepath.Join(b.work, "build", "class_hierarchy")
	compile := exec.Command(b.cc, "-isysroot", b.sdk, "-fblocks", "-lobjc", "-x", "c", "-", "-o", program)
	compile.Stdin = bytes.NewReader(classHierarchySource)
	if err := tool.Run(compile); err != nil {
		return nil, err
	}
	output, err := tool.Output(exec.Command(program))
	if err != nil {
		return nil, err
	}
	var classes classHierarchy
	for line := range strings.SplitSeq(output, "\n") {
		fields := strings.SplitN(line, "\t", 4)
		if len(fields) != 4 {
			return nil, E.New("invalid macOS class record: ", line)
		}
		classes = append(classes, macClass{fields[0], fields[1], fields[2], fields[3]})
	}
	slices.SortFunc(classes, func(a, b macClass) int {
		return cmp.Or(cmp.Compare(a.name, b.name), cmp.Compare(a.library, b.library))
	})
	return classes, nil
}

func (classes classHierarchy) encode() []byte {
	indices := make(map[string]uint32, len(classes))
	for i, c := range classes {
		indices[c.address] = uint32(i + 1)
	}
	// The runner mmaps a count, sorted triples (name offset, library offset, one-based parent index), then strings.
	data := make([]byte, 4+12*len(classes))
	binary.LittleEndian.PutUint32(data, uint32(len(classes)))
	offsets := make(map[string]uint32)
	intern := func(value string) uint32 {
		if offset, found := offsets[value]; found {
			return offset
		}
		offset := uint32(len(data))
		offsets[value] = offset
		data = append(data, value...)
		data = append(data, 0)
		return offset
	}
	for i, c := range classes {
		name, library := intern(c.name), intern(c.library)
		entry := data[4+12*i:]
		binary.LittleEndian.PutUint32(entry, name)
		binary.LittleEndian.PutUint32(entry[4:], library)
		binary.LittleEndian.PutUint32(entry[8:], indices[c.parent])
	}
	return data
}
