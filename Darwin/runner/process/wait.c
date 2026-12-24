#include "runner/process/process.h"

#include "runner/runtime.h"
#include "runner/shim.h"
#include "shared/usage.h"

#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

static int find_child(idtype_t type, id_t id, siginfo_t *info, int options) {
    *info = (siginfo_t){};
    if (waitid(type, id, info, options | WNOWAIT) != 0) {
        return -1;
    }
    if (info->si_code == CLD_EXITED || info->si_code == CLD_KILLED || info->si_code == CLD_DUMPED) {
        darwin_usage_count(darwin_runtime.registry, info->si_pid);
    }
    return 0;
}

static pid_t shim_wait4(pid_t pid, int *status, int options, struct rusage *usage) {
    int events = WEXITED | (options & (WNOHANG | WCONTINUED)) | (options & WUNTRACED ? WSTOPPED : 0);
    for (;;) {
        siginfo_t info;
        int error = pid > 0    ? find_child(P_PID, (id_t)pid, &info, events)
                    : pid < -1 ? find_child(P_PGID, (id_t)-pid, &info, events)
                    : pid      ? find_child(P_ALL, 0, &info, events)
                               : find_child(P_PGID, (id_t)getpgrp(), &info, events);
        if (error || !info.si_pid) {
            return error;
        }
        pid_t found = wait4(info.si_pid, status, options | WNOHANG, usage);
        if (found > 0 || (found < 0 && errno != ECHILD)) {
            return found;
        }
    }
}
DARWIN_SHIM(wait4)

pid_t shim_waitpid(pid_t pid, int *status, int options) {
    return shim_wait4(pid, status, options, nullptr);
}
DARWIN_SHIM(waitpid)

static pid_t shim_wait3(int *status, int options, struct rusage *usage) {
    return shim_wait4(-1, status, options, usage);
}
DARWIN_SHIM(wait3)

static pid_t shim_wait(int *status) {
    return shim_wait4(-1, status, 0, nullptr);
}
DARWIN_SHIM(wait)

static int shim_waitid(idtype_t type, id_t id, siginfo_t *info, int options) {
    for (;;) {
        siginfo_t found, taken = {};
        if (find_child(type, id, &found, options) != 0) {
            return -1;
        }
        if (!found.si_pid) {
            return 0;
        }
        if (!(options & WNOWAIT)) {
            int error = waitid(P_PID, (id_t)found.si_pid, &taken, options | WNOHANG);
            if (error && errno != ECHILD) {
                return -1;
            }
            if (!taken.si_pid) {
                continue;
            }
        }
        *info = found;
        return 0;
    }
}
DARWIN_SHIM(waitid)
