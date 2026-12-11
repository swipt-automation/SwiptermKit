package main

import (
	_ "embed"
	"os"
	"path/filepath"
	"regexp"
	"runtime"
	"slices"
	"strings"

	"golang.org/x/sync/errgroup"
)

// libc++, built whole from upstream sources of the release whose headers the SDK has, configured as Apple configures
// it: the SDK's __config_site and __assertion_handler, and libc++abi as its ABI library, which it re-exports as macOS's
// does. Its state (the standard streams, the global locale, the clocks, threads and files it reaches) is the guest's, and
// so are operator new and delete, which allocate from the guest's malloc, so that what C++ programs leave allocated ends
// with their process; libc++abi stays the host's, so exceptions and type information are those of host libraries too,
// and objects of the standard library cross between them.

var libcxxSource = gitSource("llvm-project-22.1.6", "https://github.com/llvm/llvm-project.git", "llvmorg-22.1.6",
	"libcxx/include", "libcxx/lib", "libcxx/src", "libcxxabi/include", "libc/shared", "libc/hdr",
	"libc/include/llvm-libc-macros", "libc/include/llvm-libc-types", "libc/src/__support")

// The sources of the shared library in libcxx/src/CMakeLists.txt, with threads, the random device, localization and
// the filesystem library and the definitions of operator new and delete enabled.
var libcxxSources = []string{
	"algorithm.cpp", "any.cpp", "bind.cpp", "call_once.cpp", "charconv.cpp", "chrono.cpp", "error_category.cpp",
	"exception.cpp", "expected.cpp", "filesystem/filesystem_clock.cpp", "filesystem/filesystem_error.cpp",
	"filesystem/path.cpp", "functional.cpp", "hash.cpp", "memory.cpp", "memory_resource.cpp", "new.cpp",
	"new_handler.cpp", "new_helpers.cpp", "optional.cpp", "print.cpp", "random_shuffle.cpp", "ryu/d2fixed.cpp", "ryu/d2s.cpp",
	"ryu/f2s.cpp", "stdexcept.cpp", "string.cpp", "system_error.cpp", "typeinfo.cpp", "valarray.cpp", "variant.cpp",
	"vector.cpp", "verbose_abort.cpp",
	"atomic.cpp", "barrier.cpp", "condition_variable_destructor.cpp", "condition_variable.cpp", "future.cpp",
	"mutex_destructor.cpp", "mutex.cpp", "shared_mutex.cpp", "thread.cpp",
	"random.cpp",
	"fstream.cpp", "ios.cpp", "ios.instantiations.cpp", "iostream.cpp", "locale.cpp", "ostream.cpp", "regex.cpp",
	"strstream.cpp",
	"filesystem/directory_entry.cpp", "filesystem/directory_iterator.cpp", "filesystem/operations.cpp",
}

// Apple's own export of macOS's libc++, which no upstream release has.
//
//go:embed source/libc++/hardening.cc
var libcxxHardeningSource []byte

// Apple's operators new and delete with a type descriptor, which macOS's libc++ re-exports from libc++abi.
//
//go:embed source/libc++/typed_new.cc
var libcxxTypedNewSource []byte

var operatorNewDelete = regexp.MustCompile(`^__Z(nw|na|dl|da)`)

