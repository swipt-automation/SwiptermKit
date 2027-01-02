#include "worker/process.h"

#include "runner/process/credentials.h"
#include "runner/process/process.h"
#include "runner/runtime.h"
#include "shared/copy.h"
#include "shared/wait.h"
#include "worker/control.h"
#include "worker/program.h"
#include "worker/shim.h"
#include "worker/terminal.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

extern int __pthread_kill(mach_port_t thread, int signal);
extern int __pthread_sigmask(int how, const sigset_t *set, sigset_t *old);

enum : pid_t { PROCESS_INIT = 1 };

worker_process_state worker_process;
DARWIN_UNGATED(worker_process)

void process_attach(const darwin_assignment *assignment) {
    worker_process = (worker_process_state){
        .id = assignment->process,
        .parent = assignment->parent,
        .group = assignment->group,
        .session = assignment->session,
        .pty = assignment->pty,
        .broker = assignment->broker,
    };
    getrusage(RUSAGE_SELF, &worker_process.unrelated);
}
DARWIN_ENTRY(process_attach)

static int describe(pid_t process, darwin_process_info *info) {
    return darwin_client_process_info(worker_process.broker, process, info);
}

void process_refresh(void) {
    darwin_process_info info;
    if (describe(0, &info) == 0) {
        worker_process.parent = info.parent;
        worker_process.group = info.group;
        worker_process.session = info.session;
        worker_process.pty = info.pty;
    }
}

// MARK: - Identity

pid_t guest_getpid(void) {
    return worker_process.id;
}
DARWIN_ENTRY(guest_getpid)
WORKER_CALL_AS(getpid, guest_getpid)

pid_t guest_getppid(void) {
    return worker_process.parent;
}
DARWIN_ENTRY(guest_getppid)
WORKER_CALL_AS(getppid, guest_getppid)

pid_t guest_getpgrp(void) {
    return worker_process.group;
}
DARWIN_ENTRY(guest_getpgrp)
WORKER_CALL_AS(getpgrp, guest_getpgrp)

pid_t guest_getpgid(pid_t process) {
    if (!process || process == worker_process.id) {
        return worker_process.group;
    }
    darwin_process_info info;
    int error = describe(process, &info);
    return error ? shim_fail(error) : info.group;
}
DARWIN_ENTRY(guest_getpgid)
WORKER_CALL_AS(getpgid, guest_getpgid)

pid_t guest_getsid(pid_t process) {
    if (!process || process == worker_process.id) {
        return worker_process.session;
    }
    darwin_process_info info;
    int error = describe(process, &info);
    return error ? shim_fail(error) : info.session;
}
DARWIN_ENTRY(guest_getsid)
WORKER_CALL_AS(getsid, guest_getsid)

int guest_setpgid(pid_t process, pid_t group) {
    int error = darwin_client_set_group(worker_process.broker, process, group);
    if (error) {
        return shim_fail(error);
    }
    if (!process || process == worker_process.id) {
        worker_process.group = group ?: worker_process.id;
    }
    return 0;
}
DARWIN_ENTRY(guest_setpgid)
WORKER_CALL_AS(setpgid, guest_setpgid)

static int shim_setpgrp(void) {
    return guest_setpgid(0, 0);
}
WORKER_CALL(setpgrp)

pid_t guest_setsid(void) {
    pid_t session;
    int error = darwin_client_set_session(worker_process.broker, &session);
    if (error) {
        return shim_fail(error);
    }
    worker_process.group = worker_process.session = session;
    worker_process.pty = 0;
    return session;
}
DARWIN_ENTRY(guest_setsid)
WORKER_CALL_AS(setsid, guest_setsid)

// MARK: - Signals

int guest_kill(pid_t process, int signal) {
    if (signal < 0 || signal >= NSIG) {
        return shim_fail(EINVAL);
    }
    if (process == INT_MIN) {
        return shim_fail(ESRCH);
    }
    if (process == worker_process.id && !signals_blocked(signal) && signal != SIGKILL && signal != SIGSTOP &&
        signal != SIGCONT) {
        return signal ? signals_send(signal) : 0;
    }
    const darwin_cred *sender = darwin_cred_current();
    if (process > 0 && sender->uid) {
        darwin_cred target;
        if (darwin_pid_cred(process, &target) && !darwin_cred_can_signal(sender, &target) &&
            !(signal == SIGCONT && guest_getsid(process) == worker_process.session)) {
            return shim_fail(EPERM);
        }
    }
    int error = darwin_client_kill(worker_process.broker, process, signal);
    if (error) {
        return shim_fail(error);
    }
    if (signal) {
        // A signal that reaches the caller is delivered before kill(2) returns.
        signals_settle();
    }
    return 0;
}
DARWIN_ENTRY(guest_kill)
WORKER_CALL_AS(kill, guest_kill)

