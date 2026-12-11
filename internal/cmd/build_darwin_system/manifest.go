package main

import (
	"archive/tar"
	"encoding/binary"
	"slices"
	"strings"
)

// The manifest gives the runtime the owner, group and full mode of every node of the system, which its extracted copy
// on the host cannot keep, and the paths of built-in commands. Layout, little-endian:
//
//	header  { char magic[4] = "SWDM"; uint32 version = 1; uint32 count; uint32 strings_size }
//	entries { uint32 path; uint32 uid; uint32 gid; uint32 mode; uint32 flags }[count], sorted by path bytes
//	strings  NUL-terminated paths relative to the system root ("" is the root); path is an offset here
const (
	manifestVersion     = 1
	manifestFlagCommand = 1
	modeDirectory       = 0o040000
	modeRegular         = 0o100000
	modeSymlink         = 0o120000
)

type manifestEntry struct {
	path  string
	uid   uint32
	gid   uint32
	mode  uint32
	flags uint32
}

func (s *system) manifest() []byte {
	entries := []manifestEntry{{path: "", mode: modeDirectory | 0o755}}
	for name, e := range s.entries {
		header := e.header
		if e.node != nil {
			header = e.node.header
		}
		kind := uint32(modeRegular)
		switch header.Typeflag {
		case tar.TypeDir:
			kind = modeDirectory
		case tar.TypeSymlink:
			kind = modeSymlink
		}
		entries = append(entries, manifestEntry{
			path: name,
			uid:  uint32(int32(header.Uid)),
			gid:  uint32(int32(header.Gid)),
			mode: kind | uint32(header.Mode),
		})
	}
	for _, name := range s.builtin {
		entries = append(entries, manifestEntry{path: name, mode: modeRegular | 0o755, flags: manifestFlagCommand})
	}
	slices.SortFunc(entries, func(a manifestEntry, b manifestEntry) int {
		return strings.Compare(a.path, b.path)
	})
	var pool []byte
	table := make([]byte, 0, len(entries)*20)
	for _, e := range entries {
		table = binary.LittleEndian.AppendUint32(table, uint32(len(pool)))
		table = binary.LittleEndian.AppendUint32(table, e.uid)
		table = binary.LittleEndian.AppendUint32(table, e.gid)
		table = binary.LittleEndian.AppendUint32(table, e.mode)
		table = binary.LittleEndian.AppendUint32(table, e.flags)
		pool = append(append(pool, e.path...), 0)
	}
	output := []byte("SWDM")
	output = binary.LittleEndian.AppendUint32(output, manifestVersion)
	output = binary.LittleEndian.AppendUint32(output, uint32(len(entries)))
	output = binary.LittleEndian.AppendUint32(output, uint32(len(pool)))
	return append(append(output, table...), pool...)
}
