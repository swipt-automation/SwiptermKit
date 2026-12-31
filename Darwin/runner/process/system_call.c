#include "runner/process/process.h"

#include "runner/loader/symbols.h"
#include "runner/shim.h"
#include "shared/common.h"
#include "shared/system_call.h"

#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <sys/syscall.h>

enum : size_t { ARGUMENTS = 8 };

typedef struct {
    uintptr_t values[2];
    int error;
} result;

typedef struct {
    const char *name;
    // A variadic function takes the arguments after these on the stack.
    uint8_t fixed;
    // Whether it returns more than an int.
    bool wide;
} function;

#define CALL(number, ...) [SYS_##number] = {.name = #number, __VA_ARGS__}
#define CALL_AS(number, name_, ...) [SYS_##number] = {.name = name_, __VA_ARGS__}
#define CANCELABLE(number, ...) CALL(number, __VA_ARGS__), CALL_AS(number##_nocancel, #number, __VA_ARGS__)

// The functions that take what the system calls do.
static const function functions[] = {
    CALL_AS(exit, "_exit"),
    CANCELABLE(read, .wide = true),
    CANCELABLE(write, .wide = true),
    CALL_AS(open, "__open"),
    CALL_AS(open_nocancel, "__open"),
    CANCELABLE(close),
    CANCELABLE(wait4),
    CALL(link),
    CALL(unlink),
    CALL(chdir),
    CALL(fchdir),
    CALL(mknod),
    CALL(chmod),
    CALL(chown),
    CALL(getpid),
    CALL(setuid),
    CALL(getuid),
    CALL(geteuid),
    CALL(ptrace),
    CANCELABLE(recvmsg, .wide = true),
    CANCELABLE(sendmsg, .wide = true),
    CANCELABLE(recvfrom, .wide = true),
    CANCELABLE(accept),
    CALL(getpeername),
    CALL(getsockname),
    CALL(access),
    CALL(chflags),
    CALL(fchflags),
    CALL(sync),
    CALL(kill),
    CALL(fork),
    CALL_AS(vfork, "fork"),
    CALL(pipe),
    CALL(sigaction),
    CANCELABLE(sigsuspend),
    CALL_AS(getlogin, "getlogin_r"),
    CALL(getppid),
    CALL(dup),
    CALL(getegid),
    CALL(getgid),
    CALL(sigprocmask),
    CALL_AS(__pthread_sigmask, "sigprocmask"),
    CALL(setlogin),
    CALL(sigaltstack),
    CALL(ioctl, .fixed = 2),
    CALL(symlink),
    CALL(readlink, .wide = true),
    CALL(execve),
    CALL(umask),
    CALL(chroot),
    CANCELABLE(msync),
    CALL(munmap),
    CALL(mprotect),
    CALL(madvise),
    CALL(getgroups),
    CALL(setgroups),
    CALL_AS(initgroups, "setgroups"),
    CALL(getpgrp),
    CALL(setpgid),
    CALL(setitimer),
    CALL(getitimer),
    CALL(getdtablesize),
    CALL(dup2),
    CALL_AS(fcntl, "__fcntl"),
    CALL_AS(fcntl_nocancel, "__fcntl"),
    CANCELABLE(select),
    CANCELABLE(pselect),
    CANCELABLE(poll),
    CANCELABLE(fsync),
    CALL(fdatasync),
    CALL(setpriority),
    CALL(getpriority),
    CALL(socket),
    CALL(socketpair),
    CANCELABLE(connect),
    CALL(connectx),
    CALL(bind),
    CALL(listen),
    CALL(setsockopt),
    CALL(getsockopt),
    CALL(getrusage),
    CANCELABLE(readv, .wide = true),
    CANCELABLE(writev, .wide = true),
    CANCELABLE(preadv, .wide = true),
    CANCELABLE(pwritev, .wide = true),
    CALL(settimeofday),
    CALL(fchown),
    CALL(fchmod),
    CALL(setreuid),
    CALL(setregid),
    CALL(rename),
    CALL(flock),
    CALL(mkfifo),
    CANCELABLE(sendto, .wide = true),
    CALL(mkdir),
    CALL(rmdir),
    CALL(utimes),
    CALL(futimes),
    CALL(setsid),
    CALL(pipe2),
    CALL(dup3),
    CALL(getpgid),
    CALL(getsid),
    CANCELABLE(pread, .wide = true),
    CANCELABLE(pwrite, .wide = true),
    CALL(unmount),
    CALL(csops),
    CALL(csops_audittoken),
    CANCELABLE(waitid),
    CALL(setgid),
    CALL(setegid),
    CALL(seteuid),
    CALL(pathconf, .wide = true),
    CALL(fpathconf, .wide = true),
    CALL(getrlimit),
    CALL(setrlimit),
    CALL(mmap, .wide = true),
    CALL(lseek, .wide = true),
    CALL(truncate),
    CALL(ftruncate),
    CALL(sysctl),
    CALL(sysctlbyname),
    CALL(fchflagsat),
    CALL(open_dprotected_np, .fixed = 4),
    CALL(openat_dprotected_np, .fixed = 5),
    CALL(getattrlist),
    CALL(setattrlist),
    CALL(getdirentriesattr),
    CALL(exchangedata),
    CALL(searchfs),
    CALL(fgetattrlist),
    CALL(fsetattrlist),
    CALL(getattrlistbulk),
    CALL(getattrlistat),
    CALL(setattrlistat),
    CALL(getxattr, .wide = true),
    CALL(fgetxattr, .wide = true),
    CALL(setxattr),
    CALL(fsetxattr),
    CALL(removexattr),
    CALL(fremovexattr),
    CALL(listxattr, .wide = true),
    CALL(flistxattr, .wide = true),
    CALL(fsctl),
    CALL(ffsctl),
    CALL(fsctlat),
    CALL(shm_open, .fixed = 2),
    CALL(shm_unlink),
    CALL(aio_read),
    CALL(aio_write),
    CALL(aio_readv),
    CALL(aio_writev),
    CALL(aio_fsync),
    CALL(lio_listio),
    CALL(issetugid),
    CALL_AS(proc_info, "__proc_info"),
    CALL(sendfile),
    CALL(stat64),
    CALL(fstat64),
    CALL(lstat64),
    CALL(fstatat64),
    CALL_AS(getdirentries64, "__getdirentries64", .wide = true),
    CALL(statfs64),
    CALL(fstatfs64),
    CALL(getfsstat64),
    CALL(__pthread_chdir),
    CALL(__pthread_fchdir),
    CALL(getauid),
    CALL(setauid),
    CALL(getaudit_addr),
    CALL(setaudit_addr),
    CALL(kqueue),
    CALL(kevent),
    CALL(kevent64),
    CALL(kevent_qos),
    CALL(lchown),
    CALL(fsgetpath, .wide = true),
    CALL(fsgetpath_ext, .wide = true),
    CALL(fileport_makeport),
    CALL(fileport_makefd),
    CALL(guarded_open_np, .fixed = 4),
    CALL(guarded_open_dprotected_np, .fixed = 6),
    CALL(guarded_close_np),
    CALL(guarded_kqueue_np),
    CALL(guarded_write_np, .wide = true),
    CALL(guarded_pwrite_np, .wide = true),
    CALL(guarded_writev_np, .wide = true),
    CALL(change_fdguard_np),
    CALL(openbyid_np),
    CALL(clonefileat),
    CALL(fclonefileat),
    CALL_AS(openat, "__openat"),
    CALL_AS(openat_nocancel, "__openat"),
    CALL(renameat),
    CALL(renameatx_np),
    CALL(faccessat),
    CALL(fchmodat),
    CALL(fchownat),
    CALL(linkat),
    CALL(unlinkat),
    CALL(readlinkat, .wide = true),
    CALL(freadlink, .wide = true),
    CALL(symlinkat),
    CALL(mkdirat),
    CALL(mkfifoat),
    CALL(mknodat),
    CALL(recvmsg_x, .wide = true),
    CALL(sendmsg_x, .wide = true),
};

