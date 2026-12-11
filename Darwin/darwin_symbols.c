#include "darwin_internal.h"
#include "darwin_libc.h"

#include <dlfcn.h>
#include <mach-o/getsect.h>
#include <errno.h>
#include <mach/mach.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ucontext.h>
#include <unistd.h>

// MARK: - Utility

void darwin_set_error(char **error_message, const char *format, ...) {
    if (error_message == nullptr) {
        return;
    }
    va_list arguments;
    va_start(arguments, format);
    free(*error_message);
    if (vasprintf(error_message, format, arguments) < 0) {
        *error_message = nullptr;
    }
    va_end(arguments);
}

void darwin_log(const char *format, ...) {
    char buffer[1024];
    va_list arguments;
    va_start(arguments, format);
    int length = vsnprintf(buffer, sizeof(buffer), format, arguments);
    va_end(arguments);
    if (length > 0) {
        write(STDERR_FILENO, buffer, (size_t)length < sizeof(buffer) ? (size_t)length : sizeof(buffer) - 1);
    }
}

// MARK: - Missing symbols

enum : size_t {
    MISSING_SLOTS = 65536,
    MISSING_SLOT_SIZE = 4096,
};

static uintptr_t missing_base;
static char **missing_names;
static size_t missing_count;
static pthread_mutex_t missing_lock = PTHREAD_MUTEX_INITIALIZER;

// Each unresolved import binds to a distinct address in a reserved inaccessible range so calls and loads fault
// with an address that identifies the symbol.
uintptr_t darwin_missing_symbol(const char *library, const char *name) {
    pthread_mutex_lock(&missing_lock);
    size_t index = 0;
    for (; index < missing_count; ++index) {
        if (strcmp(missing_names[index] + strlen(missing_names[index]) + 1, name) == 0) {
            break;
        }
    }
    if (index == missing_count && missing_count < MISSING_SLOTS) {
        size_t library_length = strlen(library);
        size_t name_length = strlen(name);
        char *entry = malloc(library_length + name_length + 2);
        memcpy(entry, library, library_length + 1);
        memcpy(entry + library_length + 1, name, name_length + 1);
        missing_names[missing_count++] = entry;
    }
    pthread_mutex_unlock(&missing_lock);
    return missing_base + index * MISSING_SLOT_SIZE;
}

bool darwin_missing_symbol_range(uintptr_t address) {
    return address >= missing_base && address < missing_base + MISSING_SLOTS * MISSING_SLOT_SIZE;
}

const char *darwin_missing_symbol_name(uintptr_t address) {
    size_t index = (address - missing_base) / MISSING_SLOT_SIZE;
    pthread_mutex_lock(&missing_lock);
    const char *entry = index < missing_count ? missing_names[index] : nullptr;
    pthread_mutex_unlock(&missing_lock);
    return entry == nullptr ? "?" : entry + strlen(entry) + 1;
}

static const char *missing_symbol_library(uintptr_t address) {
    size_t index = (address - missing_base) / MISSING_SLOT_SIZE;
    pthread_mutex_lock(&missing_lock);
    const char *entry = index < missing_count ? missing_names[index] : nullptr;
    pthread_mutex_unlock(&missing_lock);
    return entry == nullptr ? "?" : entry;
}

// MARK: - Faults

static struct sigaction previous_segv;
static struct sigaction previous_bus;
static struct sigaction previous_ill;
static struct sigaction previous_trap;

// Formats `address` as the image or host symbol containing it plus the offset.
static void code_location(uintptr_t address, char *buffer, size_t size) {
    darwin_image *image = darwin_domain_current() != nullptr ? darwin_image_containing(darwin_domain_current(), address)
                                                             : darwin_image_find_global(address);
    Dl_info info = {0};
    const char *where = image != nullptr                            ? image->path
                        : dladdr((const void *)address, &info) != 0 ? info.dli_sname != nullptr ? info.dli_sname
                                                                                                  : info.dli_fname
                                                                    : "?";
    uintptr_t base = image != nullptr            ? image->base
                     : info.dli_sname != nullptr ? (uintptr_t)info.dli_saddr
                                                 : (uintptr_t)info.dli_fbase;
    snprintf(buffer, size, "%p (%s+0x%lx)", (void *)address, where, (unsigned long)(address - base));
}

