package main

import (
	"io/fs"
	"os"
	"path/filepath"
	"slices"
	"strings"

	"github.com/swipt-automation/SwiptermKit/internal/tool"
)

type pkg struct {
	name     string
	source   source
	extra    []source
	build    func(b *builder, directory string, root string) error
	wrappers bool
	// The installed paths that go into the system, as path.Match patterns over the installed tree; a pattern ending in
	// "/" takes the directory with everything below it, and a pattern starting with "!" drops matches of the earlier
	// ones. Files under private/ are defaults of the data volume and go into its template.
	ship []string
}

var packages = slices.Concat([]pkg{
	{
		name:   "file_cmds",
		source: appleSource("file_cmds-479"),
		build: func(b *builder, directory string, root string) error {
			project := filepath.Join(directory, "file_cmds.xcodeproj", "project.pbxproj")
			err := edit(project, "target = FC8A8BAC14B648EF001B97AD /* rm */;\n\t\t\ttargetProxy = FC8A8CCA14B65F92001B97AD",
				"target = FC8A8B2414B648E5001B97AD /* compress */;\n\t\t\ttargetProxy = FC8A8CCA14B65F92001B97AD")
			if err == nil {
				err = edit(project, "remoteGlobalIDString = FC8A8BAC14B648EF001B97AD;\n\t\t\tremoteInfo = rm;\n\t\t};\n\t\tFC8A8CD214B67BFD001B97AD",
					"remoteGlobalIDString = FC8A8B2414B648E5001B97AD;\n\t\t\tremoteInfo = compress;\n\t\t};\n\t\tFC8A8CD214B67BFD001B97AD")
			}
			if err != nil {
				return err
			}
			err = b.xcode(directory, root, "file_cmds", []string{
				"chflags", "chgrp", "chmod", "chown", "cksum", "compress", "cp", "dd", "df", "du", "gzip",
				"install", "link", "ln", "ls", "mkdir", "mkfifo", "mknod", "mv", "pathchk", "pax", "readlink",
				"rm", "rmdir", "shar", "stat", "sum", "touch", "truncate", "uncompress", "unlink", "xattr",
			})
			if err != nil {
				return err
			}
			// Xcode replaces the gzip inode when signing, after the project's link phase.
			return hardlink(root, "usr/bin/gzip", "usr/bin/gunzip", "usr/bin/gzcat", "usr/bin/zcat")
		},
		ship: []string{"bin/*", "sbin/*", "usr/bin/*", "usr/sbin/*"},
	},
	{
		name:   "shell_cmds",
		source: appleSource("shell_cmds-329"),
		build: func(b *builder, directory string, root string) error {
			err := b.xcode(directory, root, "shell_cmds", []string{
				"apply", "basename", "date", "dirname", "echo", "env", "expr", "false", "find", "getopt", "hexdump",
				"hostname", "id", "jot", "kill", "killall", "locate", "locate.bigram", "locate.code", "lockf", "logname", "mktemp", "nice", "nohup",
				"path_helper", "printenv", "printf", "pwd", "realpath", "renice", "script", "seq", "shlock", "sleep",
				"stdbuf", "tee", "test", "time", "true", "uname", "users", "w", "what", "whereis",
				"which", "who", "xargs", "yes",
			})
			if err != nil {
				return err
			}
			return b.script(directory, root, "xcodescripts/install-files.sh", "TARGET_NAME=All_OSX")
		},
		ship: []string{"bin/*", "usr/bin/*", "usr/libexec/path_helper", "usr/libexec/locate.*", "private/etc/locate.rc", "usr/share/man/man1/builtin.1"},
	},
	{
		name:   "text_cmds",
		source: appleSource("text_cmds-199"),
		build: func(b *builder, directory string, root string) error {
			err := edit(filepath.Join(directory, "text_cmds.xcodeproj", "project.pbxproj"), `"-lCrashReporterClient",`, "")
			if err != nil {
				return err
			}
			err = b.xcode(directory, root, "text_cmds", []string{
				"banner", "bintrans", "cat", "col", "colrm", "column", "comm", "csplit", "cut", "ed", "expand",
				"fmt", "fold", "grep", "head", "join", "jq", "lam", "look", "md5", "nl", "paste", "pr", "rev", "rs",
				"sed", "sort", "split", "tail", "tr", "ul", "unexpand", "uniq", "unvis", "vis", "wc",
			})
			if err == nil {
				err = b.script(directory, root, "xcodescripts/grep_variant_links.sh")
			}
			if err == nil {
				err = b.script(directory, root, "xcodescripts/md5_variant_links.sh")
			}
			if err != nil {
				return err
			}
			return hardlink(root, "usr/bin/bintrans", "usr/bin/base64", "usr/bin/uudecode", "usr/bin/uuencode", "usr/bin/b64decode", "usr/bin/b64encode")
		},
		ship: []string{"bin/*", "sbin/*", "usr/bin/*"},
	},
	{
		name:  "libsysmon",
		build: (*builder).buildSysmon,
		ship:  []string{"usr/lib/libsysmon.dylib"},
	},
	{
		name:   "adv_cmds",
		source: appleSource("adv_cmds-237"),
		build: func(b *builder, directory string, root string) error {
			err := b.xcode(directory, root, "adv_cmds", []string{"gencat", "last", "locale", "localedef", "pkill", "ps", "stty", "tabs", "tty", "whois"})
			if err != nil {
				return err
			}
			// The Desktop target's "Install ps(1)" phase, which installs ps setuid root.
			ps := filepath.Join(root, "bin", "ps")
			err = tool.CopyFile(filepath.Join(directory, ".sym", "Release", "ps"), ps, 0o755)
			if err == nil {
				err = os.Chmod(ps, 0o755|fs.ModeSetuid)
			}
			if err != nil {
				return err
			}
			return hardlink(root, "usr/bin/pkill", "usr/bin/pgrep")
		},
		ship: []string{"bin/ps", "bin/stty", "usr/bin/*"},
	},
	localePackage,
	{
		name:   "system_cmds",
		source: appleSource("system_cmds-1042.120.1"),
		build: func(b *builder, directory string, root string) error {
			return b.xcode(directory, root, "system_cmds", []string{
				"arch", "machine", "getconf", "hostinfo", "mkfile", "nologin", "pagesize", "sync", "sysctl", "vm_stat", "wait4path",
			})
		},
		ship: []string{"bin/sync", "bin/wait4path", "sbin/nologin", "usr/bin/*", "usr/sbin/mkfile", "usr/sbin/sysctl"},
	},
	{
		name:   "basic_cmds",
		source: appleSource("basic_cmds-70"),
		build: func(b *builder, directory string, root string) error {
			return b.xcode(directory, root, "basic_cmds", []string{"mesg", "write"})
		},
		ship: []string{"usr/bin/*"},
	},
	{
		name:   "misc_cmds",
		source: appleSource("misc_cmds-45"),
		build: func(b *builder, directory string, root string) error {
			return b.xcode(directory, root, "misc_cmds", []string{"cal", "leave", "ncal", "tsort", "units"})
		},
		ship: []string{"usr/bin/*", "usr/share/misc/units.lib"},
	},
	{
		name:   "patch_cmds",
		source: appleSource("patch_cmds-75"),
		build: func(b *builder, directory string, root string) error {
			return b.xcode(directory, root, "patch_cmds", []string{"cmp", "diff", "diff3", "diffstat", "patch", "sdiff"})
		},
		ship: []string{"usr/bin/*"},
	},
	{
		name:   "awk",
		source: appleSource("awk-40"),
		build: func(b *builder, directory string, root string) error {
			return b.xcode(directory, root, "awk", []string{"awk"})
		},
		ship: []string{"usr/bin/awk"},
	},
	{
		name:   "less",
		source: appleSource("less-50"),
		build: func(b *builder, directory string, root string) error {
			err := b.xcode(directory, root, "less", []string{"less", "lessecho", "lesskey"})
			if err != nil {
				return err
			}
			if err = hardlink(root, "usr/bin/less", "usr/bin/more"); err != nil {
				return err
			}
			return hardlink(root, "usr/share/man/man1/less.1", "usr/share/man/man1/more.1")
		},
		ship: []string{"usr/bin/*"},
	},
	{
		name:   "bash",
		source: appleSource("bash-144"),
		build: func(b *builder, directory string, root string) error {
			conftypes := filepath.Join(directory, "bash-3.2", "conftypes.h")
			err := edit(conftypes, "#  elif defined(__arm__)", "#  elif defined(__arm64__)\n#    define HOSTTYPE \"arm64\"\n#  elif defined(__arm__)")
			if err == nil {
				// One image serves every host release, so OSTYPE names no release.
				err = edit(conftypes, `#include "ostype.h"`, `#define OSTYPE "darwin"`)
			}
			if err != nil {
				return err
			}
			return b.xcode(directory, root, "bash", []string{"bash"})
		},
		ship: []string{"bin/bash", "private/etc/bashrc", "private/etc/profile"},
	},
	{
		name:   "zsh",
		source: appleSource("zsh-118"),
		build: func(b *builder, directory string, root string) error {
			source := filepath.Join(directory, "zsh")
			err := b.configure(source,
				"--prefix=/usr", "--bindir=/bin", "--with-tcsetpgrp", "--enable-multibyte", "--enable-unicode9",
				"--enable-max-function-depth=700", "--disable-dynamic", "--disable-gdbm", "--disable-pcre",
				"CPPFLAGS=-DUSE_GETCWD -isystem "+b.headers,
			)
			if err == nil {
				err = linkZshModules(filepath.Join(source, "config.modules"))
			}
			if err == nil {
				err = b.make(source, "prep")
			}
			if err == nil {
				err = b.make(source)
			}
			if err == nil {
				err = b.make(source, "install", "DESTDIR="+root)
			}
			if err == nil {
				err = remove(root, "bin/zsh-5.9", "usr/share/zsh/5.9/scripts/newuser")
			}
			if err != nil {
				return err
			}
			return copyFiles(root, map[string]string{
				filepath.Join(directory, "zprofile"): "private/etc/zprofile",
				filepath.Join(directory, "zshrc"):    "private/etc/zshrc",
			})
		},
		ship: []string{"bin/zsh", "usr/share/zsh/", "private/etc/zprofile", "private/etc/zshrc"},
	},
	{
		name:   "dash",
		source: archiveSource("dash-0.5.13.6", "http://gondor.apana.org.au/~herbert/dash/files/dash-0.5.13.6.tar.gz", "26aac476f476cef391c600cb064417d82a5465d8fc7c4fd56158c276e86538c1"),
		build: func(b *builder, directory string, root string) error {
			err := b.configure(directory, "--prefix=/usr", "--bindir=/bin")
			if err == nil {
				err = b.make(directory)
			}
			if err == nil {
				err = b.make(directory, "install", "DESTDIR="+root)
			}
			if err != nil {
				return err
			}
			err = os.WriteFile(filepath.Join(directory, "sh.c"), shSource, 0o644)
			if err != nil {
				return err
			}
			if err = b.compileTool(directory, root, "bin/sh", "sh.c"); err != nil {
				return err
			}
			return os.WriteFile(filepath.Join(root, "usr/share/man/man1/sh.1"), shManual, 0o644)
		},
		ship: []string{"bin/dash", "bin/sh"},
	},
	{
		name:   "bzip2",
		source: appleSource("bzip2-49"),
		build: func(b *builder, directory string, root string) error {
			return b.xcode(directory, root, "bzip2", []string{"libbz2.dylib", "bzip2", "bzip2recover", "Scripts and Documentation"})
		},
		ship: []string{"usr/bin/*", "usr/lib/libbz2*"},
	},
	{
		name:   "zlib",
		source: appleSource("zlib-100.120.1"),
		build: func(b *builder, directory string, root string) error {
			return b.xcode(directory, root, "zlib", []string{"libz"}, "GCC_PREPROCESSOR_DEFINITIONS=USE_MMAP")
		},
		ship: []string{"usr/lib/libz*"},
	},
	{
		name:   "libmd",
		source: libmdSource,
		build: func(b *builder, directory string, root string) error {
			return b.xcode(directory, root, "libmd", []string{"libmd"})
		},
		ship: []string{"usr/lib/libmd.dylib"},
	},
	{
		name:   "libxo",
		source: libxoSource,
		build: func(b *builder, directory string, root string) error {
			err := b.configure(directory, "--prefix=/usr", "--disable-gettext")
			if err != nil {
				return err
			}
			library := filepath.Join(root, "usr/lib/libxo.dylib")
			err = os.MkdirAll(filepath.Dir(library), 0o755)
			if err != nil {
				return err
			}
			return b.command(directory, nil, b.cc, append(slices.Clone(b.cflags),
				"-dynamiclib", "-install_name", "/usr/lib/libxo.dylib", "-compatibility_version", "1", "-current_version", "1",
				`-DXO_ENCODERDIR="/usr/lib/libxo/encoder"`, "-I.", "-isystem", b.headers,
				"libxo/libxo.c", "libxo/xo_encoder.c", "libxo/xo_syslog.c", "-lutil",
				"-o", library)...)
		},
		ship: []string{"usr/lib/libxo.dylib"},
	},
	{
		// macOS has the sbuf library of FreeBSD with an usbuf_ prefix, which iOS hosts before 17 lack.
		name:   "libsbuf",
		source: freebsdSource,
		build: func(b *builder, directory string, root string) error {
			include := filepath.Join(directory, "include")
			err := copyFiles(include, map[string]string{
				filepath.Join(b.sdk, "usr", "include", "usbuf.h"): "sys/sbuf.h",
				filepath.Join(directory, "sys", "sys", "ctype.h"): "sys/ctype.h",
			})
			if err != nil {
				return err
			}
			stub, err := os.ReadFile(sdkStub(b.sdk, "/usr/lib/libsbuf.dylib"))
			if err != nil {
				return err
			}
			library := filepath.Join(root, "usr", "lib", "libsbuf.dylib")
			err = os.MkdirAll(filepath.Dir(library), 0o755)
			if err != nil {
				return err
			}
			return b.command(directory, nil, b.cc, slices.Concat(b.cflags, tbdVersions(stub), []string{
				"-dynamiclib", "-install_name", "/usr/lib/libsbuf.dylib", "-Wl,-exported_symbol,_usbuf_*",
				"-I" + include, "-D__FBSDID(id)=",
				"-D__predict_false(e)=__builtin_expect((e), 0)", "-Droundup2(x, y)=(((x) + ((y) - 1)) & ~((y) - 1))",
				"-o", library, "sys/kern/subr_sbuf.c", "sys/kern/subr_prf.c",
			})...)
		},
		ship: []string{"usr/lib/libsbuf.dylib"},
	},
	{
		name:   "libarchive",
		source: archiveSource("libarchive-3.8.11", "https://github.com/libarchive/libarchive/releases/download/v3.8.11/libarchive-3.8.11.tar.xz", "a3dc0872b1b39da34dc18ef1b944f0f11ffd37425d70ae04be679279f1cf43d2"),
		build: func(b *builder, directory string, root string) error {
			err := b.configure(directory,
				"--prefix=/usr", "--disable-shared", "--enable-bsdtar=static", "--enable-bsdcpio=static",
				"--enable-bsdcat=static", "--disable-bsdunzip", "--without-openssl", "--without-nettle",
				"--without-mbedtls", "--without-lz4", "--without-zstd", "--without-xml2",
				// The liblzma of iOS hosts before 17 lacks the multithreaded encoder.
				"ac_cv_lzma_has_mt=no",
			)
			if err == nil {
				err = b.make(directory)
			}
			if err == nil {
				err = b.make(directory, "install", "DESTDIR="+root)
			}
			if err != nil {
				return err
			}
			err = os.Symlink("bsdtar", filepath.Join(root, "usr", "bin", "tar"))
			if err != nil {
				return err
			}
			return os.Symlink("bsdcpio", filepath.Join(root, "usr", "bin", "cpio"))
		},
		ship: []string{"usr/bin/bsdtar", "usr/bin/tar", "usr/bin/bsdcpio", "usr/bin/cpio"},
	},
	{
		name:   "libxar",
		source: appleSource("xar-503"),
		build: func(b *builder, directory string, root string) error {
			source := filepath.Join(directory, "xar")
			err := b.configure(source, "--prefix=/usr", "CPPFLAGS=-Ilib -isystem "+b.headers)
			if err == nil {
				err = b.make(source, "lib/libxar.1.dylib", "src/ixar")
			}
			if err != nil {
				return err
			}
			err = tool.CopyFile(filepath.Join(source, "lib/libxar.1.dylib"), filepath.Join(root, "usr/lib/libxar.1.dylib"), 0o755)
			if err != nil {
				return err
			}
			if err = tool.CopyFile(filepath.Join(source, "src/ixar"), filepath.Join(root, "usr/bin/xar"), 0o755); err != nil {
				return err
			}
			return copyFiles(root, map[string]string{filepath.Join(source, "src/xar.1"): "usr/share/man/man1/xar.1"})
		},
		ship: []string{"usr/lib/libxar.1.dylib", "usr/bin/xar"},
	},
	{
		name:   "ncurses",
		source: appleSource("ncurses-79"),
		build: func(b *builder, directory string, root string) error {
			source := filepath.Join(directory, "ncurses")
			err := edit(filepath.Join(source, "ncurses", "modules"), "@ base\n", "@ base\nnc_abi\tlib\t$(base)\t$(HEADER_DEPS)\n")
			if err == nil {
				err = b.configure(source,
					"--prefix=/usr", "--mandir=/usr/share/man", "--datarootdir=/usr/share", "--with-shared",
					"--without-normal", "--without-debug", "--disable-lib-suffixes", "--without-cxx-binding",
					"--without-cxx", "--without-ada", "--without-tests", "--enable-termcap", "--enable-widec",
					"--enable-ext-colors", "--disable-mixed-case", "--with-abi-version=5.4",
				)
			}
			if err == nil {
				err = b.command(directory, nil, "python3", "generate-syms.py")
			}
			if err == nil {
				err = b.make(source)
			}
			if err == nil {
				err = b.make(source, "install", "DESTDIR="+root)
			}
			if err != nil {
				return err
			}
			return remove(root,
				"usr/bin/ncurses5.4-config", "usr/bin/tabs", "usr/share/man/man1/tabs.1", "usr/lib/libform.5.4.dylib",
				"usr/lib/libform.dylib", "usr/lib/libmenu.5.4.dylib", "usr/lib/libmenu.dylib",
			)
		},
		ship: []string{"usr/bin/*", "usr/lib/*", "usr/share/terminfo/", "usr/share/tabset/"},
	},
	{
		name:   "libedit",
		source: appleSource("libedit-65"),
		build: func(b *builder, directory string, root string) error {
			return b.xcode(directory, root, "libedit", []string{"libedit"})
		},
		ship: []string{"usr/lib/libedit*"},
	},
	{
		name:   "zip",
		source: appleSource("zip-33"),
		build: func(b *builder, directory string, root string) error {
			unzip := filepath.Join(directory, "unzip", "unzip60")
			err := os.WriteFile(filepath.Join(unzip, "quarantine.h"), []byte(quarantineStub), 0o644)
			if err != nil {
				return err
			}
			// unix/Makefile has no .PHONY, and INSTALL satisfies the install target on case-insensitive file systems.
			err = os.Remove(filepath.Join(unzip, "INSTALL"))
			if err != nil {
				return err
			}
			flags := strings.Join(b.cflags, " ")
			prefix := "prefix=" + filepath.Join(root, "usr")
			manuals := "MANDIR=" + filepath.Join(root, "usr", "share", "man", "man1")
			err = b.command(unzip, nil, "make", "-f", "unix/Makefile", "macosx", "install",
				prefix, manuals, "CC="+b.cc, "LOC=-I"+unzip+" "+flags, "LD="+b.cc+" "+flags, "STRIP=true")
			if err != nil {
				return err
			}
			zip := filepath.Join(directory, "zip", "zip30")
			err = os.WriteFile(filepath.Join(zip, "flags"), nil, 0o644)
			if err != nil {
				return err
			}
			return b.command(zip, nil, "make", "-f", "unix/Makefile", "generic", "install",
				prefix, manuals, "CC="+b.cc, "LOCAL_ZIP=-DLARGE_FILE_SUPPORT "+flags, "BIND="+b.cc+" "+flags,
				"INSTALL_PROGRAM=install", "LFLAGS2=")
		},
		ship: []string{"usr/bin/*"},
	},
	{
		name:   "libressl",
		source: archiveSource("libressl-4.3.5", "https://cdn.openbsd.org/pub/OpenBSD/LibreSSL/libressl-4.3.5.tar.gz", "62d34978f5f78dbc639e3a8ebd9c9caac45f0965e03c6fb32896845c5e67dfb7"),
		extra:  []source{caSource},
		build: func(b *builder, directory string, root string) error {
			err := b.configure(directory, "--prefix=/usr", "--with-openssldir=/private/etc/ssl", "--disable-shared", "--disable-tests")
			if err == nil {
				err = b.make(directory)
			}
			if err == nil {
				err = b.make(directory, "install", "DESTDIR="+root)
			}
			if err == nil {
				err = b.exportDependencies(root)
			}
			if err != nil {
				return err
			}
			certificates, err := b.sourcePath(caSource)
			if err != nil {
				return err
			}
			return copyFiles(root, map[string]string{filepath.Join(certificates, filepath.Base(caSource.url)): "private/etc/ssl/cert.pem"})
		},
		// curl and Security.framework link the libraries statically.
		ship: []string{"usr/bin/openssl", "private/etc/ssl/cert.pem", "private/etc/ssl/certs/", "private/etc/ssl/*.cnf"},
	},
	libreSSL28Package(),
	{
		name:   "curl",
		source: appleSource("curl-166.0.0.0.1"),
		build: func(b *builder, directory string, root string) error {
			source := filepath.Join(directory, "curl")
			err := edit(filepath.Join(source, "configure"), `LDFLAGS="$LDFLAGS -framework CoreFoundation -framework CoreServices -framework SystemConfiguration"`, "")
			if err == nil {
				err = edit(filepath.Join(source, "lib", "curl_setup.h"), "#    define CURL_MACOS_CALL_COPYPROXIES 1", "")
			}
			if err == nil {
				err = b.configure(source,
					"--prefix=/usr", "--disable-static", "--with-openssl="+b.deps, "--with-ca-bundle=/etc/ssl/cert.pem",
					"--with-zlib", "--without-libpsl", "--without-brotli", "--without-zstd", "--without-nghttp2",
					"--without-libidn2", "--without-librtmp", "--without-gssapi", "--disable-ldap", "--disable-ldaps",
					"LDFLAGS="+b.ldflags("-Wl,-not_for_dyld_shared_cache"),
				)
			}
			if err == nil {
				err = b.make(source)
			}
			if err == nil {
				err = b.make(source, "install", "DESTDIR="+root)
			}
			if err == nil {
				err = b.exportDependencies(root)
			}
			return err
		},
		ship: []string{"usr/bin/curl", "usr/lib/libcurl*"},
	},
	{
		name:   "libffi",
		source: appleSource("libffi-40"),
		build: func(b *builder, directory string, root string) error {
			// The SDK no longer knows the iosmac platform name.
			err := edit(filepath.Join(directory, "darwin", "include", "ffi.h"), "iosmac(", "macCatalyst(")
			if err != nil {
				return err
			}
			return b.xcode(directory, root, "libffi", []string{"libffi"}, "RC_ProjectSourceVersion=40")
		},
		ship: []string{"usr/lib/libffi.dylib", "usr/lib/libffi-trampolines.dylib"},
	},
	{
		name:   "sudo",
		source: archiveSource("sudo-1.9.17p2", "https://www.sudo.ws/dist/sudo-1.9.17p2.tar.gz", "4a38a1ab3adb1199257edc2a7c4a2bd714665eb605b04368843b06dada2cfcfb"),
		build: func(b *builder, directory string, root string) error {
			// The runtime authenticates through getpwnam(3) and crypt(3), so sudo needs neither PAM nor BSD
			// authentication, and with the sudoers policy linked in it loads no plugin.
			err := b.configure(directory,
				"--prefix=/usr", "--sysconfdir=/private/etc", "--libexecdir=/usr/libexec",
				"--with-rundir=/private/var/run/sudo", "--with-vardir=/private/var/db/sudo",
				"--without-pam", "--without-bsdauth", "--without-sendmail", "--disable-root-mailer", "--with-env-editor",
				"--disable-shared", "--enable-static-sudoers", "--disable-intercept", "--disable-log-server",
				"--disable-log-client", "--disable-nls",
				// openpty(3) is declared in util.h, not in the FreeBSD libutil.h among the private headers; pipe2(2)
				// and dup3(2) are newer than the deployment target.
				"ac_cv_header_libutil_h=no", "ac_cv_func_pipe2=no", "ac_cv_func_dup3=no",
			)
			if err == nil {
				err = b.make(directory)
			}
			if err == nil {
				err = b.make(directory, "install", "DESTDIR="+root, "INSTALL_OWNER=")
			}
			return err
		},
		ship: []string{"usr/bin/sudo", "usr/bin/sudoedit", "usr/sbin/visudo"},
	},
	perlPackage,
	{
		name: "xcselect",
		build: func(b *builder, directory string, root string) error {
			source := filepath.Join(directory, "xcselect.c")
			err := os.WriteFile(source, xcselectSource, 0o644)
			if err != nil {
				return err
			}
			compile := func(path string, flags ...string) error {
				output := filepath.Join(root, path)
				err := os.MkdirAll(filepath.Dir(output), 0o755)
				if err != nil {
					return err
				}
				return b.command(directory, nil, b.cc, slices.Concat(b.cflags, flags, []string{
					"-std=c2x", "-Wall", "-Wextra", "-Werror", "-o", output, source,
				})...)
			}
			err = compile("usr/lib/libxcselect.dylib", "-DXCSELECT_LIBRARY", "-dynamiclib",
				"-install_name", "/usr/lib/libxcselect.dylib", "-compatibility_version", "1", "-current_version", "1")
			if err != nil {
				return err
			}
			err = compile("usr/bin/xcrun")
			if err != nil {
				return err
			}
			targets := []string{"usr/bin/xcode-select"}
			for _, name := range developerTools {
				targets = append(targets, "usr/bin/"+name)
			}
			return hardlink(root, "usr/bin/xcrun", targets...)
		},
		ship: []string{"usr/bin/*", "usr/lib/libxcselect.dylib"},
	},
	systemUtility("sandbox-exec", sandboxExecSource),
	accountTools,
	// Apple publishes no source of the current sw_vers; this one reads the system version as it does.
	systemUtility("sw_vers", swVersSource, "-framework", "CoreFoundation"),
	securityTool("codesign", "source/wrappers/Security/codesign_settings.h"),
	securityTool("derq", "source/codesign/tool.h", "source/codesign/tool.m"),
	securityFramework(),
	{name: "security", source: securitySource, build: (*builder).buildSecurityTool, ship: []string{"usr/bin/security"}},
	{
		name:   "libc++",
		source: libcxxSource,
		build:  (*builder).buildLibcxx,
		ship:   []string{"usr/lib/libc++.1.dylib"},
	},
	wrapperPackage("Foundation",
		wrapper{
			installName: "/System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation",
			source:      "CoreFoundation",
		},
		wrapper{
			installName: "/System/Library/Frameworks/Foundation.framework/Versions/C/Foundation",
			source:      "Foundation",
			cflags:      []string{"-Wno-unused-parameter"},
			ldflags: []string{
				"-framework", "CoreFoundation", "-lobjc",
				"-lxml2", "-lxslt", "-larchive",
				"-Wl,-alias,_OBJC_CLASS_$_SwiptermZipFileArchive,_OBJC_CLASS_$_NSZipFileArchive",
				"-Wl,-alias,_OBJC_METACLASS_$_SwiptermZipFileArchive,_OBJC_METACLASS_$_NSZipFileArchive",
				"-Wl,-alias,_OBJC_CLASS_$_SwiptermXMLNode,_OBJC_CLASS_$_NSXMLNode",
				"-Wl,-alias,_OBJC_METACLASS_$_SwiptermXMLNode,_OBJC_METACLASS_$_NSXMLNode",
				"-Wl,-alias,_OBJC_CLASS_$_SwiptermXMLElement,_OBJC_CLASS_$_NSXMLElement",
				"-Wl,-alias,_OBJC_METACLASS_$_SwiptermXMLElement,_OBJC_METACLASS_$_NSXMLElement",
				"-Wl,-alias,_OBJC_CLASS_$_SwiptermXMLDocument,_OBJC_CLASS_$_NSXMLDocument",
				"-Wl,-alias,_OBJC_METACLASS_$_SwiptermXMLDocument,_OBJC_METACLASS_$_NSXMLDocument",
				"-Wl,-alias,_OBJC_CLASS_$_SwiptermTask,_OBJC_CLASS_$_NSTask",
				"-Wl,-alias,_OBJC_METACLASS_$_SwiptermTask,_OBJC_METACLASS_$_NSTask",
				"-Wl,-alias,_OBJC_CLASS_$_SwiptermAppleEventDescriptor,_OBJC_CLASS_$_NSAppleEventDescriptor",
				"-Wl,-alias,_OBJC_METACLASS_$_SwiptermAppleEventDescriptor,_OBJC_METACLASS_$_NSAppleEventDescriptor",
				"-Wl,-alias,_OBJC_CLASS_$_SwiptermAppleEventManager,_OBJC_CLASS_$_NSAppleEventManager",
				"-Wl,-alias,_OBJC_METACLASS_$_SwiptermAppleEventManager,_OBJC_METACLASS_$_NSAppleEventManager",
				"-Wl,-alias,_OBJC_CLASS_$_SwiptermDistributedLock,_OBJC_CLASS_$_NSDistributedLock",
				"-Wl,-alias,_OBJC_METACLASS_$_SwiptermDistributedLock,_OBJC_METACLASS_$_NSDistributedLock",
				"-Wl,-alias,_OBJC_CLASS_$_SwiptermDistributedNotificationCenter,_OBJC_CLASS_$_NSDistributedNotificationCenter",
				"-Wl,-alias,_OBJC_METACLASS_$_SwiptermDistributedNotificationCenter,_OBJC_METACLASS_$_NSDistributedNotificationCenter",
			},
			// Hosts before the Swift overlay of Foundation moved into Foundation.framework have it here.
			hosts: []string{"/usr/lib/swift/libswiftFoundation.dylib"},
		},
		// Guests that import the Swift overlay from its own library reach the Foundation of the container through it.
		wrapper{
			installName: "/usr/lib/swift/libswiftFoundation.dylib",
			reexports:   []string{"System/Library/Frameworks/Foundation.framework/Versions/C/Foundation"},
		},
	),
	wrapperPackage("AppKit",
		wrapper{
			installName: "/System/Library/PrivateFrameworks/UIFoundation.framework/Versions/A/UIFoundation",
			source:      "UIFoundation",
			from:        "/System/Library/PrivateFrameworks/UIFoundation.framework/Versions/A/UIFoundation",
			ldflags:     []string{"-framework", "Foundation", "-lobjc"},
		},
		wrapper{
			installName: "/System/Library/PrivateFrameworks/CollectionViewCore.framework/Versions/A/CollectionViewCore",
			from:        "/System/Library/Frameworks/UIKit.framework/UIKit",
		},
		wrapper{
			installName: "/System/Library/Frameworks/AppKit.framework/Versions/C/AppKit",
			source:      "AppKit",
			standalone:  true,
			reexports: []string{
				"/System/Library/PrivateFrameworks/UIFoundation.framework/Versions/A/UIFoundation",
				"/System/Library/PrivateFrameworks/CollectionViewCore.framework/Versions/A/CollectionViewCore",
			},
			cflags: []string{"-Wno-unused-parameter"},
			ldflags: []string{
				"-Wl,-reexport_framework,Foundation", "-Wl,-reexport_framework,ApplicationServices",
				"-framework", "CoreFoundation", "-framework", "CoreGraphics", "-framework", "ImageIO",
				"-framework", "CoreServices", "-lobjc", "UIKit.tbd", "-Wl,-reexported_symbols_list,UIKit.exp",
			},
		},
		wrapper{
			installName: "/System/Library/Frameworks/Quartz.framework/Versions/A/Frameworks/ImageKit.framework/Versions/A/ImageKit",
			source:      "ImageKit",
			standalone:  true,
			ldflags:     []string{"-framework", "AppKit", "-framework", "Foundation", "-lobjc"},
		},
	),
	wrapperPackage("CoreGraphics", wrapper{
		installName: "/System/Library/Frameworks/CoreGraphics.framework/Versions/A/CoreGraphics",
		hosts:       []string{"/usr/lib/swift/libswiftCoreGraphics.dylib"},
	}),
	wrapperPackage("CoreML", wrapper{
		installName: "/System/Library/Frameworks/CoreML.framework/Versions/A/CoreML",
		hosts:       []string{"/usr/lib/swift/libswiftCoreML.dylib"},
	}),
	wrapperPackage("Metal", wrapper{
		installName: "/System/Library/Frameworks/Metal.framework/Versions/A/Metal",
		source: "Metal",
		ldflags: []string{"-framework", "Foundation", "-lobjc"},
	}),
	wrapperPackage("TCC", wrapper{
		installName: "/System/Library/PrivateFrameworks/TCC.framework/Versions/A/TCC",
		source:      "TCC",
		ldflags:     []string{"-framework", "CoreFoundation"},
	}),
	wrapperPackage("SecurityFoundation", wrapper{
		installName: "/System/Library/Frameworks/SecurityFoundation.framework/Versions/A/SecurityFoundation",
		source:      "SecurityFoundation",
		standalone:  true,
		ldflags: []string{
			"-Wl,-reexport_framework,Security", "-framework", "Foundation", "-framework", "CoreFoundation", "-lobjc",
			"-Wl,-alias,_OBJC_CLASS_$_SwiptermCertificateData,_OBJC_CLASS_$_SFCertificateData",
			"-Wl,-alias,_OBJC_METACLASS_$_SwiptermCertificateData,_OBJC_METACLASS_$_SFCertificateData",
		},
	}),
	wrapperPackage("CrashReporterSupport", wrapper{
		installName: "/System/Library/PrivateFrameworks/CrashReporterSupport.framework/Versions/A/CrashReporterSupport",
		source:      "CrashReporterSupport",
		ldflags:     []string{"-framework", "Foundation", "-lobjc"},
	}),
	wrapperPackage("SystemConfiguration", wrapper{
		installName: "/System/Library/Frameworks/SystemConfiguration.framework/Versions/A/SystemConfiguration",
		source:      "SystemConfiguration",
		ldflags:     []string{"-framework", "CoreFoundation"},
	}),
	wrapperPackage("AppServerSupport", wrapper{
		installName: "/System/Library/PrivateFrameworks/AppServerSupport.framework/Versions/A/AppServerSupport",
		source:      "AppServerSupport",
		ldflags: []string{
			"-framework", "Foundation", "-lobjc",
			"-Wl,-alias,_OBJC_CLASS_$_SwiptermLaunchdDomain,_OBJC_CLASS_$_OSLaunchdDomain",
			"-Wl,-alias,_OBJC_METACLASS_$_SwiptermLaunchdDomain,_OBJC_METACLASS_$_OSLaunchdDomain",
			"-Wl,-alias,_OBJC_CLASS_$_SwiptermLaunchdJob,_OBJC_CLASS_$_OSLaunchdJob",
			"-Wl,-alias,_OBJC_METACLASS_$_SwiptermLaunchdJob,_OBJC_METACLASS_$_OSLaunchdJob",
		},
	}),
	wrapperPackage("libcryptex", wrapper{
		installName: "/usr/lib/libcryptex.dylib",
		source:      "libcryptex",
		standalone:  true,
		ldflags:     []string{"-framework", "Foundation", "-lobjc"},
	}),
	wrapperPackage("IconServices", wrapper{
		installName: "/System/Library/PrivateFrameworks/IconServices.framework/Versions/A/IconServices",
		source:      "IconServices",
		ldflags:     []string{"-framework", "Foundation", "-framework", "CoreGraphics", "-framework", "ImageIO", "-lobjc"},
	}),
	wrapperPackage("MobileAsset", wrapper{
		installName: "/System/Library/PrivateFrameworks/MobileAsset.framework/Versions/A/MobileAsset",
		source:      "MobileAsset",
		ldflags: []string{
			"-framework", "Foundation", "-lobjc",
			"-Wl,-alias,_OBJC_CLASS_$_SwiptermAsset,_OBJC_CLASS_$_MAAsset",
			"-Wl,-alias,_OBJC_METACLASS_$_SwiptermAsset,_OBJC_METACLASS_$_MAAsset",
			"-Wl,-alias,_OBJC_CLASS_$_SwiptermAssetQuery,_OBJC_CLASS_$_MAAssetQuery",
			"-Wl,-alias,_OBJC_METACLASS_$_SwiptermAssetQuery,_OBJC_METACLASS_$_MAAssetQuery",
		},
	}),
	wrapperPackage("DiskImages2", wrapper{
		installName: "/System/Library/PrivateFrameworks/DiskImages2.framework/Versions/A/DiskImages2",
		source:      "DiskImages2",
		ldflags: []string{
			"-framework", "Foundation", "-lobjc",
			"-Wl,-alias,_OBJC_CLASS_$_SwiptermAttachedDeviceInfo,_OBJC_CLASS_$_DIAttachedDeviceInfo",
			"-Wl,-alias,_OBJC_METACLASS_$_SwiptermAttachedDeviceInfo,_OBJC_METACLASS_$_DIAttachedDeviceInfo",
		},
	}),
	wrapperPackage("DiskManagement", wrapper{
		installName: "/System/Library/PrivateFrameworks/DiskManagement.framework/Versions/A/DiskManagement",
		source:      "DiskManagement",
		standalone:  true,
		ldflags:     []string{"-framework", "DiskArbitration", "-framework", "Security", "-framework", "Foundation", "-lobjc"},
	}),
	wrapperPackage("DiskArbitration", wrapper{
		installName: "/System/Library/Frameworks/DiskArbitration.framework/Versions/A/DiskArbitration",
		source:      "DiskArbitration",
		standalone:  true,
		ldflags:     []string{"-framework", "CoreFoundation", "-framework", "Foundation", "-lobjc"},
	}),
	wrapperPackage("ServiceManagement", wrapper{
		installName: "/System/Library/Frameworks/ServiceManagement.framework/Versions/A/ServiceManagement",
		source:      "ServiceManagement",
		standalone:  true,
		ldflags:     []string{"-framework", "CoreFoundation", "-framework", "Foundation", "-lobjc"},
	}),
	wrapperPackage("PackageKit", wrapper{
		installName: "/System/Library/PrivateFrameworks/PackageKit.framework/Versions/A/PackageKit",
		source:      "PackageKit",
		standalone:  true,
		ldflags:     []string{"-framework", "CoreFoundation", "-framework", "Foundation", "-lobjc", "-lz", "-lcompression"},
	}),
	coreServicesPackage(),
	wrapperPackage("OpenScripting", wrapper{
		installName: "/System/Library/Frameworks/Carbon.framework/Versions/A/Frameworks/OpenScripting.framework/Versions/A/OpenScripting",
		source:      "OpenScripting",
		standalone:  true,
		ldflags:     []string{"-framework", "CoreServices", "-framework", "Foundation", "-lobjc"},
	}),
	wrapperPackage("libsqlite3", wrapper{
		installName: "/usr/lib/libsqlite3.dylib",
		source:      "libsqlite3",
		ldflags:     []string{"-framework", "Foundation", "-lobjc"},
	}),
	wrapperPackage("GRDBInternal", wrapper{
		installName: "/System/Library/PrivateFrameworks/GRDBInternal.framework/Versions/A/GRDBInternal",
		source:      "GRDBInternal",
		ldflags:     []string{"-framework", "Foundation", "-lobjc", "-lswiftCore"},
	}),
	wrapperPackage("libswiftCore", wrapper{installName: "/usr/lib/swift/libswiftCore.dylib", source: "libswiftCore"}),
	{
		name:   "libxml2",
		source: libxml2Source,
		extra:  []source{libxsltSource, dyldSource, icuSource},
		build: func(b *builder, directory string, root string) error {
			return b.buildXML(directory, root)
		},
		ship: []string{"usr/lib/libxml2.2.dylib", "usr/lib/libxslt.1.dylib", "usr/lib/libexslt.0.dylib", "usr/bin/xmllint", "usr/bin/xmlcatalog", "usr/bin/xsltproc"},
	},
	{
		name:   "libswiftDarwin",
		source: swiftSource,
		build: func(b *builder, directory string, root string) error {
			return b.buildSwiftDarwin(directory, root)
		},
		ship: []string{"usr/lib/swift/libswiftDarwin.dylib"},
	},
	{
		name:   "libswiftSystem",
		source: swiftSystemSource,
		build: func(b *builder, directory string, root string) error {
			return b.buildSwiftSystem(directory, root)
		},
		ship: []string{"usr/lib/swift/libswiftSystem.dylib"},
	},
	{
		name:   "ArgumentParserInternal",
		source: gitSource("swift-argument-parser-1.5.1", "https://github.com/apple/swift-argument-parser.git", "1.5.1"),
		build: func(b *builder, directory string, root string) error {
			return b.buildArgumentParserInternal(directory, root)
		},
		ship: []string{"System/Library/PrivateFrameworks/ArgumentParserInternal.framework/"},
	},
	umbrellasPackage(),
}, unixTools, buildTools, archiveTools, plistTools, clientTools, networkTools, terminalTools, hostTools, directoryTools,
	iconTools, tiffTools, defaultsTools, registrationTools)

