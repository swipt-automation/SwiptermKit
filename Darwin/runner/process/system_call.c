#include "runner/process/process.h"

#include "runner/shim.h"
#include "shared/common.h"
#include "shared/copy.h"
#include "shared/gate.h"
#include "shared/system_call.h"

#include <errno.h>
#include <signal.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "shared/kernel_errno.h"

enum : size_t { ARGUMENTS = 8 };

typedef struct {
    const char *name;
    // A variadic function takes the arguments after these on the stack.
    uint8_t fixed;
    // Whether it returns more than an int.
    bool wide;
    // Whether the call is no cancellation point, unlike the function.
    bool plain;
} function;

#define CALL(number, ...) [SYS_##number] = {.name = #number, __VA_ARGS__}
#define CALL_AS(number, name_, ...) [SYS_##number] = {.name = name_, __VA_ARGS__}
#define CANCELABLE(number, ...)                                                                                        \
    CALL(number, __VA_ARGS__), CALL_AS(number##_nocancel, #number, .plain = true, __VA_ARGS__)

// The functions that take what the system calls do.
static const function functions[] = {
    CALL_AS(exit, "_exit"),
    CANCELABLE(read, .wide = true),
    CANCELABLE(write, .wide = true),
    CALL_AS(open, "__open"),
    CALL_AS(open_nocancel, "__open", .plain = true),
    CANCELABLE(close),
    CALL_AS(wait4, "__wait4"),
    CALL_AS(wait4_nocancel, "__wait4", .plain = true),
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
    CALL_AS(sigsuspend, "__sigsuspend"),
    CALL_AS(sigsuspend_nocancel, "__sigsuspend", .plain = true),
    CALL_AS(getlogin, "__getlogin"),
    CALL(getppid),
    CALL(dup),
    CALL(getegid),
    CALL(getgid),
    CALL(sigprocmask),
    CALL_AS(__pthread_sigmask, "sigprocmask"),
    CALL(setlogin),
    CALL_AS(sigaltstack, "__sigaltstack"),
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
    CALL_AS(fcntl_nocancel, "__fcntl", .plain = true),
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
    CALL_AS(sysctl, "__sysctl"),
    CALL_AS(sysctlbyname, "__sysctlbyname"),
    CALL(fchflagsat),
    CALL(open_dprotected_np, .fixed = 4),
    CALL(openat_dprotected_np, .fixed = 5),
    CALL(getattrlist),
    CALL(setattrlist),
    CALL(getdirentriesattr),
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
    CALL(clonefileat),
    CALL(fclonefileat),
    CALL_AS(openat, "__openat"),
    CALL_AS(openat_nocancel, "__openat", .plain = true),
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

static void invoke(darwin_system_call *call, uintptr_t address, function kind, const uintptr_t *arguments) {
    uintptr_t (*target)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t,
                        uintptr_t, uintptr_t) = (void *)address;
    uintptr_t value;
    int status =
        HOST_CALL((value = target(arguments[0], arguments[1], arguments[2], arguments[3], arguments[4], arguments[5],
                                  arguments[6], arguments[7], arguments[kind.fixed], arguments[kind.fixed + 1])),
                  (kind.wide ? (intptr_t)value : (int)value) == -1 ? -1 : 0);
    if (!kind.wide) {
        value = (uint32_t)value;
    }
    call->error = -status;
    call->values[0] = value;
}

static const char *name_of(int number) {
    // osfmk/kern/syscall_sw.c, mach_trap_table
    switch (number) {
#ifdef DARWIN_WORKER
    case -10:
        return "_kernelrpc_mach_vm_allocate_trap";
#endif
    case -12:
        return "_kernelrpc_mach_vm_deallocate_trap";
    case -14:
        return "_kernelrpc_mach_vm_protect_trap";
#ifdef DARWIN_WORKER
    case -15:
        return "_kernelrpc_mach_vm_map_trap";
#endif
    default:
        break;
    }
    return number > 0 && (size_t)number < sizeof(functions) / sizeof(*functions) ? functions[number].name : nullptr;
}

static bool find_function(int number, darwin_shim *shim) {
    const char *name = name_of(number);
    return name && darwin_shim_lookup(name, shim);
}

// Copies the action of sigaction(2), which its function takes in another form.
static bool adapt_action(darwin_system_call *call) {
    struct __sigaction raw;
    if (call->number != SYS_sigaction || !call->arguments[1]) {
        return true;
    }
    if (copy_bytes((const void *)call->arguments[1], &raw, sizeof(raw)).number) {
        call->error = EFAULT;
        return false;
    }
    call->action =
        (struct sigaction){.__sigaction_u = raw.__sigaction_u, .sa_mask = raw.sa_mask, .sa_flags = raw.sa_flags};
    return true;
}

void darwin_system_call_prepare(darwin_system_call *call) {
    darwin_shim shim;
    if (find_function(call->number, &shim)) {
        call->target = call->number > 0 && functions[call->number].plain && shim.plain ? shim.plain : shim.address;
        adapt_action(call);
    }
}
DARWIN_ENTRY(darwin_system_call_prepare)

// Some take their arguments in another form than the functions, or return more.
void darwin_system_call_invoke(darwin_system_call *call) {
    uintptr_t address = (uintptr_t)call->target;
    uintptr_t adapted[ARGUMENTS] = {call->arguments[0], call->arguments[1], call->arguments[2]};
    switch (call->number) {
    case SYS_fork:
    case SYS_vfork:
        invoke(call, address, (function){}, call->arguments);
        if (!call->error && !call->values[0]) {
            // The child gets its own identifier.
            call->values[0] = (uintptr_t)getpid();
            call->values[1] = true;
        }
        break;
    case SYS_pipe: {
        int fds[2];
        adapted[0] = (uintptr_t)fds;
        invoke(call, address, (function){}, adapted);
        if (!call->error) {
            call->values[0] = (uint32_t)fds[0];
            call->values[1] = (uint32_t)fds[1];
        }
        break;
    }
    case SYS_sigaction:
        adapted[1] = call->arguments[1] ? (uintptr_t)&call->action : 0;
        invoke(call, address, (function){}, adapted);
        break;
    default:
        invoke(call, address, call->number > 0 ? functions[call->number] : (function){}, call->arguments);
        if (call->number < 0) {
            // A Mach trap returns its error.
            call->error = 0;
        }
        break;
    }
}
DARWIN_UNGATED(darwin_system_call_invoke)

DARWIN_ENTRY(gate_wait)

// MARK: - Traps

// Lies at the top of the stack that the function runs on, because a goroutine or an alternate signal stack may be too
// small for it.
typedef struct {
    darwin_system_call call;
    // Whether the thread is in the kernel layer meanwhile.
    bool gated;
    _STRUCT_ARM_THREAD_STATE64 state;
    _STRUCT_ARM_NEON_STATE64 neon;
} frame;

static_assert(offsetof(frame, call) == 0);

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
    void *stack;
    if (HOST_CALL((stack = mmap(nullptr, STACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0)) ==
                          MAP_FAILED
                      ? -1
                      : 0) < 0) {
        return 0;
    }
    HOST_CALL(mprotect(stack, DARWIN_PAGE_SIZE, PROT_NONE));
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
    HOST_CALL(munmap((void *)stack, STACK_SIZE));
}

