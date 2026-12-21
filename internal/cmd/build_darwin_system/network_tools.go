package main

import (
	"embed"
	"os"
	"path/filepath"
	"slices"
	"strings"

	"github.com/swipt-automation/SwiptermKit/internal/tool"
)

//go:embed source/network/*.patch
var networkPatches embed.FS

var ioKitUserSource = appleSource("IOKitUser-100231.120.3")

var networkTools = []pkg{
	{
		name:   "network_cmds",
		source: appleSource("network_cmds-741.100.2"),
		build: func(b *builder, directory, root string) error {
			err := b.networkHeaders(directory)
			if err == nil {
				err = b.patchNetworkTool(directory, "network_cmds")
			}
			if err != nil {
				return err
			}
			// The guest uid can be zero even though iOS only permits datagram ICMP.
			// Use the unprivileged ping paths and omit traceroute, which requires raw sockets.
			return b.xcode(directory, root, "network_cmds", []string{"arp", "ifconfig", "netstat", "ping", "ping6", "route"},
				"HEADER_SEARCH_PATHS=$(inherited) $(SRCROOT)/include", "OTHER_CFLAGS=$(inherited) -DPRIVATE",
				"OTHER_LDFLAGS=$(inherited) -Wl,-dead_strip_dylibs")
		},
		ship: []string{"sbin/*", "usr/sbin/*"},
	},
	{
		name:   "netcat",
		source: appleSource("netcat-56"),
		build: func(b *builder, directory, root string) error {
			err := b.networkHeaders(directory)
			if err == nil {
				err = b.patchNetworkTool(directory, "netcat")
			}
			if err != nil {
				return err
			}
			return b.xcode(directory, root, "netcat", []string{"nc"},
				"HEADER_SEARCH_PATHS=$(inherited) $(SRCROOT)/include",
				"OTHER_CFLAGS=$(inherited) -DPRIVATE -DALIGNBYTES=_ALIGNBYTES -DALIGN=_ALIGN",
				"OTHER_LDFLAGS=$(inherited) -Wl,-dead_strip_dylibs")
		},
		ship: []string{"usr/bin/nc"},
	},
	{
		name:   "bind9",
		source: appleSource("bind9-65"),
		build: func(b *builder, directory, root string) error {
			directory = filepath.Join(directory, "bind9")
			err := b.patchNetworkTool(directory, "bind9")
			if err == nil {
				err = b.configure(directory, "--prefix=/usr", "--sysconfdir=/private/etc", "--localstatedir=/private/var",
					"--enable-atomic=no", "--with-openssl=no", "--without-gssapi", "--enable-symtable=none", "--with-libxml2=no",
					"CFLAGS="+strings.Join(b.cflags, " ")+" -std=gnu89", "LDFLAGS="+b.ldflags("-lresolv"))
			}
			if err == nil {
				err = b.make(directory, "-C", "lib")
			}
			if err != nil {
				return err
			}
			return b.make(directory, "-C", "bin/dig", "install", "DESTDIR="+root)
		},
		ship: []string{"usr/bin/dig", "usr/bin/host", "usr/bin/nslookup"},
	},
	{
		name:   "ioreg",
		source: appleSource("IOKitTools-125"),
		extra:  []source{ioKitUserSource},
		build: func(b *builder, directory, root string) error {
			user, err := b.sourcePath(ioKitUserSource)
			if err != nil {
				return err
			}
			xnu, err := b.sourcePath(xnuSource)
			if err != nil {
				return err
			}
			err = copyFiles(directory, map[string]string{
				filepath.Join(user, "IOKitLibPrivate.h"):             "include/IOKit/IOKitLibPrivate.h",
				filepath.Join(xnu, "iokit/IOKit/IOKitKeysPrivate.h"): "include/IOKit/IOKitKeysPrivate.h",
			})
			if err != nil {
				return err
			}
			return b.xcode(directory, root, "IOKitTools", []string{"ioreg"}, "HEADER_SEARCH_PATHS=$(inherited) $(SRCROOT)/include")
		},
		ship: []string{"usr/sbin/ioreg"},
	},
	{
		name:   "scutil",
		source: appleSource("configd-888.60.2"),
		build: func(b *builder, directory, root string) error {
			err := b.patchNetworkTool(directory, "scutil")
			if err == nil {
				err = os.Mkdir(filepath.Join(directory, "include"), 0o755)
			}
			if err == nil {
				err = os.Symlink("../SystemConfiguration.fproj", filepath.Join(directory, "include/SystemConfiguration"))
			}
			output := filepath.Join(root, "usr/sbin/scutil")
			if err == nil {
				err = os.MkdirAll(filepath.Dir(output), 0o755)
			}
			if err != nil {
				return err
			}
			// SystemConfiguration talks directly to the device's configd.
			return b.command(directory, nil, b.cc, append(slices.Clone(b.cflags),
				"-DSCUTIL_READ_ONLY=1", "-Wno-deprecated-declarations", "-idirafter", "include",
				"-ISystemConfiguration.fproj", "-Inwi", "-Idnsinfo", "-IPlugins/common",
				"Plugins/common/IPMonitorControlPrefs.c", "Plugins/common/InterfaceNamerControlPrefs.c",
				"scutil.tproj/cache.c", "scutil.tproj/commands.c", "scutil.tproj/dictionary.c",
				"scutil.tproj/nc.c", "scutil.tproj/notifications.c", "scutil.tproj/prefs.c",
				"scutil.tproj/scutil.c", "scutil.tproj/session.c", "scutil.tproj/tests.c",
				"-Wl,-dead_strip", "-ledit", "-framework", "CoreFoundation", "-framework", "SystemConfiguration", "-o", output)...)
		},
		ship: []string{"usr/sbin/scutil"},
	},
	{
		name:   "lsof",
		source: appleSource("lsof-76"),
		build: func(b *builder, directory, root string) error {
			directory = filepath.Join(directory, "lsof")
			xnu, err := b.sourcePath(xnuSource)
			if err != nil {
				return err
			}
			err = tool.CopyFile(filepath.Join(xnu, "bsd/sys/vsock_private.h"), filepath.Join(directory, "include/sys/vsock_private.h"), 0o644)
			if err == nil {
				err = edit(filepath.Join(directory, "dialects/darwin/libproc/machine.h"), "#define\tHASKERNIDCK\t1", "")
			}
			if err == nil {
				err = edit(filepath.Join(directory, "Configure"), "#include <time.h>\nmain(){", "#include <time.h>\nint main(){")
			}
			if err == nil {
				err = b.command(directory, []string{"LSOF_INCLUDE=" + filepath.Join(b.sdk, "usr/include"), "LSOF_VSTR=21.0"},
					"sh", "Configure", "-n", "darwin")
			}
			if err == nil {
				err = edit(filepath.Join(directory, "Makefile"), " dchannel.o dnexus.o", "")
			}
			if err == nil {
				err = b.make(directory, "version.h")
			}
			if err == nil {
				err = b.command(directory, nil, "sed", "-i", "", "/LSOF_VERSION/! { /LSOF_CINFO/!s/\".*\"/\"\"/; }", "version.h")
			}
			if err == nil {
				err = b.make(directory, "-o", "version.h", "CFGF=-DHASIPv6 -DHASUTMPX -DHAS_STRFTIME -DDARWINV=2100",
					"CFGL=-L./lib -llsof", "DINC=-I"+filepath.Join(directory, "include"),
					"DEBUG="+strings.Join(b.cflags, " ")+" -Wno-deprecated-non-prototype")
			}
			if err != nil {
				return err
			}
			return tool.CopyFile(filepath.Join(directory, "lsof"), filepath.Join(root, "usr/sbin/lsof"), 0o755)
		},
		ship: []string{"usr/sbin/lsof"},
	},
}

