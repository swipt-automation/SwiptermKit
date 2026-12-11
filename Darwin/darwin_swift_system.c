// Guest imports of swift-system (System.FileDescriptor). Its host library makes system calls itself, with the
// descriptors and paths of guests, which name other files on the host; these entries make the calls of the guest.
#include "darwin_internal.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>

int shim_open(const char *path, int flags, ...);
int shim_close(int fd);
ssize_t shim_read(int fd, void *buffer, size_t size);
ssize_t shim_write(int fd, const void *buffer, size_t size);
off_t shim_lseek(int fd, off_t offset, int whence);
int shim_pipe(int fds[2]);
int shim_dup(int fd);
int shim_dup2(int fd, int other);

#define SWIFT __attribute__((swiftcall))
#define SWIFT_SYSTEM "/usr/lib/swift/libswiftSystem.dylib"
#define SYSTEM "$s6System14FileDescriptorV"

// Result<Int, Errno> and its kin: the value or the error number, then whether it failed.
typedef struct {
    int64_t value;
    bool failure;
} system_result;

static system_result result_of(int64_t value) {
    return value < 0 ? (system_result){errno, true} : (system_result){value, false};
}

// Result<FileDescriptor, Errno> and Result<(), Errno> in one word: the 32-bit value, then the failure flag.
static uint64_t packed_result_of(int value) {
    return value < 0 ? (uint64_t)1 << 32 | (uint32_t)errno : (uint32_t)value;
}

static bool retried(bool retry, int64_t result) {
    return retry && result < 0 && errno == EINTR;
}

// _open(_:_:options:permissions:retryOnInterrupt:); the permissions are an optional UInt16 whose tag is bit 16.
static SWIFT uint64_t fd_open(const char *path, int32_t mode, int32_t options, uint32_t permissions, bool retry) {
    bool has_permissions = (permissions & 0xff0000) != 0x10000;
    int fd;
    do {
        fd = has_permissions ? shim_open(path, mode | options, (mode_t)(permissions & 0xffff))
                             : shim_open(path, mode | options);
    } while (retried(retry, fd));
    return packed_result_of(fd);
}
DARWIN_OVERRIDE(SWIFT_SYSTEM,
                "_" SYSTEM "5_open__7options11permissions16retryOnInterrupts6ResultOyAcA5ErrnoVGSPys4Int8VG_AC10AccessMo"
                "deVAC11OpenOptionsVAA0B11PermissionsVSgSbtFZ",
                fd_open)

static SWIFT uint64_t fd_close(int32_t fd) {
    return packed_result_of(shim_close(fd));
}
DARWIN_OVERRIDE(SWIFT_SYSTEM, "_" SYSTEM "6_closes6ResultOyytAA5ErrnoVGyF", fd_close)

static SWIFT system_result fd_read(uint8_t *start, uint8_t *end, bool retry, int32_t fd) {
    ssize_t count;
    do {
        count = shim_read(fd, start, start == nullptr ? 0 : (size_t)(end - start));
    } while (retried(retry, count));
    return result_of(count);
}
DARWIN_OVERRIDE(SWIFT_SYSTEM, "_" SYSTEM "5_read4into16retryOnInterrupts6ResultOySiAA5ErrnoVGSw_SbtKF", fd_read)

static SWIFT system_result fd_write(const uint8_t *start, const uint8_t *end, bool retry, int32_t fd) {
    ssize_t count;
    do {
        count = shim_write(fd, start, start == nullptr ? 0 : (size_t)(end - start));
    } while (retried(retry, count));
    return result_of(count);
}
DARWIN_OVERRIDE(SWIFT_SYSTEM, "_" SYSTEM "6_write_16retryOnInterrupts6ResultOySiAA5ErrnoVGSW_SbtF", fd_write)

static SWIFT system_result fd_seek(int64_t offset, int32_t whence, int32_t fd) {
    return result_of(shim_lseek(fd, offset, whence));
}
DARWIN_OVERRIDE(SWIFT_SYSTEM, "_" SYSTEM "5_seek6offset4froms6ResultOys5Int64VAA5ErrnoVGAJ_AC10SeekOriginVtF", fd_seek)

// The read end in the low half of the value, the write end in the high one.
static SWIFT system_result fd_pipe(void) {
    int fds[2];
    if (shim_pipe(fds) != 0) {
        return (system_result){errno, true};
    }
    return (system_result){(int64_t)((uint64_t)(uint32_t)fds[1] << 32 | (uint32_t)fds[0]), false};
}
DARWIN_OVERRIDE(SWIFT_SYSTEM, "_" SYSTEM "5_pipes6ResultOyAC7readEnd_AC05writeG0tAA5ErrnoVGyFZ", fd_pipe)

// _duplicate(as:retryOnInterrupt:); the target is an optional descriptor whose tag is the byte above it.
static SWIFT uint64_t fd_duplicate(uint64_t target, bool retry, int32_t fd) {
    bool has_target = (target >> 32 & 0xff) != 1;
    int result;
    do {
        result = has_target ? shim_dup2(fd, (int)(uint32_t)target) : shim_dup(fd);
    } while (retried(retry, result));
    return packed_result_of(result);
}
DARWIN_OVERRIDE(SWIFT_SYSTEM, "_" SYSTEM "10_duplicate2as16retryOnInterrupts6ResultOyAcA5ErrnoVGACSg_SbtKF", fd_duplicate)

