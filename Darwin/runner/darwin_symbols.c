#include "darwin_internal.h"

#include <crt_externs.h>
#include <dlfcn.h>
#include <errno.h>
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

enum : size_t {
    MISSING_SLOTS = 65536,
    MISSING_SLOT_SIZE = 4096,
};

typedef struct {
    const char *library;
    const char *name;
    char *message;
    size_t length;
} missing_symbol;

static uintptr_t missing_base;
static missing_symbol *missing;
static _Atomic size_t missing_count;

uintptr_t darwin_missing_symbol(const char *library, const char *name, uint32_t minimum_version) {
    pthread_mutex_lock(&darwin_locks.missing);
    size_t index = 0;
    for (; index < missing_count; ++index) {
        if (strcmp(missing[index].name, name) == 0 && strcmp(missing[index].library, library) == 0) {
            break;
        }
    }
    if (index == MISSING_SLOTS) {
        darwin_log("dyld: too many unresolved imports\n");
        abort();
    }
    if (index == missing_count) {
        missing_symbol *slot = &missing[index];
        slot->library = strdup(library);
        slot->name = strdup(name);
        uint32_t provided = darwin_identity_current()->abi_version;
        int length;
        if (minimum_version > provided) {
            length = asprintf(&slot->message,
                              "dyld: symbol not provided: %s (from %s, imported by an image built for macOS %u.%u, "
                              "newer than the container's macOS %u.%u)\n",
                              name, library, minimum_version >> 16, minimum_version >> 8 & 0xFF, provided >> 16,
                              provided >> 8 & 0xFF);
        } else {
            length = asprintf(&slot->message, "dyld: symbol not provided: %s (from %s)\n", name, library);
        }
        if (length > 0) {
            slot->length = (size_t)length;
        }
        ++missing_count;
    }
    pthread_mutex_unlock(&darwin_locks.missing);
    return missing_base + index * MISSING_SLOT_SIZE;
}

static void *shim_swipterm_missing_symbol(const char *library, const char *name) {
    return (void *)darwin_missing_symbol(library, name, 0);
}
DARWIN_SHIM_AS(swipterm_missing_symbol, shim_swipterm_missing_symbol)

bool darwin_missing_symbol_range(uintptr_t address) {
    return (address - missing_base) / MISSING_SLOT_SIZE < missing_count;
}

[[noreturn]] void darwin_missing_symbol_trap(uintptr_t address) {
    missing_symbol *slot = &missing[(address - missing_base) / MISSING_SLOT_SIZE];
    write(STDERR_FILENO, slot->message, slot->length);
    _exit(127);
}

typedef struct {
    void *thunk;
    uint64_t key;
    uint64_t offset;
} tlv_descriptor;

void *darwin_tlv_address(void *descriptor) {
    tlv_descriptor *tlv = descriptor;
    uint8_t *block = pthread_getspecific(tlv->key);
    if (block == nullptr) {
        darwin_image *image = darwin_image_containing((uintptr_t)descriptor);
        block = calloc(1, image->tlv_size);
        memcpy(block, (const void *)(image->base + image->tlv_start), image->tlv_init_size);
        pthread_setspecific(tlv->key, block);
        for (uint32_t i = 0; i < image->section_count; ++i) {
            const struct section_64 *section = &image->sections[i];
            if ((section->flags & SECTION_TYPE) == S_THREAD_LOCAL_INIT_FUNCTION_POINTERS) {
                void (**functions)(void) = (void *)(image->base + (section->addr - image->vm_base));
                for (size_t j = 0; j < section->size / sizeof(*functions); ++j) {
                    functions[j]();
                }
            }
        }
    }
    return block + tlv->offset;
}

// MARK: - Symbol table

static darwin_shim *shims;
static size_t shim_count;

static const char *const allowed_libraries[] = {
    "libcommonCrypto.dylib", "libcompiler_rt.dylib", "libcorecrypto.dylib", "libdispatch.dylib", "libiconv.2.dylib",
    "libmacho.dylib", "libsystem_blocks.dylib", "libsystem_info.dylib", "libsystem_m.dylib", "libsystem_malloc.dylib",
    "libsystem_notify.dylib", "libsystem_platform.dylib", "libsystem_pthread.dylib", "libsystem_trace.dylib",
    "libunwind.dylib",
};

