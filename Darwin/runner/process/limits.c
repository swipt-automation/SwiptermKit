#include "runner/process/limits.h"

#include "runner/runtime.h"
#include "shared/gate.h"

#include <errno.h>
#include <sys/param.h>

#include "shared/kernel_errno.h"

static rlim_t from_slot(int index, rlim_t host) {
    uint32_t value = darwin_self->process_limits[index];
    return value == DARWIN_NO_LIMIT ? host : MIN(value, host);
}

int darwin_process_limit_get(struct rlimit *limit) {
    int result = HOST_CALL(getrlimit(RLIMIT_NPROC, limit));
    if (result < 0) {
        return result;
    }
    *limit = (struct rlimit){from_slot(0, limit->rlim_max), from_slot(1, limit->rlim_max)};
    return 0;
}

int darwin_process_limit_set(const struct rlimit *limit) {
    struct rlimit host;
    int result = HOST_CALL(getrlimit(RLIMIT_NPROC, &host));
    if (result < 0) {
        return result;
    }
    if (limit->rlim_cur > limit->rlim_max) {
        return -EINVAL;
    }
    if (limit->rlim_max > from_slot(1, host.rlim_max) && darwin_cred_current()->uid != 0) {
        return -EPERM;
    }
    // XNU lowers what the superuser asks for to the maximum of the system instead of failing.
    darwin_self->process_limits[0] = (uint32_t)MIN(limit->rlim_cur, host.rlim_max);
    darwin_self->process_limits[1] = (uint32_t)MIN(limit->rlim_max, host.rlim_max);
    return 0;
}

int darwin_process_limit_check(void) {
    uint32_t limit = darwin_self->process_limits[0];
    uid_t user = darwin_cred_current()->ruid;
    if (limit == DARWIN_NO_LIMIT || user == 0) {
        return 0;
    }
    uint32_t count = 0;
    const darwin_slot *slot = nullptr;
    pid_t process;
    while (count < limit && darwin_member_next(darwin_runtime.registry, &slot, &process)) {
        darwin_cred cred;
        count += darwin_slot_read(slot, process, &cred) && cred.ruid == user;
    }
    return count >= limit ? EAGAIN : 0;
}
DARWIN_ENTRY(darwin_process_limit_check)
