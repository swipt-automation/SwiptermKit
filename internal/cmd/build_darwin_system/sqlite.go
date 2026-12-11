package main

import (
	"os"
	"path/filepath"
	"slices"
)

// SQLite, built whole from upstream sources: its unix VFS makes the system calls of the guest, so every file it opens
// (databases, attached ones, journals, WAL and temporary files) is a file of the container, locked between guest
// processes as the container locks them, and the host's SQLite stays the app's own.

var sqliteSource = archiveSource("sqlite-autoconf-3540000", "https://sqlite.org/2026/sqlite-autoconf-3540000.tar.gz",
	"134ec0802dda5795816e25d25872d20b312cb3973438c49b30bc40b7705ea9ed")

// The options of macOS's SQLite, as its PRAGMA compile_options lists them, but for its encryption codec, SQL log and
// mutexes, which are Apple's own, and with plain malloc: the runtime's libSystem has no malloc zones.
var sqliteOptions = []string{
	"-DSQLITE_WITHOUT_ZONEMALLOC",
	"-DSQLITE_BUG_COMPATIBLE_20160819", "-DSQLITE_DEFAULT_AUTOVACUUM=1", "-DSQLITE_DEFAULT_CACHE_SIZE=2000",
	"-DSQLITE_DEFAULT_CKPTFULLFSYNC=1", "-DSQLITE_DEFAULT_FILE_FORMAT=4", "-DSQLITE_DEFAULT_JOURNAL_SIZE_LIMIT=32768",
	"-DSQLITE_DEFAULT_LOOKASIDE=1200,102", "-DSQLITE_DEFAULT_MEMSTATUS=0", "-DSQLITE_DEFAULT_MMAP_SIZE=0",
	"-DSQLITE_DEFAULT_PAGE_SIZE=4096", "-DSQLITE_DEFAULT_PCACHE_INITSZ=20", "-DSQLITE_DEFAULT_RECURSIVE_TRIGGERS=1",
	"-DSQLITE_DEFAULT_SECTOR_SIZE=4096", "-DSQLITE_DEFAULT_SYNCHRONOUS=2", "-DSQLITE_DEFAULT_WAL_AUTOCHECKPOINT=1000",
	"-DSQLITE_DEFAULT_WAL_SYNCHRONOUS=1", "-DSQLITE_DEFAULT_WORKER_THREADS=0", "-DSQLITE_DIRECT_OVERFLOW_READ",
	"-DSQLITE_DQS=3", "-DSQLITE_ENABLE_API_ARMOR", "-DSQLITE_ENABLE_BYTECODE_VTAB", "-DSQLITE_ENABLE_CARRAY",
	"-DSQLITE_ENABLE_COLUMN_METADATA", "-DSQLITE_ENABLE_DBPAGE_VTAB", "-DSQLITE_ENABLE_DBSTAT_VTAB",
	"-DSQLITE_ENABLE_EXPLAIN_COMMENTS", "-DSQLITE_ENABLE_FTS3", "-DSQLITE_ENABLE_FTS3_PARENTHESIS",
	"-DSQLITE_ENABLE_FTS3_TOKENIZER", "-DSQLITE_ENABLE_FTS4", "-DSQLITE_ENABLE_FTS5", "-DSQLITE_ENABLE_LOCKING_STYLE=1",
	"-DSQLITE_ENABLE_MATH_FUNCTIONS", "-DSQLITE_ENABLE_NORMALIZE", "-DSQLITE_ENABLE_PERCENTILE",
	"-DSQLITE_ENABLE_PREUPDATE_HOOK", "-DSQLITE_ENABLE_RTREE", "-DSQLITE_ENABLE_SESSION", "-DSQLITE_ENABLE_SETLK_TIMEOUT",
	"-DSQLITE_ENABLE_SNAPSHOT", "-DSQLITE_ENABLE_STMT_SCANSTATUS", "-DSQLITE_ENABLE_UNKNOWN_SQL_FUNCTION",
	"-DSQLITE_ENABLE_UPDATE_DELETE_LIMIT", "-DSQLITE_MALLOC_SOFT_LIMIT=1024", "-DSQLITE_MAX_ATTACHED=10",
	"-DSQLITE_MAX_COLUMN=2000", "-DSQLITE_MAX_COMPOUND_SELECT=500", "-DSQLITE_MAX_DEFAULT_PAGE_SIZE=8192",
	"-DSQLITE_MAX_EXPR_DEPTH=1000", "-DSQLITE_MAX_FUNCTION_ARG=127", "-DSQLITE_MAX_LENGTH=2147483645",
	"-DSQLITE_MAX_LIKE_PATTERN_LENGTH=50000", "-DSQLITE_MAX_MMAP_SIZE=1073741824", "-DSQLITE_MAX_PAGE_COUNT=1073741823",
	"-DSQLITE_MAX_PAGE_SIZE=65536", "-DSQLITE_MAX_SQL_LENGTH=1000000000", "-DSQLITE_MAX_TRIGGER_DEPTH=1000",
	"-DSQLITE_MAX_VARIABLE_NUMBER=500000", "-DSQLITE_MAX_VDBE_OP=250000000", "-DSQLITE_MAX_WORKER_THREADS=8",
	"-DSQLITE_OMIT_AUTORESET", "-DSQLITE_OMIT_LOAD_EXTENSION", "-DSQLITE_STMTJRNL_SPILL=131072",
	"-DSQLITE_SYSTEM_MALLOC", "-DSQLITE_TEMP_STORE=1", "-DSQLITE_THREADSAFE=2", "-DSQLITE_USE_URI=1",
}