extern void system_call_enter(void);
extern void system_call_leave(void);

static void run(darwin_system_call *call) {
    const uintptr_t *arguments = call->arguments;
    if (!call->target) {
        intptr_t value;
        int status = HOST_CALL((value = gate_wait(arguments[0], arguments[1], arguments[2], arguments[3], arguments[4],
                                                  arguments[5], arguments[6], arguments[7], call->number)) == -1
                                   ? -1
                                   : 0);
        call->error = call->number >= 0 ? -status : 0;
        call->values[0] = (uintptr_t)value;
    } else if (adapt_action(call)) {
        darwin_system_call_invoke(call);
    }
}

__asm__(".text\n"
        ".p2align 2\n"
        "_system_call_enter:\n"
        "    mov x0, sp\n"
        "    blr x16\n"
        "_system_call_leave:\n"
        "    udf #0\n");

static void finish(_STRUCT_ARM_THREAD_STATE64 *state, const darwin_system_call *call) {
    enum : uint32_t { CARRY = 1 << 29 };

    state->__x[0] = call->error ? (uintptr_t)call->error : call->values[0];
    state->__x[1] = call->error ? 0 : call->values[1];
    // Mach traps leave the flags alone.
    if (call->number >= 0) {
        state->__cpsr = (state->__cpsr & ~CARRY) | (call->error ? CARRY : 0);
    }
    state->__pc += sizeof(uint32_t);
}

bool darwin_system_call_trap(uint32_t instruction, ucontext_t *context) {
    _STRUCT_ARM_THREAD_STATE64 *state = &context->uc_mcontext->__ss;
    if (state->__pc == (uintptr_t)system_call_leave) {
        uintptr_t end = state->__sp + sizeof(frame);
        const frame *done = (const void *)state->__sp;
        *state = done->state;
        context->uc_mcontext->__ns = done->neon;
        if (!done->gated || !darwin_gate_return(context, done->call.error)) {
            finish(state, &done->call);
        }
        give_stack(end - STACK_SIZE);
        return true;
    }
    if (darwin_gate_inside() || instruction != DARWIN_SYSTEM_CALL_TRAP) {
        return false;
    }
    int number = (int)state->__x[16];
    const uint64_t *arguments = state->__x;
    if (number == SYS_syscall) {
        number = (int)*arguments++;
        if (number <= 0 || number == SYS_syscall) {
            finish(state, &(darwin_system_call){.number = SYS_syscall, .error = ENOSYS});
            return true;
        }
    }
    darwin_gate_enter();
    uintptr_t stack = take_stack();
    if (!stack) {
        darwin_gate_leave();
        finish(state, &(darwin_system_call){.number = number, .error = ENOMEM});
        return true;
    }
    frame *next = (frame *)(stack + STACK_SIZE) - 1;
    darwin_shim shim = {};
    find_function(number, &shim);
    *next = (frame){.call = {.number = number, .target = shim.kernel}, .gated = shim.kernel || !shim.address};
    memcpy(next->call.arguments, arguments, sizeof(next->call.arguments));
    if (next->gated && number > 0 && shim.plain && shim.address != shim.plain && !functions[number].plain) {
        darwin_gate *gate = darwin_gate_current();
        gate->cancelable = true;
        atomic_signal_fence(memory_order_seq_cst);
        if (gate->cancel_pending && !gate->cancel_disabled) {
            gate->kicked = true;
        }
    }
    next->state = *state;
    next->neon = context->uc_mcontext->__ns;
    state->__sp = (uintptr_t)next;
    state->__x[16] = (uintptr_t)(next->gated ? run : darwin_hooks.system_call);
    state->__pc = (uintptr_t)system_call_enter;
    if (!next->gated) {
        darwin_gate_leave();
    }
    return true;
}