static const char *const allowed_prefixes[] = {
    "OBJC_CLASS_$_OS_", "OBJC_METACLASS_$_OS_", "__ulock_", "_dispatch_", "_os_activity", "_os_assert_", "_os_crash",
    "_os_fault_", "_os_log", "_os_signpost", "_os_trace", "_os_unfair_lock_", "_pthread_", "_xpc_bool_", "_xpc_error_",
    "_xpc_event_key_", "_xpc_type_", "acl_add_", "acl_clear_", "acl_copy_entry", "acl_create_entry", "acl_delete_entry",
    "acl_delete_flag_np", "acl_delete_perm", "acl_dup", "acl_free", "acl_from_text", "acl_get_", "acl_init",
    "acl_set_flagset_np", "acl_set_permset", "acl_set_qualifier", "acl_set_tag_type", "acl_to_text", "arc4random",
    "ato", "backtrace_", "bsearch", "clock_", "dispatch_", "ffs", "filesec_", "fls", "fnmatch", "heapsort", "imax",
    "is", "kdebug_", "kevent", "mach_", "malloc_", "mbr", "mbs", "mem", "mergesort", "nl_langinfo", "notify_",
    "os_activity", "os_log", "os_signpost", "os_trace", "os_transaction", "os_unfair_lock_", "os_variant_",
    "posix_spawnattr_", "pthread_", "qos_class_", "qsort", "radixsort", "regcomp", "regerror", "regexec", "regfree",
    "responsibility_spawnattrs_", "sem_", "semaphore_", "str", "thread_", "to", "uuid_", "vm_", "voucher_", "wcs",
    "wmem", "xpc_array_", "xpc_bool_", "xpc_copy", "xpc_data_", "xpc_date_", "xpc_dictionary_", "xpc_double_",
    "xpc_equal", "xpc_fd_", "xpc_get_type", "xpc_hash", "xpc_int64_", "xpc_null_", "xpc_release", "xpc_retain",
    "xpc_string_", "xpc_uint64_", "xpc_uuid_",
};