static result call_kernel(int number, const uintptr_t arguments[static ARGUMENTS]) {
    register uintptr_t x0 __asm__("x0") = arguments[0];
    register uintptr_t x1 __asm__("x1") = arguments[1];
    register uintptr_t x2 __asm__("x2") = arguments[2];
    register uintptr_t x3 __asm__("x3") = arguments[3];
    register uintptr_t x4 __asm__("x4") = arguments[4];
    register uintptr_t x5 __asm__("x5") = arguments[5];
    register uintptr_t x6 __asm__("x6") = arguments[6];
    register uintptr_t x7 __asm__("x7") = arguments[7];
    register intptr_t x16 __asm__("x16") = number;
    uint32_t failed;
    // Mach traps leave the carry flag alone.
    __asm__ volatile("cmn xzr, xzr\n"
                     "svc #0x80\n"
                     "cset %w0, cs"
                     : "=r"(failed), "+r"(x0), "+r"(x1)
                     : "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x6), "r"(x7), "r"(x16)
                     : "x17", "cc", "memory");
    return failed ? (result){.error = (int)x0} : (result){.values = {x0, x1}};
}

static result invoke(uintptr_t address, function kind, const uintptr_t arguments[static ARGUMENTS]) {
    uintptr_t (*target)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t,
                        uintptr_t, uintptr_t) = (void *)address;
    errno = 0;
    uintptr_t value = target(arguments[0], arguments[1], arguments[2], arguments[3], arguments[4], arguments[5],
                             arguments[6], arguments[7], arguments[kind.fixed], arguments[kind.fixed + 1]);
    if (!kind.wide) {
        value = (uint32_t)value;
    }
    if (value == (kind.wide ? UINTPTR_MAX : UINT32_MAX) && errno) {
        return (result){.error = errno};
    }
    return (result){.values = {value}};
}