void darwin_describe_address(uintptr_t address, char *buffer, size_t size) {
    code_location(address, buffer, size);
}

enum : size_t {
    FAULT_FRAMES = 24,
};

// Writes the return addresses of the frame chain from `fp` to the log, so that faults inside host code show the guest
// code that called it.
static void log_frames(uintptr_t fp) {
    for (size_t index = 0; index < FAULT_FRAMES && fp != 0 && (fp & 7) == 0; ++index) {
        uintptr_t frame[2];
        if (vm_read_overwrite(mach_task_self(), fp, sizeof(frame), (vm_address_t)frame, &(vm_size_t){0}) !=
            KERN_SUCCESS) {
            break;
        }
        if (!darwin_interp_return_address(frame[1])) {
            char at[384];
            code_location(frame[1], at, sizeof(at));
            darwin_log("  %zu %s\n", index, at);
        }
        // Frame records of the interpreter's native calls lie outside the stack and lead back into it.
        if (frame[0] <= fp && !darwin_interp_shadow_frame(fp) && !darwin_interp_shadow_frame(frame[0])) {
            break;
        }
        fp = frame[0];
    }
}

[[noreturn]] void darwin_guest_fault(int signal, uintptr_t address, uintptr_t pc, uintptr_t lr, uintptr_t fp) {
    char message[1024];
    if (darwin_missing_symbol_range(address)) {
        snprintf(message, sizeof(message), "dyld: symbol not provided: %s (from %s), used at %p",
                 darwin_missing_symbol_name(address), missing_symbol_library(address), (void *)pc);
    } else {
        char at[384], caller[384];
        code_location(pc, at, sizeof(at));
        code_location(lr, caller, sizeof(caller));
        snprintf(message, sizeof(message), "darwin: pid %d: %s at pc %s, lr %s, address %p",
                 darwin_process_current()->pid, strsignal(signal), at, caller, (void *)address);
        darwin_log("darwin: pid %d: backtrace of the fault below:\n", darwin_process_current()->pid);
        log_frames(fp);
    }
    darwin_process_terminate(signal, message);
}

// When another signal is pending as a fault happens, the kernel sets up its delivery first and the fault signal on top,
// so the fault handler interrupts the entry of the signal trampoline rather than the faulting code. The context of the
// other signal holds the faulting code, which faults again once its handler returns.
static bool interrupts_trampoline(uintptr_t pc, const void *trampoline_return) {
    static _Atomic uintptr_t trampoline;
    uintptr_t start = atomic_load_explicit(&trampoline, memory_order_relaxed);
    if (start == 0) {
        Dl_info info;
        if (dladdr(trampoline_return, &info) == 0 || info.dli_saddr == nullptr) {
            return false;
        }
        start = (uintptr_t)info.dli_saddr;
        atomic_store_explicit(&trampoline, start, memory_order_relaxed);
    }
    return pc == start;
}