// Exports of macOS's SQLite that are Apple's own and that its headers do not declare: its private interface, the
// encryption codec, the block callbacks and the intarray, carray and csv extensions.
var sqliteAbsent = []string{
	"__sqlite3_apple_archive", "__sqlite3_apple_archive_type", "__sqlite3_apple_unarchive", "__sqlite3_db_clone",
	"__sqlite3_db_copy", "__sqlite3_db_copy_compact", "__sqlite3_db_truncate", "__sqlite3_integrity_check",
	"__sqlite3_lockstate", "__sqlite3_maintain_load_factor", "__sqlite3_purgeEligiblePagerCacheMemory",
	"__sqlite3_system_busy_handler", "__sqlite_auto_profile", "__sqlite_auto_trace", "_sqlite3_activate_see",
	"_sqlite3_key", "_sqlite3_key_v2", "_sqlite3_key_v3", "_sqlite3_rekey", "_sqlite3_rekey_v2", "_sqlite3_rekey_v3",
	"_sqlite3_bind_blob_b", "_sqlite3_bind_text_b", "_sqlite3_exec_b", "_sqlite3_intarray_bind",
	"_sqlite3_intarray_create", "_sqlite3_carray_init", "_sqlite3_csv_init",
}

func (b *builder) buildSQLite(directory string, root string) error {
	const installName = "/usr/lib/libsqlite3.dylib"
	stub, err := os.ReadFile(sdkStub(b.sdk, installName))
	if err != nil {
		return err
	}
	library := filepath.Join(root, installName)
	err = os.MkdirAll(filepath.Dir(library), 0o755)
	if err != nil {
		return err
	}
	exports := filepath.Join(directory, "sqlite3.exp")
	known, err := b.macosExports(installName)
	if err != nil {
		return err
	}
	err = exportList(known, sqliteAbsent, exports)
	if err != nil {
		return err
	}
	err = b.command(directory, nil, b.cc, slices.Concat(b.cflags, tbdVersions(stub), sqliteOptions, []string{
		"-dynamiclib", "-install_name", installName, "-Wl,-exported_symbols_list," + exports, "-o", library, "sqlite3.c",
	})...)
	if err != nil {
		return err
	}
	return checkExports(library, known, sqliteAbsent)
}
