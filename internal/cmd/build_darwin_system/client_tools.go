package main

import (
	_ "embed"
	"os"
	"path/filepath"
	"slices"
)

//go:embed source/uuidgen.c
var uuidgenSource []byte

var clientTools = []pkg{
	systemUtility("uuidgen", uuidgenSource),
	{
		name:   "bc",
		source: appleSource("bc-35"),
		build: func(b *builder, directory, root string) error {
			err := b.xcode(directory, root, "bc", []string{"bc"})
			if err != nil {
				return err
			}
			return hardlink(root, "usr/bin/bc", "usr/bin/dc")
		},
		ship: []string{"usr/bin/bc", "usr/bin/dc"},
	},
	{
		name:   "sqlite3",
		source: gitSource("sqlite-3.54.0", "https://github.com/sqlite/sqlite.git", "version-3.54.0"),
		build: func(b *builder, directory, root string) error {
			// UPDATE and DELETE with LIMIT require a parser generated with this option.
			err := b.configure(directory, "--disable-tcl", "--update-limit")
			if err == nil {
				err = b.make(directory, "sqlite3.c", "shell.c")
			}
			if err != nil {
				return err
			}
			target := filepath.Join(root, "usr/bin/sqlite3")
			if err := os.MkdirAll(filepath.Dir(target), 0o755); err != nil {
				return err
			}
			return b.command(directory, nil, b.cc, slices.Concat(b.cflags, []string{
				"-DHAVE_EDITLINE", "-DHAVE_ISNAN", "-DSQLITE_BUG_COMPATIBLE_20160819", "-DSQLITE_DQS=3",
				"-DSQLITE_ENABLE_LOCKING_STYLE=1", "-DSQLITE_MAX_MMAP_SIZE=1073741824", "-DSQLITE_STMTJRNL_SPILL=131072",
				"-DSQLITE_DEFAULT_LOOKASIDE=1200,102", "-DSQLITE_HAVE_ZLIB", "-DSQLITE_WITHOUT_ZONEMALLOC", "-DSQLITE_OMIT_LOAD_EXTENSION",
				"-DSQLITE_THREADSAFE=2", "-DSQLITE_USE_URI=1", "-DSQLITE_DEFAULT_AUTOVACUUM=1", "-DSQLITE_DEFAULT_CACHE_SIZE=2000",
				"-DSQLITE_DEFAULT_CKPTFULLFSYNC=1", "-DSQLITE_DEFAULT_JOURNAL_SIZE_LIMIT=32768", "-DSQLITE_DEFAULT_WAL_SYNCHRONOUS=1",
				"-DSQLITE_DEFAULT_MEMSTATUS=0", "-DSQLITE_OMIT_AUTORESET", "-DSQLITE_MAX_FUNCTION_ARG=127",
				"-DSQLITE_MAX_VARIABLE_NUMBER=500000", "-DSQLITE_MAX_LENGTH=2147483645", "-DSQLITE_MAX_PAGE_COUNT=1073741823",
				"-DSQLITE_ENABLE_API_ARMOR", "-DSQLITE_ENABLE_BYTECODE_VTAB", "-DSQLITE_ENABLE_CARRAY",
				"-DSQLITE_ENABLE_COLUMN_METADATA", "-DSQLITE_ENABLE_DBPAGE_VTAB", "-DSQLITE_ENABLE_DBSTAT_VTAB",
				"-DSQLITE_ENABLE_EXPLAIN_COMMENTS", "-DSQLITE_ENABLE_FTS3", "-DSQLITE_ENABLE_FTS3_PARENTHESIS",
				"-DSQLITE_ENABLE_FTS3_TOKENIZER", "-DSQLITE_ENABLE_FTS4", "-DSQLITE_ENABLE_FTS5",
				"-DSQLITE_ENABLE_MATH_FUNCTIONS", "-DSQLITE_ENABLE_NORMALIZE", "-DSQLITE_ENABLE_PERCENTILE",
				"-DSQLITE_ENABLE_PREUPDATE_HOOK", "-DSQLITE_ENABLE_RTREE", "-DSQLITE_ENABLE_SESSION", "-DSQLITE_ENABLE_SETLK_TIMEOUT",
				"-DSQLITE_ENABLE_SNAPSHOT", "-DSQLITE_ENABLE_STMT_SCANSTATUS", "-DSQLITE_ENABLE_UNKNOWN_SQL_FUNCTION",
				"-DSQLITE_ENABLE_UPDATE_DELETE_LIMIT", "shell.c", "sqlite3.c", "-ledit", "-lz", "-o", target,
			})...)
		},
		ship: []string{"usr/bin/sqlite3"},
	},
	{
		name:   "openssh",
		source: appleSource("OpenSSH-354.120.2"),
		build:  (*builder).buildOpenSSH,
		ship:   []string{"usr/bin/*", "usr/libexec/ssh-sk-helper", "usr/libexec/sftp-server", "private/etc/ssh/"},
	},
}

func (b *builder) buildOpenSSH(directory, root string) error {
	err := edit(filepath.Join(directory, "xcscripts/include.sh"), `-g "${INSTALL_GROUP}" -o "${INSTALL_OWNER}" `, "")
	if err == nil {
		err = b.command(directory, nil, "sed", "-E", "-i", "", "/^#define (ENABLE_PKCS11|GSSAPI|KRB5|USE_BSM_AUDIT|USE_PAM) /d", "openssh/config.h")
	}
	if err == nil {
		err = edit(filepath.Join(directory, "openssh/keychain.m"), "#import <Security/SecItemPriv.h>", "")
	}
	if err == nil {
		// The public SDK lacks the private Libinfo initializer for daemon(3).
		err = b.command(directory, nil, "sed", "-E", "-i", "", "/^#if(def)? __APPLE__$/,/^#endif$/d", "openssh/ssh.c")
	}
	if err == nil {
		err = b.xcode(directory, root, "OpenSSH", []string{"ssh", "scp", "sftp", "ssh-agent", "ssh-add", "ssh-keygen",
			"ssh-keyscan", "ssh-copy-id", "ssh-sk-helper", "sftp-server"},
			"AppleSshFeatures=__APPLE_DISPLAY_VAR__ __APPLE_KEYCHAIN__ __APPLE_NOHOSTAUTHPROXY__ USE_LIBEDIT HAVE_EVP_DIGESTSIGN HAVE_EVP_DIGESTVERIFY",
			"Libcrypto_include="+filepath.Join(b.deps, "include"),
			"OTHER_LDFLAGS=-framework Foundation -framework Security -ledit -lresolv -lz -Wl,-dead_strip_dylibs -L"+filepath.Join(b.deps, "lib")+" -lcrypto")
	}
	if err != nil {
		return err
	}
	return b.command(directory, []string{"DSTROOT=" + root, "SRCROOT=" + directory, "DERIVED_FILE_DIR=" + filepath.Join(directory, "config")},
		"/bin/zsh", "-eo", "pipefail", "-c", `xcscripts/make-config.zsh | tar -xjf - -C "$DSTROOT" private/etc/ssh/crypto private/etc/ssh/crypto.conf private/etc/ssh/ssh_config private/etc/ssh/ssh_config.d`)
}