static int shim_worker_killpg(pid_t group, int signal) {
    if (group < 0 || group == PROCESS_INIT) {
        return shim_fail(ESRCH);
    }
    return guest_kill(-group, signal);
}
DARWIN_ENTRY(shim_worker_killpg)
WORKER_CALL_AS(killpg, shim_worker_killpg)

// MARK: - Children

// Takes the options of waitid(2).
static pid_t wait_child(pid_t process, int *status, int options, struct rusage *usage) {
    pid_t found;
    int value;
    struct rusage used = {};
    int error = darwin_client_wait(worker_process.broker, process, options, &found, &value, usage ? &used : nullptr);
    if (error) {
        return error == EINTR ? wait_interrupted() : shim_fail(error);
    }
    if (found) {
        // The SIGCHLD of the child must not come later than this.
        signals_settle();
    }
    if (found &&
        ((status && !copyout(&value, status, sizeof(value))) || (usage && !copyout(&used, usage, sizeof(used))))) {
        return -1;
    }
    return found;
}

static pid_t shim_wait4(pid_t process, int *status, int options, struct rusage *usage) {
    if (options & ~(WNOHANG | WUNTRACED | WCONTINUED)) {
        return shim_fail(EINVAL);
    }
    return wait_child(process, status,
                      WEXITED | (options & (WNOHANG | WCONTINUED)) | (options & WUNTRACED ? WSTOPPED : 0), usage);
}
DARWIN_ENTRY_CANCELABLE(shim_wait4)
WORKER_CALL_AS(wait4, shim_wait4)
WORKER_CALL_CANCELABLE_AS(__wait4, shim_wait4)

pid_t guest_waitpid(pid_t process, int *status, int options) {
    return shim_wait4(process, status, options, nullptr);
}
DARWIN_ENTRY_CANCELABLE(guest_waitpid)
WORKER_CALL_CANCELABLE_AS(waitpid, guest_waitpid)

static pid_t shim_wait3(int *status, int options, struct rusage *usage) {
    return shim_wait4(-1, status, options, usage);
}
WORKER_CALL(wait3)

static pid_t shim_wait(int *status) {
    return guest_waitpid(-1, status, 0);
}
WORKER_CALL_CANCELABLE(wait)

static int shim_waitid(idtype_t type, id_t id, siginfo_t *out, int options) {
    int events = WEXITED | WSTOPPED | WCONTINUED;
    if (!(options & events) || (options & ~(events | WNOHANG | WNOWAIT)) || type > P_PGID ||
        (type != P_ALL && (pid_t)id < 0)) {
        return shim_fail(EINVAL);
    }
    if (type != P_ALL && id <= PROCESS_INIT) {
        return shim_fail(ECHILD);
    }
    pid_t process = type == P_ALL ? -1 : type == P_PID ? (pid_t)id : -(pid_t)id;
    int status = 0;
    pid_t found = wait_child(process, &status, options, nullptr);
    if (found < 0) {
        return -1;
    }
    siginfo_t info = {};
    if (found) {
        info.si_signo = SIGCHLD;
        info.si_pid = found;
        if (WIFEXITED(status)) {
            info.si_code = CLD_EXITED;
            info.si_status = WEXITSTATUS(status);
        } else if (WIFSIGNALED(status)) {
            info.si_code = WCOREDUMP(status) ? CLD_DUMPED : CLD_KILLED;
            info.si_status = WTERMSIG(status);
        } else {
            info.si_code = WIFCONTINUED(status) ? CLD_CONTINUED : CLD_STOPPED;
            info.si_status = WSTOPSIG(status);
        }
    }
    return copyout(&info, out, sizeof(info)) ? 0 : -1;
}
WORKER_CALL_CANCELABLE(waitid)

// MARK: - Usage

void process_usage(struct rusage *usage) {
    const struct rusage *unrelated = &worker_process.unrelated, *previous = &worker_process.previous;
    getrusage(RUSAGE_SELF, usage);
    timersub(&usage->ru_utime, &unrelated->ru_utime, &usage->ru_utime);
    timeradd(&usage->ru_utime, &previous->ru_utime, &usage->ru_utime);
    timersub(&usage->ru_stime, &unrelated->ru_stime, &usage->ru_stime);
    timeradd(&usage->ru_stime, &previous->ru_stime, &usage->ru_stime);
    usage->ru_maxrss = MAX(usage->ru_maxrss, previous->ru_maxrss);
    for (ptrdiff_t index = 0; index <= &usage->ru_last - &usage->ru_first; ++index) {
        (&usage->ru_first)[index] += (&previous->ru_first)[index] - (&unrelated->ru_first)[index];
    }
}
DARWIN_ENTRY(process_usage)