static void fault_handler(int signal, siginfo_t *info, void *context) {
    ucontext_t *ucontext = context;
    if (interrupts_trampoline((uintptr_t)ucontext->uc_mcontext->__ss.__pc, __builtin_return_address(0))) {
        return;
    }
    darwin_thread *thread = darwin_thread_current();
    if (darwin_interp_fault(signal, info, ucontext, thread)) {
        return;
    }
    if (thread != nullptr && thread->host_stack_top != 0 && thread->process->domain != nullptr) {
        uintptr_t pc = (uintptr_t)ucontext->uc_mcontext->__ss.__pc;
        uintptr_t address = darwin_missing_symbol_range(pc) ? pc : (uintptr_t)info->si_addr;
        uintptr_t caller = darwin_missing_symbol_range(pc) ? (uintptr_t)ucontext->uc_mcontext->__ss.__lr : pc;
        ucontext->uc_mcontext->__ss.__x[0] = (uint64_t)signal;
        ucontext->uc_mcontext->__ss.__x[1] = address;
        ucontext->uc_mcontext->__ss.__x[2] = caller;
        ucontext->uc_mcontext->__ss.__x[3] = ucontext->uc_mcontext->__ss.__lr;
        ucontext->uc_mcontext->__ss.__x[4] = ucontext->uc_mcontext->__ss.__fp;
        ucontext->uc_mcontext->__ss.__sp = thread->host_stack_top;
        ucontext->uc_mcontext->__ss.__fp = 0;
        ucontext->uc_mcontext->__ss.__lr = 0;
        ucontext->uc_mcontext->__ss.__pc = (uint64_t)(uintptr_t)darwin_guest_fault;
        return;
    }
    const struct sigaction *previous = signal == SIGSEGV ? &previous_segv
                                       : signal == SIGBUS ? &previous_bus
                                       : signal == SIGILL ? &previous_ill
                                                          : &previous_trap;
    if ((previous->sa_flags & SA_SIGINFO) != 0 && previous->sa_sigaction != nullptr) {
        previous->sa_sigaction(signal, info, context);
    } else if (previous->sa_handler != SIG_DFL && previous->sa_handler != SIG_IGN) {
        previous->sa_handler(signal);
    } else {
        sigaction(signal, previous, nullptr);
    }
}

// MARK: - Thread-local variables

typedef struct {
    void *thunk;
    uint64_t key;
    uint64_t offset;
} tlv_descriptor;

// The variables of guest code that host code runs on a thread of no process that can be found, as when a host thread
// releases guest objects of a process that is gone, start from their initial values and last as long as the thread.
typedef struct {
    void **table;
    uint32_t capacity;
} orphan_tlv;

static pthread_key_t orphan_key;
static pthread_once_t orphan_once = PTHREAD_ONCE_INIT;

static void orphan_tlv_free(void *raw) {
    orphan_tlv *orphan = raw;
    for (uint32_t index = 0; index < orphan->capacity; ++index) {
        free(orphan->table[index]);
    }
    free(orphan->table);
    free(orphan);
}

static void orphan_key_create(void) {
    pthread_key_create(&orphan_key, orphan_tlv_free);
}

static void *tlv_alloc(darwin_domain *domain, size_t size) {
    return domain != nullptr ? darwin_heap_alloc(domain, size, 16) : aligned_alloc(16, (size + 15) & ~(size_t)15);
}

static void tlv_free(darwin_domain *domain, void *pointer) {
    domain != nullptr ? darwin_heap_free(domain, pointer) : free(pointer);
}

void *darwin_tlv_address(void *descriptor, uintptr_t caller) {
    tlv_descriptor *tlv = descriptor;
    darwin_thread *thread = darwin_thread_current();
    if (thread == nullptr) {
        // Guest code that host code runs on a thread of no process keeps its variables in the process it works for.
        thread = darwin_adopt_record(caller);
    }
    darwin_domain *domain = nullptr;
    void ***table;
    uint32_t *capacity;
    if (thread != nullptr) {
        domain = thread->process->domain;
        table = &thread->tlv_table;
        capacity = &thread->tlv_capacity;
    } else {
        pthread_once(&orphan_once, orphan_key_create);
        orphan_tlv *orphan = pthread_getspecific(orphan_key);
        if (orphan == nullptr) {
            orphan = calloc(1, sizeof(*orphan));
            pthread_setspecific(orphan_key, orphan);
        }
        table = &orphan->table;
        capacity = &orphan->capacity;
    }
    if (tlv->key >= *capacity) {
        uint32_t grown = (uint32_t)tlv->key + 8;
        void **entries = tlv_alloc(domain, grown * sizeof(void *));
        memset(entries, 0, grown * sizeof(void *));
        if (*table != nullptr) {
            memcpy(entries, *table, *capacity * sizeof(void *));
            tlv_free(domain, *table);
        }
        *table = entries;
        *capacity = grown;
    }
    void **entries = *table;
    if (entries[tlv->key] == nullptr) {
        darwin_image *image = nullptr;
        if (domain == nullptr) {
            image = darwin_image_find_global((uintptr_t)descriptor);
        }
        for (size_t index = 0; domain != nullptr && index < domain->image_count && image == nullptr; ++index) {
            if (domain->images[index]->tlv_key == tlv->key) {
                image = domain->images[index];
            }
        }
        if (image != nullptr) {
            uint8_t *block = tlv_alloc(domain, image->tlv_size);
            memcpy(block, (const void *)(image->base + image->tlv_start), image->tlv_init_size);
            memset(block + image->tlv_init_size, 0, image->tlv_size - image->tlv_init_size);
            entries[tlv->key] = block;
        }
    }
    return (uint8_t *)entries[tlv->key] + tlv->offset;
}