#define RESULT __attribute__((swift_indirect_result))
#define SELF __attribute__((swift_context))
#define ERROR __attribute__((swift_error_result))

typedef struct {
    void *object;
    void *buffer;
} box_pair;

typedef SWIFT box_pair (*alloc_error_function)(const void *type, const void *conformance, void *value, bool take);
typedef SWIFT const void *(*get_witness_table_function)(const void *conformance, const void *type,
                                                         const void *arguments);
typedef SWIFT void (*value_destroy_function)(void *value, const void *type);

static struct {
    void *library;
    const void *errno_type;
    const void *errno_error;
    alloc_error_function alloc_error;
} system;

static pthread_once_t system_once = PTHREAD_ONCE_INIT;

static void system_load(void) {
    system.library = dlopen(SWIFT_SYSTEM, RTLD_LAZY | RTLD_LOCAL);
    system.errno_type = dlsym(system.library, "$s6System5ErrnoVN");
    get_witness_table_function get_witness_table = dlsym(RTLD_DEFAULT, "swift_getWitnessTable");
    system.errno_error = get_witness_table(dlsym(system.library, "$s6System5ErrnoVs5ErrorAAMc"), system.errno_type,
                                           nullptr);
    system.alloc_error = dlsym(RTLD_DEFAULT, "swift_allocError");
}

static void *system_original(const char *name) {
    pthread_once(&system_once, system_load);
    return dlsym(system.library, name);
}

// An Errno error box, as `throw Errno(rawValue: code)` makes.
static void *errno_error(int code) {
    pthread_once(&system_once, system_load);
    box_pair pair = system.alloc_error(system.errno_type, system.errno_error, nullptr, false);
    *(int32_t *)pair.buffer = code;
    return pair.object;
}

// closeAfter(_:), generic over the result of the closure, which both return indirectly.
typedef SWIFT void (*body_function)(void *result RESULT, void *context SELF, void **error ERROR);

// A method of a struct takes no context; clang wants one before the error register.
static SWIFT void fd_close_after(void *result RESULT, body_function body, void *context, int32_t fd,
                                 const void *type, void *unused SELF, void **error ERROR) {
    (void)unused;
    body(result, context, error);
    if (*error != nullptr) {
        shim_close(fd);
        return;
    }
    if (shim_close(fd) != 0) {
        int code = errno;
        const uintptr_t *witnesses = ((const uintptr_t *const *)type)[-1];
        ((value_destroy_function)witnesses[1])(result, type);
        *error = errno_error(code);
    }
}
DARWIN_OVERRIDE(SWIFT_SYSTEM, "_" SYSTEM "10closeAfteryxxyKXEKlF", fd_close_after)

// _writeAll(_:) and _writeAll(toAbsoluteOffset:_:) over any sequence of bytes: the host library writes them to the host
// descriptor of the file.
typedef SWIFT system_result (*write_all_function)(const void *bytes, int32_t fd, const void *type,
                                                  const void *sequence);
typedef SWIFT system_result (*write_all_at_function)(int64_t offset, const void *bytes, int32_t fd, const void *type,
                                                     const void *sequence);

static SWIFT system_result fd_write_all(const void *bytes, int32_t fd, const void *type, const void *sequence) {
    static write_all_function original;
    if (original == nullptr) {
        original = (write_all_function)system_original(SYSTEM "9_writeAllys6ResultOySiAA5ErrnoVGxSTRzs5UInt8V7Element"
                                                               "RtzlF");
    }
    int host = darwin_fd_host(fd);
    return host < 0 ? (system_result){EBADF, true} : original(bytes, host, type, sequence);
}
DARWIN_OVERRIDE(SWIFT_SYSTEM, "_" SYSTEM "9_writeAllys6ResultOySiAA5ErrnoVGxSTRzs5UInt8V7ElementRtzlF", fd_write_all)

static SWIFT system_result fd_write_all_at(int64_t offset, const void *bytes, int32_t fd, const void *type,
                                           const void *sequence) {
    static write_all_at_function original;
    if (original == nullptr) {
        original = (write_all_at_function)system_original(SYSTEM "9_writeAll16toAbsoluteOffset_s6ResultOySiAA5ErrnoVGs5"
                                                                 "Int64V_xtSTRzs5UInt8V7ElementRtzlF");
    }
    int host = darwin_fd_host(fd);
    return host < 0 ? (system_result){EBADF, true} : original(offset, bytes, host, type, sequence);
}
DARWIN_OVERRIDE(SWIFT_SYSTEM,
                "_" SYSTEM "9_writeAll16toAbsoluteOffset_s6ResultOySiAA5ErrnoVGs5Int64V_xtSTRzs5UInt8V7ElementRtzlF",
                fd_write_all_at)