func (b *builder) patchNetworkTool(directory, name string) error {
	patch, err := networkPatches.ReadFile("source/network/" + name + ".patch")
	if err == nil {
		err = os.WriteFile(filepath.Join(directory, "port.patch"), patch, 0o644)
	}
	if err != nil {
		return err
	}
	return b.command(directory, nil, "patch", "-p1", "-i", "port.patch")
}

func (b *builder) networkHeaders(directory string) error {
	xnu, err := b.sourcePath(xnuSource)
	if err != nil {
		return err
	}
	include := filepath.Join(directory, "include")
	if err = os.MkdirAll(filepath.Join(include, "sys"), 0o755); err != nil {
		return err
	}
	for _, path := range []string{
		"net", "netinet", "netinet6", "netkey",
		"sys/event.h", "sys/event_private.h", "sys/kern_control.h", "sys/kern_control_private.h",
		"sys/kern_event.h", "sys/kern_event_private.h", "sys/mbuf.h", "sys/socket.h", "sys/socket_private.h",
		"sys/socketvar.h", "sys/sockio.h", "sys/sockio_private.h", "sys/sys_domain.h", "sys/sys_domain_private.h",
		"sys/unpcb.h", "sys/vsock_private.h",
	} {
		err = os.Symlink(filepath.Join(xnu, "bsd", path), filepath.Join(include, path))
		if err != nil {
			return err
		}
	}
	return nil
}
