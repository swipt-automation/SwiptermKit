#include "darwin_internal.h"
#include "darwin_libc.h"

#include <errno.h>
#include <execinfo.h>
#include <mach/mach.h>
#include <mach/mach_error.h>
#include <os/log.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <syslog.h>
#include <unistd.h>
#include <utmpx.h>

// MARK: - Logging

void shim_openlog(const char *identity, int options, int facility) {
    (void)identity;
    (void)options;
    (void)facility;
}
DARWIN_SHIM(openlog)

void shim_closelog(void) {
}
DARWIN_SHIM(closelog)

void shim_vsyslog(int priority, const char *format, va_list arguments) {
    (void)priority;
    (void)format;
    (void)arguments;
}
DARWIN_SHIM(vsyslog)

void shim_syslog(int priority, const char *format, ...) {
    (void)priority;
    (void)format;
}
DARWIN_SHIM(syslog)
// The variant that macOS headers select, which iOS lacks.
DARWIN_SHIM_AS(syslog$DARWIN_EXTSN, shim_syslog)

int shim_setlogmask(int mask) {
    return mask;
}
DARWIN_SHIM(setlogmask)

// MARK: - Login records

void shim_setutxent(void) {
}
DARWIN_SHIM(setutxent)

void shim_endutxent(void) {
}
DARWIN_SHIM(endutxent)

struct utmpx *shim_getutxent(void) {
    return nullptr;
}
DARWIN_SHIM(getutxent)

int shim_utmpxname(const char *path) {
    (void)path;
    return 1;
}
DARWIN_SHIM(utmpxname)

struct utmpx *shim_getutxline(const struct utmpx *line) {
    (void)line;
    return nullptr;
}
DARWIN_SHIM(getutxline)

struct utmpx *shim_pututxline(const struct utmpx *record) {
    (void)record;
    errno = EPERM;
    return nullptr;
}
DARWIN_SHIM(pututxline)

void shim_setutxent_wtmp(int forward) {
    (void)forward;
}
DARWIN_SHIM(setutxent_wtmp)

void shim_endutxent_wtmp(void) {
}
DARWIN_SHIM(endutxent_wtmp)

struct utmpx *shim_getutxent_wtmp(void) {
    return nullptr;
}
DARWIN_SHIM(getutxent_wtmp)

int shim_wtmpxname(const char *path) {
    (void)path;
    return 1;
}
DARWIN_SHIM(wtmpxname)

struct ttyent *shim_getttynam(const char *name) {
    (void)name;
    return nullptr;
}
DARWIN_SHIM(getttynam)

// MARK: - Scheduling

int shim_getpriority(int which, id_t who) {
    (void)which;
    (void)who;
    errno = 0;
    return 0;
}
DARWIN_SHIM(getpriority)

int shim_setpriority(int which, id_t who, int priority) {
    (void)which;
    (void)who;
    (void)priority;
    return 0;
}
DARWIN_SHIM(setpriority)

// MARK: - Process information

int shim_proc_pidpath(int pid, void *buffer, uint32_t size) {
    darwin_process *process = darwin_process_current();
    if (pid != process->pid) {
        errno = ESRCH;
        return 0;
    }
    const char *path = darwin_libc_current()->executable_path;
    size_t length = strlen(path);
    if (length + 1 > size) {
        errno = ENOMEM;
        return 0;
    }
    memcpy(buffer, path, length + 1);
    return (int)length;
}
DARWIN_SHIM(proc_pidpath)

int shim_proc_pidinfo(int pid, int flavor, uint64_t argument, void *buffer, int size) {
    (void)pid;
    (void)flavor;
    (void)argument;
    (void)buffer;
    (void)size;
    errno = ESRCH;
    return 0;
}
DARWIN_SHIM(proc_pidinfo)