static result call(int number, const uintptr_t arguments[static ARGUMENTS]);

// Some take their arguments in another form than the functions, or return more.
static result call_function(int number, uintptr_t address, const uintptr_t arguments[static ARGUMENTS]) {
    uintptr_t adapted[ARGUMENTS] = {arguments[0], arguments[1], arguments[2]};
    switch (number) {
    case SYS_fork:
    case SYS_vfork: {
        result out = invoke(address, (function){}, arguments);
        // The child gets its own identifier.
        return out.error || out.values[0] ? out : (result){.values = {call(SYS_getpid, arguments).values[0], true}};
    }
    case SYS_pipe: {
        int fds[2];
        adapted[0] = (uintptr_t)fds;
        result out = invoke(address, (function){}, adapted);
        return out.error ? out : (result){.values = {(uint32_t)fds[0], (uint32_t)fds[1]}};
    }
    case SYS_sigaction: {
        const struct __sigaction *raw = (const void *)arguments[1];
        struct sigaction action;
        if (raw) {
            action = (struct sigaction){
                .__sigaction_u = raw->__sigaction_u, .sa_mask = raw->sa_mask, .sa_flags = raw->sa_flags};
            adapted[1] = (uintptr_t)&action;
        }
        return invoke(address, (function){}, adapted);
    }
    case SYS_sigsuspend:
    case SYS_sigsuspend_nocancel: {
        sigset_t mask = (sigset_t)arguments[0];
        adapted[0] = (uintptr_t)&mask;
        return invoke(address, (function){}, adapted);
    }
    case SYS_getlogin:
        return (result){.error = (int)invoke(address, (function){}, arguments).values[0]};
    case SYS_sysctlbyname: {
        char name[MAXPATHLEN];
        if (arguments[1] >= sizeof(name)) {
            return (result){.error = ENAMETOOLONG};
        }
        memcpy(name, (const void *)arguments[0], arguments[1]);
        name[arguments[1]] = '\0';
        adapted[0] = (uintptr_t)name;
        memcpy(&adapted[1], &arguments[2], 4 * sizeof(*adapted));
        return invoke(address, (function){}, adapted);
    }
    default:
        return invoke(address, functions[number], arguments);
    }
}

static result call(int number, const uintptr_t arguments[static ARGUMENTS]) {
    if (number == SYS_syscall) {
        uintptr_t shifted[ARGUMENTS] = {};
        memcpy(shifted, &arguments[1], (ARGUMENTS - 1) * sizeof(*shifted));
        return (int)arguments[0] > 0 ? call((int)arguments[0], shifted) : (result){.error = ENOSYS};
    }
    const char *name =
        number > 0 && (size_t)number < sizeof(functions) / sizeof(*functions) ? functions[number].name : nullptr;
    int saved = errno;
    uintptr_t address;
    result out = name && darwin_shim_lookup(name, &address) ? call_function(number, address, arguments)
                                                            : call_kernel(number, arguments);
    errno = saved;
    return out;
}

