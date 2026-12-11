package main

import (
	"path/filepath"
	"slices"
	"strings"
)

// libc++ comes from the host, except std::filesystem's operations, directory entries and directory iterators, which
// are built from upstream sources of the release whose headers the SDK has: they reach files through the system calls
// of the guest, so that they see the container's namespace as the guest does, mounts, synthetic files and symbolic
// links included. Paths, errors and the clock, which reach no file, stay the host's.

var libcxxSource = gitSource("llvm-project-22.1.6", "https://github.com/llvm/llvm-project.git", "llvmorg-22.1.6",
	"libcxx/src")

func (b *builder) buildLibcxx(directory string, root string) error {
	sources := filepath.Join(directory, "libcxx", "src")
	var objects []string
	for _, name := range []string{"directory_entry.cpp", "directory_iterator.cpp", "operations.cpp"} {
		source := filepath.Join(sources, "filesystem", name)
		object := strings.TrimSuffix(source, ".cpp") + ".o"
		err := b.command(directory, nil, b.cc+"++", slices.Concat(b.cflags, []string{
			"-std=c++23", "-D_LIBCPP_BUILDING_LIBRARY", "-fvisibility=hidden", "-fvisibility-inlines-hidden",
			"-I" + sources, "-c", source, "-o", object,
		})...)
		if err != nil {
			return err
		}
		objects = append(objects, object)
	}
	return b.buildWrapper(filepath.Join(directory, "libc++"), root, wrapper{
		installName: "/usr/lib/libc++.1.dylib",
		source:      "libc++",
		ldflags:     []string{"-nostdlib++"},
		objects:     objects,
	})
}