int shim_proc_regionfilename(int pid, uint64_t address, void *buffer, uint32_t size) {
    (void)pid;
    (void)address;
    (void)buffer;
    (void)size;
    errno = ESRCH;
    return 0;
}
DARWIN_SHIM(proc_regionfilename)

int shim_proc_pid_rusage(int pid, int flavor, void **buffer) {
    (void)pid;
    (void)flavor;
    (void)buffer;
    errno = ESRCH;
    return -1;
}
DARWIN_SHIM(proc_pid_rusage)

int shim_kpersona_pidinfo(pid_t pid, void *info) {
    (void)pid;
    (void)info;
    errno = ESRCH;
    return -1;
}
DARWIN_SHIM(kpersona_pidinfo)

enum : int {
    PT_DENY_ATTACH = 31,
};

enum : unsigned int {
    CS_OPS_STATUS = 0,
    CS_VALID = 0x00000001,
    CS_SIGNED = 0x20000000,
};

int shim_csops(pid_t pid, unsigned int operation, void *buffer, size_t size) {
    (void)pid;
    if (operation != CS_OPS_STATUS || size < sizeof(uint32_t)) {
        errno = EINVAL;
        return -1;
    }
    *(uint32_t *)buffer = CS_VALID | CS_SIGNED;
    return 0;
}
DARWIN_SHIM(csops)

int shim_ptrace(int request, pid_t pid, caddr_t address, int data) {
    (void)pid;
    (void)address;
    (void)data;
    if (request == PT_DENY_ATTACH) {
        return 0;
    }
    errno = EPERM;
    return -1;
}
DARWIN_SHIM(ptrace)

void *shim__vprocmgr_detach_from_console(unsigned int flags) {
    (void)flags;
    return nullptr;
}
DARWIN_SHIM(_vprocmgr_detach_from_console)

char **shim_backtrace_symbols(void *const *addresses, int count) {
    enum : size_t { ENTRY = 2 + 16 + 1 };
    char **result = darwin_malloc((size_t)count * (sizeof(char *) + ENTRY));
    if (result == nullptr) {
        return nullptr;
    }
    char *text = (char *)(result + count);
    for (int index = 0; index < count; ++index) {
        result[index] = text + (size_t)index * ENTRY;
        snprintf(result[index], ENTRY, "0x%016lx", (unsigned long)addresses[index]);
    }
    return result;
}
DARWIN_SHIM(backtrace_symbols)

void shim_backtrace_symbols_fd(void *const *addresses, int count, int fd) {
    for (int index = 0; index < count; ++index) {
        char line[2 + 16 + 2];
        int length = snprintf(line, sizeof(line), "0x%016lx\n", (unsigned long)addresses[index]);
        (void)darwin_fd_write(fd, line, (size_t)length);
    }
}
DARWIN_SHIM(backtrace_symbols_fd)

// Walks the frame records of the guest stack, which the host unwinder rejects because it lies outside the host
// thread's stack. Frame records of the interpreter's native calls lie outside the stack and lead back into it.
int shim_backtrace(void **buffer, int size) {
    darwin_thread *thread = darwin_thread_current();
    uintptr_t low = thread->stack_top - thread->stack_size;
    const uintptr_t *frame = __builtin_frame_address(0);
    int count = 0;
    while (count < size) {
        bool record = darwin_interp_shadow_frame((uintptr_t)frame);
        if (!record && ((uintptr_t)frame < low || (uintptr_t)frame + 2 * sizeof(uintptr_t) > thread->stack_top)) {
            break;
        }
        uintptr_t address = darwin_strip_code(frame[1]);
        if (address == 0) {
            break;
        }
        if (!darwin_interp_return_address(address)) {
            buffer[count++] = (void *)address;
        }
        const uintptr_t *next = (const uintptr_t *)frame[0];
        if (next <= frame && !record && !darwin_interp_shadow_frame((uintptr_t)next)) {
            break;
        }
        frame = next;
    }
    return count;
}
DARWIN_SHIM(backtrace)