static const char *const allowed_names[] = {
    "DNSServiceCreateConnection", "SANDBOX_CHECK_NO_REPORT", "_Block_copy", "_Block_release", "_DefaultRuneLocale",
    "_Exit", "_NSGetArgc", "_NSGetArgv", "_NSGetEnviron", "_NSGetProgname", "___mb_cur_max", "__assert_rtn",
    "__chkstk_darwin", "__collate_lookup", "__cxa_atexit", "__cxa_finalize", "__cxa_thread_atexit",
    "__darwin_check_fd_set_overflow", "__error", "__istype", "__maskrune", "__mb_cur_max", "__srget",
    "__stack_chk_fail", "__stack_chk_guard", "__stderrp", "__stdinp", "__stdoutp", "__swbuf", "__tolower", "__toupper",
    "_copyenv", "_exit", "_longjmp", "_os_feature_enabled_impl", "_os_object_release", "_os_object_retain", "_res",
    "_setenvp", "_setjmp", "_tlv_atexit", "_unsetenvp", "_xpc_runtime_is_app_sandboxed", "a64l", "abort", "abs",
    "alarm", "aligned_alloc", "alphasort", "asctime", "asctime_r", "asprintf", "at_quick_exit", "atexit", "atexit_b",
    "backtrace", "basename", "basename_r", "bcmp", "bcopy", "btowc", "bzero", "cache_create", "cache_destroy",
    "cache_get", "cache_get_and_retain", "cache_get_info", "cache_hash_byte_string", "cache_release",
    "cache_release_value", "cache_remove", "cache_remove_all", "cache_retain", "cache_set_and_retain",
    "cache_set_count_hint", "calloc", "catclose", "catgets", "cfgetispeed", "cfgetospeed", "cfmakeraw", "cfsetispeed",
    "cfsetospeed", "cfsetspeed", "clearerr", "clock", "closedir", "closelog", "compat_mode", "connectx",
    "copyfile_state_alloc", "copyfile_state_free", "copyfile_state_get", "copyfile_state_set", "ctermid", "ctermid_r",
    "ctime", "ctime_r", "devname", "devname_r", "difftime", "dirfd", "dirname", "dirname_r", "disconnectx", "div",
    "dprintf", "drand48", "dup3", "duplocale", "endservent", "erand48", "err", "err_set_exit", "err_set_exit_b",
    "err_set_file", "errc", "errx", "exit", "fclose", "fdatasync", "fdclosedir", "fdopen", "fdopendir", "feof",
    "ferror", "fflagstostr", "fflush", "fgetc", "fgetln", "fgetpos", "fgets", "fgetwc", "fgetwln", "fgetws", "fileno",
    "flock", "flockfile", "fmemopen", "fmtcheck", "fpathconf", "fprintf", "fpurge", "fputc", "fputs", "fputwc",
    "fputws", "fread", "free", "freeaddrinfo", "freehostent", "freeifaddrs", "freelocale", "frexp", "frexpl", "fscanf",
    "fseek", "fseeko", "fsetpos", "fsync", "ftell", "ftello", "ftruncate", "ftrylockfile", "funlockfile", "funopen",
    "fwide", "fwprintf", "fwrite", "fwscanf", "gai_strerror", "getaddrinfo", "getattrlistbulk", "getbsize", "getc",
    "getc_unlocked", "getchar", "getchar_unlocked", "getdelim", "getdomainname", "getentropy", "getenv",
    "gethostbyaddr", "gethostbyname", "gethostid", "gethostuuid", "getifaddrs", "getiopolicy_np", "getipnodebyname",
    "getitimer", "getline", "getloadavg", "getmode", "getnameinfo", "getnetbyname", "getopt", "getopt_long",
    "getopt_long_only", "getpagesize", "getpass", "getpgrp", "getpid", "getprogname", "getprotobyname", "getrusage",
    "getservbyname", "getservbyport", "getservent", "getsubopt", "gettimeofday", "getumask", "getw", "getwc",
    "getwchar", "globfree", "gmtime", "gmtime_r", "grantpt", "host_info", "host_page_size", "host_processor_info",
    "host_statistics", "host_statistics64", "htonl", "iconv", "iconv_close", "iconv_open", "if_freenameindex",
    "if_indextoname", "if_nameindex", "if_nametoindex", "index", "inet_addr", "inet_aton", "inet_ntoa", "inet_ntop",
    "inet_pton", "initstate", "insque", "ioctl", "jrand48", "kqueue", "l64a", "labs", "ldexp", "ldiv", "lfind",
    "listen", "llabs", "lldiv", "localeconv", "localtime", "localtime_r", "lockf", "login_tty", "longjmp", "lrand48",
    "lsearch", "lseek", "macho_arch_name_for_cpu_type", "macho_arch_name_for_mach_header",
    "macho_cpu_type_for_arch_name", "madvise", "malloc", "mblen", "mbtowc", "minherit", "mktime", "mlock", "mlockall",
    "mmap", "modf", "mprotect", "mrand48", "msync", "munlock", "munlockall", "munmap", "nanosleep", "newlocale",
    "nextwctype", "nice", "nrand48", "ntohl", "open_memstream", "open_wmemstream", "openlog", "openpty", "optarg",
    "opterr", "optind", "optopt", "optreset", "os_fault_with_payload", "os_release", "os_retain", "pause", "perror",
    "pipe", "pipe2", "poll", "posix_madvise", "posix_memalign", "posix_openpt", "ppoll", "pread", "preadv", "printf",
    "processor_set_default", "processor_set_info", "processor_set_statistics", "pselect", "psignal", "ptsname",
    "ptsname_r", "putc", "putc_unlocked", "putchar", "putchar_unlocked", "putenv", "puts", "putw", "putwc", "putwchar",
    "pwrite", "pwritev", "querylocale", "quick_exit", "raise", "rand", "rand_r", "random", "read", "readpassphrase",
    "readv", "realloc", "reallocf", "recv", "remque", "rewind", "rewinddir", "rindex", "rpmatch", "scanf",
    "sched_yield", "seed48", "seekdir", "select", "send", "sendfile", "setbuf", "setbuffer", "setenv", "setiopolicy_np",
    "setitimer", "setjmp", "setlinebuf", "setlocale", "setlogmask", "setmode", "setpgrp", "setprogname", "setservent",
    "setsid", "setsockopt", "setstate", "setvbuf", "setvbuf_unlocked", "shutdown", "sigaddset", "sigaltstack",
    "sigblock", "sigdelset", "sigemptyset", "sigfillset", "sighold", "sigismember", "siglongjmp", "sigpause",
    "sigpending", "sigprocmask", "sigrelse", "sigsetjmp", "sigsetmask", "sigsuspend", "sigwait", "sl_add", "sl_find",
    "sl_init", "sleep", "snprintf", "sockatmark", "socket", "socketpair", "sprintf", "srand", "srand48", "srandom",
    "srandomdev", "sscanf", "stpcpy", "stpncpy", "suboptarg", "swab", "swprintf", "sync", "sys_cache_control",
    "sys_dcache_flush", "sys_icache_invalidate", "sys_siglist", "sys_signame",
    "sysdir_get_next_search_path_enumeration", "sysdir_start_search_path_enumeration", "syslog",
    "task_get_exception_ports", "task_info", "task_policy_set", "task_set_exception_ports", "task_swap_exception_ports",
    "task_threads", "tcdrain", "tcflow", "tcflush", "tcgetattr", "tcgetpgrp", "tcgetsid", "tcsendbreak", "tcsetattr",
    "tcsetpgrp", "tdelete", "telldir", "tfind", "time", "timegm", "timelocal", "times", "timespec_get", "timezone",
    "timingsafe_bcmp", "tsearch", "ttyname", "ttyname_r", "twalk", "tzname", "tzset", "ualarm", "ulimit", "umask",
    "ungetc", "ungetwc", "unlockpt", "unsetenv", "unvis", "uselocale", "usleep", "valloc", "vasprintf", "vdprintf",
    "verr", "verrc", "verrx", "vfprintf", "vfscanf", "vfwprintf", "vfwscanf", "vis", "vprintf", "vscanf", "vsnprintf",
    "vsprintf", "vsscanf", "vsyslog", "vwarn", "vwarnc", "vwarnx", "vwprintf", "vwscanf", "wait", "wait3", "wait4",
    "waitid", "waitpid", "warn", "warnc", "warnx", "wcrtomb", "wctob", "wctomb", "wctrans", "wctype", "wcwidth",
    "wprintf", "write", "writev", "wscanf",
};