static intptr_t shim_syscall(int number, ...) {
    uintptr_t arguments[ARGUMENTS];
    va_list list;
    va_start(list, number);
    for (size_t index = 0; index < ARGUMENTS; ++index) {
        arguments[index] = va_arg(list, uintptr_t);
    }
    va_end(list);
    result out = call(number, arguments);
    return out.error ? shim_fail(out.error) : (intptr_t)out.values[0];
}
DARWIN_SHIM(syscall)

// MARK: - Traps

// Lies at the top of the stack that the function runs on, because a goroutine or an alternate signal stack may be too
// small for it.
typedef struct {
    int number;
    result result;
    _STRUCT_ARM_THREAD_STATE64 state;
    _STRUCT_ARM_NEON_STATE64 neon;
} frame;

enum : size_t {
    STACK_SIZE = 512 << 10,
    IDLE_STACKS = 16,
};

static _Atomic(uintptr_t) idle_stacks[IDLE_STACKS];

static uintptr_t take_stack(void) {
    for (size_t index = 0; index < IDLE_STACKS; ++index) {
        uintptr_t stack = atomic_exchange_explicit(&idle_stacks[index], 0, memory_order_acquire);
        if (stack) {
            return stack;
        }
    }
    void *stack = mmap(nullptr, STACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (stack == MAP_FAILED) {
        return 0;
    }
    mprotect(stack, DARWIN_PAGE_SIZE, PROT_NONE);
    return (uintptr_t)stack;
}

static void give_stack(uintptr_t stack) {
    for (size_t index = 0; index < IDLE_STACKS; ++index) {
        uintptr_t expected = 0;
        if (atomic_compare_exchange_strong_explicit(&idle_stacks[index], &expected, stack, memory_order_release,
                                                    memory_order_relaxed)) {
            return;
        }
    }
    munmap((void *)stack, STACK_SIZE);
}

extern void system_call_enter(void);
extern void system_call_leave(void);

void system_call_run(frame *frame);

__attribute__((used)) void system_call_run(frame *frame) {
    frame->result = call(frame->number, (const uintptr_t *)frame->state.__x);
}

__asm__(".text\n"
        ".p2align 2\n"
        "_system_call_enter:\n"
        "    mov x0, sp\n"
        "    bl _system_call_run\n"
        "_system_call_leave:\n"
        "    udf #0\n");

static void finish(_STRUCT_ARM_THREAD_STATE64 *state, int number, result out) {
    enum : uint32_t { CARRY = 1 << 29 };

    state->__x[0] = out.error ? (uintptr_t)out.error : out.values[0];
    state->__x[1] = out.values[1];
    // Mach traps leave the flags alone.
    if (number >= 0) {
        state->__cpsr = (state->__cpsr & ~CARRY) | (out.error ? CARRY : 0);
    }
    state->__pc += sizeof(uint32_t);
}

bool darwin_system_call_trap(ucontext_t *context) {
    _STRUCT_ARM_THREAD_STATE64 *state = &context->uc_mcontext->__ss;
    if (state->__pc == (uintptr_t)system_call_leave) {
        uintptr_t end = state->__sp + sizeof(frame);
        const frame *done = (const void *)state->__sp;
        *state = done->state;
        context->uc_mcontext->__ns = done->neon;
        finish(state, done->number, done->result);
        give_stack(end - STACK_SIZE);
        return true;
    }
    if (*(const uint32_t *)state->__pc != DARWIN_SYSTEM_CALL_TRAP) {
        return false;
    }
    int number = (int)state->__x[16];
    uintptr_t stack = take_stack();
    if (!stack) {
        finish(state, number, (result){.error = ENOMEM});
        return true;
    }
    frame *next = (frame *)(stack + STACK_SIZE) - 1;
    next->number = number;
    next->state = *state;
    next->neon = context->uc_mcontext->__ns;
    state->__sp = (uintptr_t)next;
    state->__pc = (uintptr_t)system_call_enter;
    return true;
}
