#include "runner/shim.h"

#include "runner/process/process.h"
#include "runner/system/sysctl.h"

#include <signal.h>
#include <stdarg.h>
#include <string.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/sysctl.h>
#include <sys/ucred.h>
#include <sys/un.h>
#include <unistd.h>
#ifdef DARWIN_WORKER
#include "worker/signals.h"

#define darwin_sigaction guest_sigaction
#define shim_pthread_sigmask guest_sigmask
#else
int darwin_sigaction(int sig, const struct sigaction *action, struct sigaction *old);
int shim_pthread_sigmask(int how, const sigset_t *set, sigset_t *old);
#endif

// Functions of the system that read or write memory of the program themselves.

int shim___getlogin(char *name, size_t size);
int shim_getsockopt(int fd, int level, int name, void *value, socklen_t *length);
int shim___sigsuspend(sigset_t mask);
extern int cancel_sigsuspend(sigset_t mask) __asm__("cancel_shim___sigsuspend");
int shim___sysctl(int *name, u_int length, void *old, size_t *old_size, void *new_value, size_t new_size);
int shim___sysctlbyname(const char *name, size_t length, void *old, size_t *old_size, void *new_value, size_t new_size);

static int shim_getlogin_r(char *name, size_t size) {
    char login[MAXLOGNAME];
    if (shim___getlogin(login, sizeof(login)) != 0) {
        return errno;
    }
    return strlcpy(name, login, size) < size ? 0 : ERANGE;
}
DARWIN_SHIM(getlogin_r)

static int shim_getpeereid(int fd, uid_t *uid, gid_t *gid) {
    struct xucred peer;
    socklen_t size = sizeof(peer);
    if (shim_getsockopt(fd, SOL_LOCAL, LOCAL_PEERCRED, &peer, &size) != 0) {
        return -1;
    }
    *uid = peer.cr_uid;
    *gid = peer.cr_gid;
    return 0;
}
DARWIN_SHIM(getpeereid)

static int shim_sigaction(int sig, const struct sigaction *action, struct sigaction *old) {
    if (sig <= 0 || sig >= NSIG || sig == SIGKILL || sig == SIGSTOP) {
        return shim_fail(EINVAL);
    }
    struct sigaction next;
    if (action) {
        next = *action;
    }
    return darwin_sigaction(sig, action ? &next : nullptr, old);
}
DARWIN_SHIM(sigaction)

// The signals whose handlers from signal(3) interrupt system calls.
#ifdef DARWIN_WORKER
__attribute__((section("__GUEST,__bss")))
#endif
static _Atomic sigset_t interrupting;

static sig_t shim_signal(int sig, sig_t handler) {
    bool interrupts = sig > 0 && sig < NSIG && (interrupting & sigmask(sig));
    struct sigaction action = {.sa_handler = handler, .sa_flags = interrupts ? 0 : SA_RESTART}, old;
    return darwin_sigaction(sig, &action, &old) ? SIG_ERR : old.sa_handler;
}
DARWIN_SHIM(signal)
DARWIN_SHIM_AS(bsd_signal, shim_signal)

static int shim_siginterrupt(int sig, int interrupt) {
    struct sigaction action;
    if (darwin_sigaction(sig, nullptr, &action)) {
        return -1;
    }
    if (interrupt) {
        interrupting |= sigmask(sig);
        action.sa_flags &= ~SA_RESTART;
    } else {
        interrupting &= ~sigmask(sig);
        action.sa_flags |= SA_RESTART;
    }
    return darwin_sigaction(sig, &action, nullptr);
}
DARWIN_SHIM(siginterrupt)

static int shim_sigignore(int sig) {
    struct sigaction action = {.sa_handler = SIG_IGN};
    return darwin_sigaction(sig, &action, nullptr);
}
DARWIN_SHIM(sigignore)