static darwin_override *overrides;
static size_t override_count;

static int shim_compare(const void *left, const void *right) {
    return strcmp(((const darwin_shim *)left)->name, ((const darwin_shim *)right)->name);
}

static void shims_load(void) {
    unsigned long size = 0;
    const uint8_t *section = getsectiondata(&_mh_execute_header, "__DATA_CONST", "__darwin_shims", &size);
    shim_count = size / sizeof(darwin_shim);
    shims = malloc(size);
    memcpy(shims, section, size);
    qsort(shims, shim_count, sizeof(darwin_shim), shim_compare);
}

static bool darwin_shim_resolve(const char *name, uintptr_t *address) {
    darwin_shim key = {.name = name};
    const darwin_shim *found = bsearch(&key, shims, shim_count, sizeof(darwin_shim), shim_compare);
    if (found == nullptr) {
        return false;
    }

    *address = (uintptr_t)found->address;
    return true;
}

static int name_compare(const void *key, const void *entry) {
    return strcmp(key, *(const char *const *)entry);
}

static bool passthrough_allowed(const char *name, void *symbol) {
    size_t count = sizeof(allowed_names) / sizeof(*allowed_names);
    if (bsearch(name, allowed_names, count, sizeof(*allowed_names), name_compare)) {
        return true;
    }
    for (size_t index = 0; index < sizeof(allowed_prefixes) / sizeof(allowed_prefixes[0]); ++index) {
        if (strncmp(name, allowed_prefixes[index], strlen(allowed_prefixes[index])) == 0) {
            return true;
        }
    }
    size_t length = strlen(name);
    if ((length > 4 && strcmp(name + length - 4, "_chk") == 0) ||
        (length > 2 && strcmp(name + length - 2, "_l") == 0)) {
        return true;
    }
    Dl_info info;
    if (dladdr(symbol, &info) == 0 || info.dli_fname == nullptr) {
        return false;
    }
    const char *library = strrchr(info.dli_fname, '/');
    library = library == nullptr ? info.dli_fname : library + 1;
    for (size_t index = 0; index < sizeof(allowed_libraries) / sizeof(allowed_libraries[0]); ++index) {
        if (strcmp(library, allowed_libraries[index]) == 0) {
            return true;
        }
    }
    return false;
}

