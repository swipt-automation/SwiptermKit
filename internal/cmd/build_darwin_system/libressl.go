package main

import (
	"maps"
	"os"
	"path/filepath"
	"slices"
	"strconv"
	"strings"
)

var libreSSL28OpenBSD = gitSource("libressl-openbsd-2.8.3", "https://github.com/libressl/openbsd.git", "0fc41ea005912a273e7de8a691f9d0ec475fcc31")

func libreSSL28Package() pkg {
	return pkg{
		name:     "libressl-2.8",
		source:   gitSource("libressl-portable-2.8.3", "https://github.com/libressl/portable.git", "e9a8c2d292d665e481322f9c8c10c96753299705"),
		extra:    []source{libreSSL28OpenBSD},
		build:    (*builder).buildLibreSSL28,
		wrappers: true,
		ship:     []string{"usr/lib/*.dylib"},
	}
}

func (b *builder) buildLibreSSL28(directory, root string) error {
	source, err := b.sourcePath(libreSSL28OpenBSD)
	if err != nil {
		return err
	}
	err = os.Symlink(source, filepath.Join(directory, "openbsd"))
	if err == nil {
		// The first part of upstream update.sh checks out the moving OPENBSD_6_4 branch.
		err = b.command(directory, nil, "/bin/sh", "-ec", `sed -n '/^# setup source paths/,$p' update.sh | /bin/sh -e`)
	}
	if err == nil {
		err = b.command(directory, []string{"CC=" + b.cc, "CFLAGS=" + strings.Join(b.cflags, " ")},
			"cmake", "-S", ".", "-B", "obj", "-DCMAKE_POLICY_VERSION_MINIMUM=3.5", "-DLIBRESSL_SKIP_INSTALL=ON",
			"-DLIBRESSL_APPS=OFF", "-DLIBRESSL_TESTS=OFF", "-DENABLE_ASM=OFF", "-DOPENSSLDIR=/private/etc/ssl")
	}
	if err == nil {
		err = b.command(directory, nil, "cmake", "--build", "obj", "--target", "crypto", "ssl", "tls", "--parallel", b.jobs)
	}
	if err != nil {
		return err
	}
	var dependencies []string
	for _, library := range []struct {
		name  string
		major int
	}{{"crypto", 44}, {"ssl", 46}, {"tls", 18}} {
		name := "usr/lib/lib" + library.name + "." + strconv.Itoa(library.major) + ".dylib"
		exports, err := macOSExports("/" + name)
		if err != nil {
			return err
		}
		list := library.name + ".exports"
		err = os.WriteFile(filepath.Join(directory, list), []byte(strings.Join(slices.Sorted(maps.Keys(exports)), "\n")+"\n"), 0o644)
		if err != nil {
			return err
		}
		version := strconv.Itoa(library.major + 1)
		flags := []string{
			"-dynamiclib", "-install_name", "/" + name, "-current_version", version + ".1", "-compatibility_version", version,
			"-Wl,-dead_strip,-fatal_warnings", "-Wl,-force_load,obj/" + library.name + "/lib" + library.name + ".a",
			"-Wl,-exported_symbols_list," + list,
		}
		if library.name == "crypto" {
			// Apple exports the original LibreSSL entry points under legacy names alongside its CommonCrypto versions.
			flags = append(flags, "-Wl,-alias,_SHA256_Init,_SHA256_Init_legacy", "-Wl,-alias,_SHA256_Transform,_SHA256_Transform_legacy")
		}
		err = b.compileTool(directory, root, name, append(flags, dependencies...)...)
		if err != nil {
			return err
		}
		dependencies = append(dependencies, filepath.Join(root, name))
	}
	return nil
}