static int shim_getrusage(int who, struct rusage *usage) {
    struct rusage used;
    if (who == RUSAGE_SELF) {
        process_usage(&used);
    } else if (who == RUSAGE_CHILDREN) {
        int error = darwin_client_child_usage(worker_process.broker, &used);
        if (error) {
            return shim_fail(error);
        }
    } else {
        return shim_fail(EINVAL);
    }
    return copyout(&used, usage, sizeof(used)) ? 0 : -1;
}
WORKER_CALL(getrusage)

static clock_t shim_clock(void) {
    struct rusage usage;
    process_usage(&usage);
    struct timeval total;
    timeradd(&usage.ru_utime, &usage.ru_stime, &total);
    return (clock_t)(total.tv_sec * CLOCKS_PER_SEC + total.tv_usec);
}
WORKER_CALL(clock)

// MARK: - Timers

static uint64_t microseconds(const struct timeval *time) {
    return (uint64_t)time->tv_sec * USEC_PER_SEC + (uint64_t)time->tv_usec;
}

static struct timeval timeval_of(uint64_t microseconds) {
    return (struct timeval){.tv_sec = (time_t)(microseconds / USEC_PER_SEC),
                            .tv_usec = (suseconds_t)(microseconds % USEC_PER_SEC)};
}

static int shim_setitimer(int which, const struct itimerval *value, struct itimerval *old) {
    if (which != ITIMER_REAL) {
        return setitimer(which, value, old);
    }
    struct itimerval next, previous;
    if (value && !copyin(value, &next, sizeof(next))) {
        return -1;
    }
    if (!value || next.it_value.tv_usec < 0 || next.it_value.tv_usec >= (int)USEC_PER_SEC ||
        next.it_interval.tv_usec < 0 || next.it_interval.tv_usec >= (int)USEC_PER_SEC || next.it_value.tv_sec < 0 ||
        next.it_interval.tv_sec < 0) {
        return shim_fail(EINVAL);
    }
    uint64_t remaining, interval;
    int error = darwin_client_set_timer(worker_process.broker, microseconds(&next.it_value),
                                        microseconds(&next.it_interval), &remaining, &interval);
    if (error) {
        return shim_fail(error);
    }
    previous = (struct itimerval){.it_value = timeval_of(remaining), .it_interval = timeval_of(interval)};
    return !old || copyout(&previous, old, sizeof(previous)) ? 0 : -1;
}
WORKER_CALL(setitimer)

static int shim_getitimer(int which, struct itimerval *value) {
    if (which != ITIMER_REAL) {
        return getitimer(which, value);
    }
    struct itimerval none = {}, current;
    if (shim_setitimer(which, &none, &current) != 0 ||
        ((current.it_value.tv_sec || current.it_value.tv_usec) && shim_setitimer(which, &current, nullptr) != 0)) {
        return -1;
    }
    return copyout(&current, value, sizeof(current)) ? 0 : -1;
}
WORKER_CALL(getitimer)

static unsigned shim_alarm(unsigned seconds) {
    struct itimerval next = {.it_value.tv_sec = (time_t)seconds}, old;
    if (shim_setitimer(ITIMER_REAL, &next, &old) != 0) {
        return 0;
    }
    return (unsigned)old.it_value.tv_sec + (old.it_value.tv_usec != 0);
}
WORKER_CALL(alarm)

static useconds_t shim_ualarm(useconds_t microseconds_, useconds_t interval) {
    struct itimerval next = {.it_value = timeval_of(microseconds_), .it_interval = timeval_of(interval)}, old;
    if (shim_setitimer(ITIMER_REAL, &next, &old) != 0) {
        return (useconds_t)-1;
    }
    return (useconds_t)microseconds(&old.it_value);
}
WORKER_CALL(ualarm)

// MARK: - End

void process_end(int status, bool alone) {
    signals_pause();
    darwin_gates_close(true);
    if (alone) {
        program_close_files(false);
        program_end_session();
    } else {
        worker_taint();
    }
    bool recycle;
    int error = darwin_client_exit(worker_process.broker, status, worker_reusable(), &recycle);
    if (error || !recycle) {
        (_exit)(0);
    }
    darwin_gates_open();
}
DARWIN_ENTRY(process_end)

void process_crash(int signal) {
    darwin_gate *gate = darwin_gate_current();
    if (gate) {
        // The thread may have been about to receive a reply.
        gate->reply = MACH_PORT_NULL;
    }
    bool recycle;
    darwin_client_exit(worker_process.broker, signal, false, &recycle);
    const struct sigaction initial = {.sa_handler = SIG_DFL};
    const sigset_t set = sigmask(signal);
    sigaction(signal, &initial, nullptr);
    __pthread_kill(mach_thread_self(), signal);
    __pthread_sigmask(SIG_UNBLOCK, &set, nullptr);
    (_exit)(0);
}
DARWIN_UNGATED(process_crash)