func (b *builder) buildLibcxx(directory string, root string) error {
	const installName = "/usr/lib/libc++.1.dylib"
	stub, err := os.ReadFile(sdkStub(b.sdk, installName))
	if err != nil {
		return err
	}
	site := filepath.Join(directory, "site")
	err = os.MkdirAll(site, 0o755)
	for _, name := range []string{"__config_site", "__assertion_handler"} {
		var content []byte
		if err == nil {
			content, err = os.ReadFile(filepath.Join(b.sdk, "usr", "include", "c++", "v1", name))
		}
		if err == nil {
			err = os.WriteFile(filepath.Join(site, name), content, 0o644)
		}
	}
	// Building the library takes every interface of libc++abi for available, but that of hosts before iOS 18 lacks
	// __cxa_init_primary_exception.
	if err == nil {
		err = edit(filepath.Join(directory, "libcxx", "include", "__configuration", "availability.h"),
			"#define _LIBCPP_AVAILABILITY_HAS_INIT_PRIMARY_EXCEPTION _LIBCPP_INTRODUCED_IN_LLVM_18\n",
			"#define _LIBCPP_AVAILABILITY_HAS_INIT_PRIMARY_EXCEPTION 0\n")
	}
	hardening := filepath.Join(directory, "hardening.cc")
	if err == nil {
		err = os.WriteFile(hardening, libcxxHardeningSource, 0o644)
	}
	typedNew := filepath.Join(directory, "typed_new.cc")
	if err == nil {
		err = os.WriteFile(typedNew, libcxxTypedNewSource, 0o644)
	}
	if err != nil {
		return err
	}
	sources := filepath.Join(directory, "libcxx", "src")
	flags := slices.Concat(b.cflags, []string{
		"-std=c++23", "-nostdinc++", "-I" + site, "-I" + filepath.Join(directory, "libcxx", "include"),
		"-I" + filepath.Join(directory, "libcxxabi", "include"), "-I" + sources, "-I" + filepath.Join(directory, "libc"),
		"-DLIBC_NAMESPACE=__llvm_libc_common_utils", "-fvisibility=hidden", "-fvisibility-inlines-hidden",
		"-fsized-deallocation", "-D_LIBCPP_BUILDING_LIBRARY", "-D_LIBCPP_AVAILABILITY_MINIMUM_HEADER_VERSION=2",
		"-D_LIBCPP_REMOVE_TRANSITIVE_INCLUDES", "-DLIBCXX_BUILDING_LIBCXXABI",
	})
	inputs := []string{hardening, typedNew}
	for _, name := range libcxxSources {
		inputs = append(inputs, filepath.Join(sources, name))
	}
	objects := make([]string, len(inputs))
	var group errgroup.Group
	group.SetLimit(runtime.NumCPU())
	for index, input := range inputs {
		objects[index] = strings.TrimSuffix(input, filepath.Ext(input)) + ".o"
		group.Go(func() error {
			return b.command(directory, nil, b.cc+"++", slices.Concat(flags, []string{"-c", input, "-o", objects[index]})...)
		})
	}
	err = group.Wait()
	if err != nil {
		return err
	}
	known, err := b.macosExports(installName)
	if err != nil {
		return err
	}
	own := tbdSymbols(stub, platformGuest, "exports")
	abiExports := tbdSymbols(stub, platformGuest, "reexports")
	for name := range abiExports {
		if operatorNewDelete.MatchString(name) {
			own[name] = true
			delete(abiExports, name)
		}
	}
	exports := filepath.Join(directory, "libc++.exp")
	err = exportList(own, nil, exports)
	if err != nil {
		return err
	}
	reexports := filepath.Join(directory, "libc++abi.exp")
	err = exportList(abiExports, nil, reexports)
	if err != nil {
		return err
	}
	abi, _, err := b.hostStub(directory, "/usr/lib/libc++abi.dylib", "libc++abi.tbd")
	if err != nil {
		return err
	}
	library := filepath.Join(root, installName)
	err = os.MkdirAll(filepath.Dir(library), 0o755)
	if err != nil {
		return err
	}
	lists := filepath.Join(directory, "libcxx", "lib")
	err = b.command(directory, nil, b.cc+"++", slices.Concat(b.cflags, tbdVersions(stub), []string{
		"-dynamiclib", "-nostdlib++", "-install_name", installName, "-Wl,-not_for_dyld_shared_cache",
		"-Wl,-exported_symbols_list," + exports, "-Wl,-reexported_symbols_list," + reexports,
		"-Wl,-force_symbols_not_weak_list," + filepath.Join(lists, "notweak.exp"),
		"-Wl,-force_symbols_weak_list," + filepath.Join(lists, "weak.exp"),
		"-o", library, abi,
	}, objects)...)
	if err != nil {
		return err
	}
	return checkExports(library, known, nil)
}