// MARK: - Symbol table

static darwin_shim *shims;
static size_t shim_count;

typedef struct {
    const char *name;
    const void *target;
} alias_entry;

static const alias_entry aliases[] = {
    {"vfork", (const void *)darwin_fork_entry},
    {"setjmp", (const void *)darwin_setjmp},
    {"_setjmp", (const void *)darwin__setjmp},
    {"sigsetjmp", (const void *)darwin_sigsetjmp},
    {"longjmp", (const void *)darwin_longjmp},
    {"_longjmp", (const void *)darwin_longjmp},
    {"siglongjmp", (const void *)darwin_longjmp},
};

typedef struct {
    const char *name;
    size_t offset;
} state_entry;

static const state_entry states[] = {
    {"environ", offsetof(darwin_libc, environ)},
    {"__stdinp", offsetof(darwin_libc, stdin_file)},
    {"__stdoutp", offsetof(darwin_libc, stdout_file)},
    {"__stderrp", offsetof(darwin_libc, stderr_file)},
    {"optarg", offsetof(darwin_libc, optarg)},
    {"optind", offsetof(darwin_libc, optind)},
    {"opterr", offsetof(darwin_libc, opterr)},
    {"optopt", offsetof(darwin_libc, optopt)},
    {"optreset", offsetof(darwin_libc, optreset)},
    {"suboptarg", offsetof(darwin_libc, suboptarg)},
    {"__progname", offsetof(darwin_libc, progname)},
    {"NXArgc", offsetof(darwin_libc, argc)},
    {"NXArgv", offsetof(darwin_libc, argv)},
};

static const char *const allowed_libraries[] = {
    "libsystem_trace.dylib", "libdispatch.dylib", "libsystem_m.dylib", "libsystem_platform.dylib", "libcompiler_rt.dylib", "libunwind.dylib",
    "libcommonCrypto.dylib", "libcorecrypto.dylib", "libiconv.2.dylib", "libsystem_info.dylib",
    "libmacho.dylib", "libsystem_blocks.dylib",
};

static const char *const allowed_prefixes[] = {
    "OBJC_CLASS_$_OS_", "OBJC_METACLASS_$_OS_", "xpc_array_", "xpc_dictionary_", "xpc_bool_", "xpc_int64_",
    "xpc_uint64_", "xpc_double_", "xpc_string_", "xpc_data_", "xpc_date_", "xpc_uuid_", "xpc_null_", "xpc_fd_",
    "xpc_retain", "xpc_release", "xpc_copy", "xpc_equal", "xpc_hash", "xpc_get_type", "_xpc_type_", "_xpc_error_",
    "_xpc_bool_", "_xpc_event_key_", "voucher_", "os_variant_", "os_log", "_os_log", "os_signpost", "_os_signpost",
    "os_activity", "_os_activity", "os_trace", "_os_trace", "os_transaction", "qos_class_", "kdebug_",
    "str", "mem", "wcs", "wmem", "mbr", "mbs", "is", "to", "ato", "imax", "qsort", "bsearch", "heapsort", "mergesort",
    "radixsort", "acl_init", "acl_free", "acl_dup", "acl_get_", "acl_set_tag_type", "acl_set_qualifier",
    "acl_create_entry", "acl_add_", "acl_clear_", "acl_from_text", "acl_to_text", "acl_copy_entry", "acl_delete_entry",
    "acl_delete_flag_np", "acl_delete_perm", "acl_set_flagset_np", "acl_set_permset", "filesec_", "regcomp", "regexec",
    "regfree", "regerror", "arc4random", "uuid_", "pthread_mutexattr_",
    "pthread_condattr_", "pthread_rwlockattr_", "pthread_attr_", "clock_", "mach_absolute_time",
    "mach_continuous_time", "mach_timebase_info", "nl_langinfo", "fnmatch", "ffs", "fls",
};