// MARK: - Overrides

static int override_compare(const void *left, const void *right) {
    return strcmp(((const darwin_override *)left)->name, ((const darwin_override *)right)->name);
}

static void overrides_load(void) {
    unsigned long size = 0;
    const uint8_t *section = getsectiondata(&_mh_execute_header, "__DATA_CONST", "__darwin_ovrd", &size);
    override_count = size / sizeof(darwin_override);
    overrides = malloc(size);
    memcpy(overrides, section, size);
    qsort(overrides, override_count, sizeof(darwin_override), override_compare);
}

bool darwin_override_resolve(const char *library, const char *name, uintptr_t *address) {
    darwin_override key = {.name = name};
    const darwin_override *found = bsearch(&key, overrides, override_count, sizeof(darwin_override), override_compare);
    if (found == nullptr) {
        return false;
    }
    char library_flat[DARWIN_PATH_MAX];
    darwin_library_flat_name(library, library_flat, sizeof(library_flat));
    while (found > overrides && strcmp(found[-1].name, name) == 0) {
        found--;
    }
    for (; found < overrides + override_count && strcmp(found->name, name) == 0; ++found) {
        char flat[DARWIN_PATH_MAX];
        darwin_library_flat_name(found->library, flat, sizeof(flat));
        if (strcmp(flat, library_flat) == 0) {
            *address = (uintptr_t)(found->resolve ? found->resolve() : found->address);
            return true;
        }
    }
    return false;
}

bool darwin_libsystem_resolve(const char *mangled, uintptr_t *address) {
    if (strcmp(mangled, "dyld_stub_binder") == 0) {
        return darwin_shim_resolve(mangled, address);
    }
    if (mangled[0] != '_') {
        return false;
    }
    char name[256];
    strlcpy(name, mangled + 1, sizeof(name));
    char *variant = strchr(name, '$');
    if (variant != nullptr) {
        *variant = '\0';
    }
    if (strcmp(name, "_tlv_bootstrap") == 0) {
        *address = (uintptr_t)darwin_tlv_get_addr;
        return true;
    }

    if (strcmp(name, "environ") == 0) {
        *address = (uintptr_t)_NSGetEnviron();
        return true;
    }
    if (strcmp(name, "__progname") == 0) {
        *address = (uintptr_t)_NSGetProgname();
        return true;
    }
    if (strcmp(name, "NXArgc") == 0) {
        *address = (uintptr_t)_NSGetArgc();
        return true;
    }
    if (strcmp(name, "NXArgv") == 0) {
        *address = (uintptr_t)_NSGetArgv();
        return true;
    }
    if (variant != nullptr && darwin_shim_resolve(mangled + 1, address)) {
        return true;
    }
    if (darwin_shim_resolve(name, address)) {
        return true;
    }
    // `$` belongs to the names of some symbols, such as ObjC classes, so the variant is dropped only when the full name
    // does not exist.
    const char *exported = mangled + 1;
    void *symbol = dlsym(RTLD_DEFAULT, exported);
    if (symbol == nullptr && variant != nullptr) {
        exported = name;
        symbol = dlsym(RTLD_DEFAULT, exported);
    }
    if (symbol == nullptr || !passthrough_allowed(!strncmp(name, "OBJC_", 5) ? exported : name, symbol)) {
        return false;
    }
    *address = (uintptr_t)symbol;
    return true;
}

int darwin_symbols_init(void) {
    shims_load();
    overrides_load();
    void *range = mmap(nullptr, MISSING_SLOTS * MISSING_SLOT_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (range == MAP_FAILED) {
        return errno;
    }
    missing_base = (uintptr_t)range;
    missing = calloc(MISSING_SLOTS, sizeof(*missing));
    return missing == nullptr ? ENOMEM : 0;
}