// MARK: - Mach

// Exception ports belong to the host process, whose crash handling must stay intact.
kern_return_t shim_task_set_exception_ports(task_t task, exception_mask_t mask, mach_port_t port, int behavior,
                                            thread_state_flavor_t flavor) {
    (void)task;
    (void)mask;
    (void)port;
    (void)behavior;
    (void)flavor;
    return KERN_SUCCESS;
}
DARWIN_SHIM(task_set_exception_ports)

kern_return_t shim_thread_set_exception_ports(thread_act_t thread, exception_mask_t mask, mach_port_t port,
                                              int behavior, thread_state_flavor_t flavor) {
    (void)thread;
    (void)mask;
    (void)port;
    (void)behavior;
    (void)flavor;
    return KERN_SUCCESS;
}
DARWIN_SHIM(thread_set_exception_ports)

kern_return_t shim_task_swap_exception_ports(task_t task, exception_mask_t mask, mach_port_t port, int behavior,
                                             thread_state_flavor_t flavor, exception_mask_array_t masks,
                                             mach_msg_type_number_t *count, exception_handler_array_t ports,
                                             exception_behavior_array_t behaviors,
                                             exception_flavor_array_t flavors) {
    (void)task;
    (void)mask;
    (void)port;
    (void)behavior;
    (void)flavor;
    (void)masks;
    (void)ports;
    (void)behaviors;
    (void)flavors;
    *count = 0;
    return KERN_SUCCESS;
}
DARWIN_SHIM(task_swap_exception_ports)

kern_return_t shim_task_read_for_pid(mach_port_t task, int pid, mach_port_t *target) {
    (void)task;
    (void)pid;
    (void)target;
    return KERN_FAILURE;
}
DARWIN_SHIM(task_read_for_pid)

kern_return_t shim_task_policy_set(task_t task, task_policy_flavor_t flavor, task_policy_t policy,
                                   mach_msg_type_number_t count) {
    (void)task;
    (void)flavor;
    (void)policy;
    (void)count;
    return KERN_SUCCESS;
}
DARWIN_SHIM(task_policy_set)

kern_return_t shim_host_kernel_version(host_t host, kernel_version_t version) {
    (void)host;
    strlcpy(version, darwin_identity_current()->kernel_version, sizeof(kernel_version_t));
    return KERN_SUCCESS;
}
DARWIN_SHIM(host_kernel_version)

void shim_mach_error(const char *message, mach_error_t error) {
    char line[1024];
    int length = snprintf(line, sizeof(line), "%s %s\n", message, mach_error_string(error));
    (void)darwin_fd_write(STDERR_FILENO, line, (size_t)length < sizeof(line) ? (size_t)length : sizeof(line) - 1);
}
DARWIN_SHIM(mach_error)

void shim_pthread_jit_write_protect_np(int enabled) {
    (void)enabled;
}
DARWIN_SHIM(pthread_jit_write_protect_np)

int shim_pthread_jit_write_protect_supported_np(void) {
    return 0;
}
DARWIN_SHIM(pthread_jit_write_protect_supported_np)

// Lazy binding never happens: every import is bound when the image loads.
[[noreturn]] void shim_dyld_stub_binder(void) {
    darwin_process_terminate(SIGBUS, "darwin: dyld_stub_binder called");
}
DARWIN_SHIM(dyld_stub_binder)

// MARK: - Unavailable frameworks

// iOS has no LDAP.framework; libcurl asks it for its API version when reporting its own.
int shim_ldap_get_option(void *ld, int option, void *value) {
    (void)ld;
    (void)option;
    (void)value;
    return -1;
}
DARWIN_SHIM(ldap_get_option)

// Guest log messages have no unified log to go to.
os_log_t shim_os_log_create(const char *subsystem, const char *category) {
    (void)subsystem;
    (void)category;
    return OS_LOG_DISABLED;
}
DARWIN_SHIM(os_log_create)