static sig_t shim_sigset(int sig, sig_t handler) {
    sigset_t mask = 0, previous;
    sigaddset(&mask, sig);
    struct sigaction action = {.sa_handler = handler}, old;
    bool hold = handler == SIG_HOLD;
    if (darwin_sigaction(sig, hold ? nullptr : &action, &old) ||
        shim_pthread_sigmask(hold ? SIG_BLOCK : SIG_UNBLOCK, &mask, &previous)) {
        return SIG_ERR;
    }
    return sigismember(&previous, sig) ? SIG_HOLD : old.sa_handler;
}
DARWIN_SHIM(sigset)

static int shim_sigsuspend(const sigset_t *mask) {
    return cancel_sigsuspend(mask ? *mask : 0);
}

static int plain_sigsuspend(const sigset_t *mask) {
    return shim___sigsuspend(mask ? *mask : 0);
}
DARWIN_SHIM_CANCELABLE(sigsuspend, plain_sigsuspend)

static int shim_sigvec(int sig, const struct sigvec *vector, struct sigvec *old) {
    struct sigaction action, previous;
    if (vector) {
        action = (struct sigaction){.sa_handler = vector->sv_handler,
                                    .sa_mask = (sigset_t)vector->sv_mask,
                                    .sa_flags = vector->sv_flags ^ SV_INTERRUPT};
    }
    if (shim_sigaction(sig, vector ? &action : nullptr, &previous) != 0) {
        return -1;
    }
    if (old) {
        *old = (struct sigvec){.sv_handler = previous.sa_handler,
                               .sv_mask = (int)previous.sa_mask,
                               .sv_flags = previous.sa_flags ^ SV_INTERRUPT};
    }
    return 0;
}
DARWIN_SHIM(sigvec)

int shim_sysctl(int *name, u_int length, void *old, size_t *old_size, void *new_value, size_t new_size) {
    // The C library answers these on its own.
    return name[0] == CTL_USER ? sysctl(name, length, old, old_size, new_value, new_size)
                               : shim___sysctl(name, length, old, old_size, new_value, new_size);
}
DARWIN_SHIM(sysctl)

int shim_sysctlbyname(const char *name, void *old, size_t *old_size, void *new_value, size_t new_size) {
    return shim___sysctlbyname(name, strlen(name), old, old_size, new_value, new_size);
}
DARWIN_SHIM(sysctlbyname)

static int shim_sysctlnametomib(const char *name, int *mib, size_t *size) {
    *size *= sizeof(*mib);
    int result = shim_sysctl((int[]){CTL_UNSPEC, 3}, 2, mib, size, (void *)name, strlen(name));
    *size /= sizeof(*mib);
    return result;
}
DARWIN_SHIM(sysctlnametomib)

// MARK: - System calls

void darwin_system_call_make(darwin_system_call *call) {
    int saved = errno;
    darwin_system_call_prepare(call);
    if (!call->error) {
        darwin_system_call_invoke(call);
    }
    errno = saved;
}

static intptr_t shim_syscall(int number, ...) {
    darwin_system_call call = {.number = number};
    uintptr_t *arguments = call.arguments;
    va_list list;
    va_start(list, number);
    for (size_t index = 0; index < sizeof(call.arguments) / sizeof(*call.arguments); ++index) {
        arguments[index] = va_arg(list, uintptr_t);
    }
    va_end(list);
    if (number == SYS_syscall) {
        return shim_fail(ENOSYS);
    }
    int saved = errno;
    darwin_system_call_prepare(&call);
    if (!call.target) {
        return gate_wait(arguments[0], arguments[1], arguments[2], arguments[3], arguments[4], arguments[5],
                         arguments[6], arguments[7], number);
    }
    if (!call.error) {
        darwin_system_call_invoke(&call);
    }
    errno = saved;
    return call.error ? shim_fail(call.error) : (intptr_t)call.values[0];
}
DARWIN_SHIM(syscall)