static const char *const allowed_names[] = {
    "__maskrune", "__toupper", "__tolower", "__istype", "_DefaultRuneLocale", "__mb_cur_max", "___mb_cur_max",
    "___mb_cur_max_l", "__stack_chk_guard", "__error", "__chkstk_darwin", "mbtowc", "mblen", "wctomb", "wcrtomb",
    "wcwidth", "wcswidth", "wctype", "wctrans", "iswctype", "btowc", "wctob", "towupper", "towlower", "abs", "labs",
    "llabs", "div", "ldiv", "lldiv", "snprintf", "sprintf", "vsnprintf", "vsprintf", "sscanf", "vsscanf", "asctime",
    "asctime_r", "ctime", "ctime_r", "gmtime", "gmtime_r", "localtime", "localtime_r", "mktime", "timegm",
    "timelocal", "difftime", "strftime", "strptime", "tzset", "tzname", "timezone", "time", "gettimeofday", "confstr",
    "getpagesize", "getbsize", "basename", "basename_r", "dirname", "dirname_r",
    "random", "srandom", "srandomdev", "initstate", "setstate", "rand_r", "drand48", "erand48", "lrand48", "nrand48",
    "mrand48", "jrand48", "srand48", "seed48", "sigemptyset", "sigfillset", "sigaddset",
    "sigdelset", "sigismember", "localeconv", "freelocale", "duplocale", "querylocale", "uselocale",
    "getsubopt", "getdomainname", "bzero", "bcopy", "bcmp", "index", "rindex", "stpcpy", "stpncpy",
    "swab", "ldexp", "frexp", "frexpl", "modf", "tsearch", "tfind", "tdelete", "twalk", "lsearch", "lfind",
    "devname", "devname_r", "strsignal", "sys_siglist", "sys_signame", "ctermid", "ctermid_r",
    "getloadavg", "vis", "strvis", "strnvis", "strunvis", "unvis", "issetugid",
    "getentropy",
    "gethostuuid", "pthread_self", "pthread_equal", "pthread_mach_thread_np", "pthread_threadid_np",
    "pthread_getname_np", "pthread_setname_np", "pthread_set_qos_class_self_np", "pthread_get_qos_class_np",
    "inet_ntop", "inet_pton", "htonl", "ntohl", "setvbuf_unlocked", "rpmatch", "a64l", "l64a", "insque", "remque",
    "iconv", "iconv_open", "iconv_close", "getopt_long_only", "swprintf", "fmtcheck", "timespec_get", "inet_ntoa",
    "inet_addr", "inet_aton", "alphasort", "crypt", "gethostid", "sync", "mach_task_self_", "mach_port_deallocate",
    "vm_region_64", "vm_region_recurse_64", "globfree", "copyfile_state_alloc", "copyfile_state_free",
    "copyfile_state_get", "copyfile_state_set", "cfgetispeed", "cfgetospeed", "cfsetispeed",
    "cfsetospeed", "cfsetspeed", "cfmakeraw", "fflagstostr", "getmode", "nextwctype", "__collate_lookup",
    "timingsafe_bcmp", "sl_init", "sl_add", "sl_find", "sysdir_start_search_path_enumeration",
    "sysdir_get_next_search_path_enumeration", "mach_error_string", "mach_host_self", "host_info", "host_statistics64",
    "host_processor_info", "host_statistics", "host_page_size", "vm_page_size", "vm_page_mask", "vm_page_shift",
    "vm_kernel_page_mask", "vm_kernel_page_shift", "processor_set_default", "processor_set_info", "processor_set_statistics", "task_info",
    "task_threads", "thread_info", "thread_suspend", "thread_resume", "mach_vm_region", "vm_deallocate", "vm_allocate", "vm_copy", "vm_read_overwrite", "mach_vm_allocate", "mach_vm_deallocate",
    "vm_kernel_page_size", "_dispatch_source_type_mach_recv", "macho_arch_name_for_mach_header",
    "macho_arch_name_for_cpu_type", "macho_cpu_type_for_arch_name",
};