const quarantineStub = `#pragma once
typedef struct _qtn_file_s *qtn_file_t;
static inline qtn_file_t qtn_file_alloc(void) { return 0; }
static inline void qtn_file_free(qtn_file_t file) {}
static inline int qtn_file_init_with_fd(qtn_file_t file, int fd) { return -1; }
static inline int qtn_file_apply_to_fd(qtn_file_t file, int fd) { return 0; }
static inline int qtn_file_apply_to_path(qtn_file_t file, const char *path) { return 0; }
`

var caSource = archiveSource("cacert-2026-12-03", "https://curl.se/ca/cacert-2026-12-03.pem", "e356a5219f234da64b8589947e3a6f1ed9fc0906358c8d354d804bf3c0ff2f12")

func linkZshModules(path string) error {
	content, err := os.ReadFile(path)
	if err != nil {
		return err
	}
	lines := strings.Split(string(content), "\n")
	for index, line := range lines {
		if strings.HasPrefix(line, "name=zsh/db/gdbm ") || strings.HasPrefix(line, "name=zsh/pcre ") || !strings.Contains(line, " link=no ") {
			continue
		}
		line = strings.Replace(line, " link=no ", " link=static ", 1)
		_, modfile, _ := strings.Cut(line, " modfile=")
		modfile, _, _ = strings.Cut(modfile, " ")
		definition, err := os.ReadFile(filepath.Join(filepath.Dir(path), modfile))
		if err != nil {
			return err
		}
		if slices.Contains(strings.Split(string(definition), "\n"), "load=yes") {
			line = strings.Replace(line, " load=no", " load=yes", 1)
		}
		lines[index] = line
	}
	return os.WriteFile(path, []byte(strings.Join(lines, "\n")), 0o644)
}

func systemUtility(name string, source []byte, flags ...string) pkg {
	return pkg{
		name: name,
		build: func(b *builder, directory string, root string) error {
			path := filepath.Join(directory, name+".c")
			err := os.WriteFile(path, source, 0o644)
			if err != nil {
				return err
			}
			output := filepath.Join(root, "usr", "bin", name)
			err = os.MkdirAll(filepath.Dir(output), 0o755)
			if err != nil {
				return err
			}
			return b.command(directory, nil, b.cc, slices.Concat(b.cflags, []string{
				"-std=c2x", "-Wall", "-Wextra", "-Werror", "-o", output, path,
			}, flags)...)
		},
		ship: []string{"usr/bin/" + name},
	}
}