static uintptr_t *shim_entries;
static uintptr_t *override_entries;
static pthread_once_t entries_once = PTHREAD_ONCE_INIT;
static void entries_create(void);
static darwin_override *overrides;
static size_t override_count;

static int shim_compare(const void *left, const void *right) {
    return strcmp(((const darwin_shim *)left)->name, ((const darwin_shim *)right)->name);
}

static void shims_load(void) {
    Dl_info info;
    dladdr((const void *)shims_load, &info);
    unsigned long size = 0;
    const uint8_t *section = getsectiondata(info.dli_fbase, "__DATA_CONST", "__darwin_shims", &size);
    shim_count = size / sizeof(darwin_shim);
    shims = malloc(size == 0 ? 1 : size);
    memcpy(shims, section, size);
    qsort(shims, shim_count, sizeof(darwin_shim), shim_compare);
}

static bool shim_lookup(const char *name, uintptr_t *address) {
    darwin_shim key = {.name = name};
    const darwin_shim *found = bsearch(&key, shims, shim_count, sizeof(darwin_shim), shim_compare);
    if (found == nullptr) {
        return false;
    }
    pthread_once(&entries_once, entries_create);
    *address = shim_entries[found - shims];
    return true;
}

static bool passthrough_allowed(const char *name, void *symbol) {
    for (size_t index = 0; index < sizeof(allowed_names) / sizeof(allowed_names[0]); ++index) {
        if (strcmp(name, allowed_names[index]) == 0) {
            return true;
        }
    }
    for (size_t index = 0; index < sizeof(allowed_prefixes) / sizeof(allowed_prefixes[0]); ++index) {
        if (strncmp(name, allowed_prefixes[index], strlen(allowed_prefixes[index])) == 0) {
            return true;
        }
    }
    size_t length = strlen(name);
    if ((length > 4 && strcmp(name + length - 4, "_chk") == 0) || (length > 2 && strcmp(name + length - 2, "_l") == 0)) {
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

// MARK: - Entry stubs

enum : size_t {
    ENTRY_STUBS = 4096,
    ENTRY_STUB_SIZE = 8,
};

void darwin_shim_entry(void);
extern const uint32_t darwin_entry_stubs[];
uintptr_t darwin_entry_targets[ENTRY_STUBS];
static _Atomic size_t entry_stub_count;

// Fills `entries` with an entry stub per address of `targets`. Stubs are code of the runtime itself, which branches to
// darwin_shim_entry with x16 at the stub's slot of darwin_entry_targets.
static void entry_stubs_create(const uintptr_t *targets, size_t count, uintptr_t *entries) {
    size_t first = atomic_fetch_add(&entry_stub_count, count);
    if (first + count > ENTRY_STUBS) {
        darwin_log("darwin: entry stubs: more than %zu runtime functions\n", (size_t)ENTRY_STUBS);
        abort();
    }
    memcpy(&darwin_entry_targets[first], targets, count * sizeof(uintptr_t));
    for (size_t index = 0; index < count; ++index) {
        entries[index] = (uintptr_t)darwin_entry_stubs + (first + index) * ENTRY_STUB_SIZE;
    }
}

static void entries_create(void) {
    uintptr_t *targets = malloc((shim_count + override_count + 1) * sizeof(uintptr_t));
    for (size_t index = 0; index < shim_count; ++index) {
        targets[index] = (uintptr_t)shims[index].address;
    }
    for (size_t index = 0; index < override_count; ++index) {
        targets[shim_count + index] = (uintptr_t)overrides[index].address;
    }
    uintptr_t *entries = malloc((shim_count + override_count + 1) * sizeof(uintptr_t));
    entry_stubs_create(targets, shim_count + override_count, entries);
    for (size_t index = 0; index < shim_count; ++index) {
        if ((shims[index].flags & DARWIN_SHIM_DIRECT) != 0) {
            entries[index] = targets[index];
        }
    }
    for (size_t index = 0; index < override_count; ++index) {
        if ((overrides[index].flags & (DARWIN_OVERRIDE_PROCESS | DARWIN_OVERRIDE_DATA)) != 0) {
            entries[shim_count + index] = targets[shim_count + index];
        }
    }
    free(targets);
    shim_entries = entries;
    override_entries = entries + shim_count;
}

// MARK: - Overrides

static int override_compare(const void *left, const void *right) {
    return strcmp(((const darwin_override *)left)->name, ((const darwin_override *)right)->name);
}

static void overrides_load(void) {
    Dl_info info;
    dladdr((const void *)overrides_load, &info);
    unsigned long size = 0;
    const uint8_t *section = getsectiondata(info.dli_fbase, "__DATA_CONST", "__darwin_ovrd", &size);
    override_count = size / sizeof(darwin_override);
    overrides = malloc(size == 0 ? 1 : size);
    memcpy(overrides, section, size);
    qsort(overrides, override_count, sizeof(darwin_override), override_compare);
}

bool darwin_override_resolve(darwin_domain *domain, const char *library, const char *name, uintptr_t *address) {
    darwin_override key = {.name = name};
    const darwin_override *found = bsearch(&key, overrides, override_count, sizeof(darwin_override), override_compare);
    if (found == nullptr) {
        return false;
    }
    while (found > overrides && strcmp(found[-1].name, name) == 0) {
        found--;
    }
    for (; found < overrides + override_count && strcmp(found->name, name) == 0; ++found) {
        if ((found->flags & DARWIN_OVERRIDE_INTERPRETER) != 0 && !darwin_interpreting) {
            continue;
        }
        if (found->library == nullptr || (library != nullptr && strcmp(found->library, library) == 0)) {
            if ((found->flags & DARWIN_OVERRIDE_PROCESS) != 0) {
                *address = (uintptr_t)((darwin_override_object)found->address)(domain);
                return true;
            }
            pthread_once(&entries_once, entries_create);
            *address = override_entries[found - overrides];
            return true;
        }
    }
    return false;
}

// MARK: - Compatibility libraries

typedef struct {
    const darwin_compat_library *library;
    uintptr_t *entries;
} compat_entry;

static compat_entry *compat_libraries;
static size_t compat_count;
static pthread_rwlock_t compat_lock = PTHREAD_RWLOCK_INITIALIZER;

void darwin_compat_register(const darwin_compat_library *library) {
    uintptr_t *targets = malloc((library->count + 1) * sizeof(uintptr_t));
    uintptr_t *entries = malloc((library->count + 1) * sizeof(uintptr_t));
    for (size_t index = 0; index < library->count; ++index) {
        targets[index] = (uintptr_t)library->symbols[index].address;
    }
    entry_stubs_create(targets, library->count, entries);
    for (size_t index = 0; index < library->count; ++index) {
        if ((library->symbols[index].flags & DARWIN_SHIM_DIRECT) != 0) {
            entries[index] = targets[index];
        }
    }
    free(targets);
    pthread_rwlock_wrlock(&compat_lock);
    compat_libraries = realloc(compat_libraries, (compat_count + 1) * sizeof(*compat_libraries));
    compat_libraries[compat_count++] = (compat_entry){.library = library, .entries = entries};
    pthread_rwlock_unlock(&compat_lock);
}

bool darwin_compat_resolve(const char *library, const char *mangled, uintptr_t *address) {
    if (mangled[0] != '_') {
        return false;
    }
    bool found = false;
    pthread_rwlock_rdlock(&compat_lock);
    for (size_t index = 0; index < compat_count && !found; ++index) {
        const darwin_compat_library *compat = compat_libraries[index].library;
        if (strcmp(compat->library, library) != 0) {
            continue;
        }
        for (size_t symbol = 0; symbol < compat->count; ++symbol) {
            if (strcmp(compat->symbols[symbol].name, mangled + 1) == 0) {
                *address = compat_libraries[index].entries[symbol];
                found = true;
                break;
            }
        }
    }
    pthread_rwlock_unlock(&compat_lock);
    return found;
}

// MARK: - Supplements

static darwin_supplement *supplements;
static size_t supplement_count;
static pthread_once_t supplements_once = PTHREAD_ONCE_INIT;

static int supplement_compare(const void *left, const void *right) {
    return strcmp(((const darwin_supplement *)left)->name, ((const darwin_supplement *)right)->name);
}

static void supplements_load(void) {
    Dl_info info;
    dladdr((const void *)supplements_load, &info);
    unsigned long size = 0;
    const uint8_t *section = getsectiondata(info.dli_fbase, "__DATA_CONST", "__darwin_supps", &size);
    supplement_count = size / sizeof(darwin_supplement);
    supplements = malloc(size == 0 ? 1 : size);
    memcpy(supplements, section, size);
    qsort(supplements, supplement_count, sizeof(darwin_supplement), supplement_compare);
}

bool darwin_supplement_resolve(const char *mangled, uintptr_t *address) {
    if (mangled[0] != '_') {
        return false;
    }
    pthread_once(&supplements_once, supplements_load);
    darwin_supplement key = {.name = mangled + 1};
    const darwin_supplement *found =
        bsearch(&key, supplements, supplement_count, sizeof(darwin_supplement), supplement_compare);
    if (found == nullptr) {
        return false;
    }
    *address = (uintptr_t)found->address;
    return true;
}

// MARK: - Shared state

// The per-process libSystem state that resident images, shared by every domain, bind to.
static darwin_libc shared_libc;
static char *shared_environ[] = {nullptr};
static char *shared_argv[] = {nullptr};

bool darwin_libsystem_is_state(const char *mangled) {
    if (mangled[0] != '_') {
        return false;
    }
    for (size_t index = 0; index < sizeof(states) / sizeof(states[0]); ++index) {
        if (strcmp(mangled + 1, states[index].name) == 0) {
            return true;
        }
    }
    return false;
}

bool darwin_shim_resolve(const char *mangled, uintptr_t *address) {
    return mangled[0] == '_' && shim_lookup(mangled + 1, address);
}

bool darwin_libsystem_resolve(darwin_domain *domain, const char *mangled, uintptr_t *address) {
    if (strcmp(mangled, "dyld_stub_binder") == 0) {
        return shim_lookup(mangled, address);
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
    for (size_t index = 0; index < sizeof(states) / sizeof(states[0]); ++index) {
        if (strcmp(name, states[index].name) == 0) {
            *address = (uintptr_t)(domain != nullptr ? domain->libc : &shared_libc) + states[index].offset;
            return true;
        }
    }
    if (strcmp(name, "_dispatch_main_q") == 0) {
        *address = (uintptr_t)darwin_dispatch_domain_main_queue(domain);
        return true;
    }
    for (size_t index = 0; index < sizeof(aliases) / sizeof(aliases[0]); ++index) {
        if (strcmp(name, aliases[index].name) == 0) {
            *address = (uintptr_t)aliases[index].target;
            return true;
        }
    }
    if (shim_lookup(name, address)) {
        return true;
    }
    void *symbol = dlsym(RTLD_DEFAULT, name);
    if (symbol == nullptr || !passthrough_allowed(name, symbol)) {
        return false;
    }
    *address = (uintptr_t)symbol;
    return true;
}

// MARK: - Initialization

void darwin_symbols_global_init(void) {
    shims_load();
    overrides_load();
    shared_libc.environ = shared_environ;
    shared_libc.argv = shared_argv;
    shared_libc.progname = "";
    shared_libc.optind = 1;
    shared_libc.opterr = 1;
    for (int index = 0; index < 3; ++index) {
        (&shared_libc.stdin_file)[index] = darwin_stdio_shared_file(index);
    }
    void *range = mmap(nullptr, MISSING_SLOTS * MISSING_SLOT_SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    missing_base = (uintptr_t)range;
    missing_names = calloc(MISSING_SLOTS, sizeof(char *));
    struct sigaction action = {.sa_sigaction = fault_handler, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&action.sa_mask);
    sigaction(SIGSEGV, &action, &previous_segv);
    sigaction(SIGBUS, &action, &previous_bus);
    sigaction(SIGILL, &action, &previous_ill);
    sigaction(SIGTRAP, &action, &previous_trap);
}
