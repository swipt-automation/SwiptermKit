#include "runner/process/credentials.h"

#include "runner/kernel.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "runner/state.h"
#include "shared/copy.h"
#include "shared/lock.h"

#include <bsm/audit.h>
#include <string.h>
#include <unistd.h>

static darwin_cred current;

void darwin_cred_init(void) {
    darwin_slot_load(darwin_self, &current);
}
DARWIN_ENTRY(darwin_cred_init)

const darwin_cred *darwin_cred_current(void) {
    return &current;
}
DARWIN_ENTRY(darwin_cred_current)

void darwin_cred_set(const darwin_cred *cred) {
    current = *cred;
    darwin_slot_write(darwin_self, cred);
}
DARWIN_ENTRY(darwin_cred_set)

bool darwin_slot_cred(const darwin_slot *slot, pid_t pid, darwin_cred *cred) {
    if (slot == darwin_self) {
        *cred = current;
        return true;
    }
    return darwin_slot_read(slot, pid, cred);
}

bool darwin_pid_cred(pid_t pid, darwin_cred *cred) {
    darwin_slot *slot = darwin_member(darwin_runtime.registry, pid);
    return slot != nullptr && darwin_slot_cred(slot, pid, cred);
}

const darwin_slot *darwin_peer_slot(pid_t pid, darwin_cred *cred) {
    const darwin_slot *member = darwin_member(darwin_runtime.registry, pid);
    if (member != nullptr && darwin_slot_cred(member, pid, cred)) {
        return member;
    }
    for (size_t i = 0; pid > 0 && i < DARWIN_SLOT_COUNT; ++i) {
        const darwin_slot *slot = &darwin_runtime.registry->slots[i];
        if (darwin_slot_read(slot, pid, cred)) {
            return slot;
        }
    }
    return nullptr;
}
DARWIN_ENTRY(darwin_peer_slot)

static int cred_change(int (^update)(darwin_cred *)) {
    os_unfair_lock_lock(&darwin_kernel_locks.exec);
    darwin_cred cred = current;
    int error = update(&cred);
    if (error == 0) {
        cred.sugid = true;
        darwin_cred_set(&cred);
    }
    os_unfair_lock_unlock(&darwin_kernel_locks.exec);
    return error == 0 ? 0 : shim_fail(error);
}

uid_t shim_getuid(void) {
    return darwin_cred_current()->ruid;
}
DARWIN_CALL(getuid)

uid_t shim_geteuid(void) {
    return darwin_cred_current()->uid;
}
DARWIN_CALL(geteuid)

gid_t shim_getgid(void) {
    return darwin_cred_current()->rgid;
}
DARWIN_CALL(getgid)

gid_t shim_getegid(void) {
    return darwin_cred_current()->groups[0];
}
DARWIN_CALL(getegid)

int shim_setuid(uid_t uid) {
    return cred_change(^int(darwin_cred *cred) {
        if (cred->uid == 0) {
            cred->ruid = cred->svuid = uid;
        } else if (uid != cred->ruid && uid != cred->svuid) {
            return EPERM;
        }
        cred->uid = uid;
        return 0;
    });
}
DARWIN_CALL(setuid)

int shim_seteuid(uid_t uid) {
    return cred_change(^int(darwin_cred *cred) {
        if (cred->uid != 0 && uid != cred->ruid && uid != cred->svuid && uid != cred->uid) {
            return EPERM;
        }
        cred->uid = uid;
        return 0;
    });
}
DARWIN_CALL(seteuid)

int shim_setgid(gid_t gid) {
    return cred_change(^int(darwin_cred *cred) {
        if (cred->uid == 0) {
            cred->rgid = cred->svgid = gid;
        } else if (gid != cred->rgid && gid != cred->svgid) {
            return EPERM;
        }
        cred->groups[0] = gid;
        return 0;
    });
}
DARWIN_CALL(setgid)

int shim_setegid(gid_t gid) {
    return cred_change(^int(darwin_cred *cred) {
        if (cred->uid != 0 && gid != cred->rgid && gid != cred->svgid && gid != cred->groups[0]) {
            return EPERM;
        }
        cred->groups[0] = gid;
        return 0;
    });
}
DARWIN_CALL(setegid)

static const uid_t no_id = (uid_t)-1;

int shim_setreuid(uid_t real, uid_t effective) {
    return cred_change(^int(darwin_cred *cred) {
        if (cred->uid != 0 &&
            ((real != no_id && real != cred->ruid && real != cred->svuid) ||
             (effective != no_id && effective != cred->ruid && effective != cred->uid && effective != cred->svuid))) {
            return EPERM;
        }
        if (effective != no_id) {
            cred->uid = effective;
        }
        if (real != no_id || (effective != no_id && effective != cred->ruid)) {
            cred->svuid = cred->uid;
        }
        if (real != no_id) {
            cred->ruid = real;
        }
        return 0;
    });
}
DARWIN_CALL(setreuid)

int shim_setregid(gid_t real, gid_t effective) {
    return cred_change(^int(darwin_cred *cred) {
        if (cred->uid != 0 && ((real != no_id && real != cred->rgid && real != cred->svgid) ||
                               (effective != no_id && effective != cred->rgid && effective != cred->groups[0] &&
                                effective != cred->svgid))) {
            return EPERM;
        }
        if (effective != no_id) {
            cred->groups[0] = effective;
        }
        if (real != no_id || (effective != no_id && effective != cred->rgid)) {
            cred->svgid = cred->groups[0];
        }
        if (real != no_id) {
            cred->rgid = real;
        }
        return 0;
    });
}
DARWIN_CALL(setregid)

int shim_setruid(uid_t uid) {
    return shim_setreuid(uid, no_id);
}
DARWIN_CALL(setruid)

int shim_setrgid(gid_t gid) {
    return shim_setregid(gid, no_id);
}
DARWIN_CALL(setrgid)

int shim_getgroups(int capacity, gid_t *groups) {
    const darwin_cred *cred = darwin_cred_current();
    if (capacity == 0) {
        return (int)cred->ngroups;
    }
    if (capacity < (int)cred->ngroups) {
        return shim_fail(EINVAL);
    }
    return copyout(cred->groups, groups, cred->ngroups * sizeof(gid_t)) ? (int)cred->ngroups : -1;
}
DARWIN_CALL(getgroups)

int shim_setgroups(int count, const gid_t *groups) {
    return cred_change(^int(darwin_cred *cred) {
        if (cred->uid != 0) {
            return EPERM;
        }
        if (count < 0 || count > (int)DARWIN_NGROUPS) {
            return EINVAL;
        }
        if (!copyin(groups, cred->groups, (size_t)count * sizeof(gid_t))) {
            return errno;
        }
        cred->ngroups = count == 0 ? 1 : (uint32_t)count;
        memset(cred->groups + cred->ngroups, 0, (DARWIN_NGROUPS - cred->ngroups) * sizeof(gid_t));
        return 0;
    });
}
DARWIN_CALL(setgroups)

int shim_issetugid(void) {
    return darwin_cred_current()->sugid;
}
DARWIN_CALL(issetugid)

char *shim_getlogin(void) {
    DARWIN_THREAD_BUFFER(login, sizeof(((darwin_cred *)nullptr)->login), login);
    strlcpy(login, darwin_cred_current()->login, sizeof(((darwin_cred *)nullptr)->login));
    return login[0] == '\0' ? nullptr : login;
}
DARWIN_CALL(getlogin)

int shim___getlogin(char *name, size_t size) {
    return copyout(darwin_cred_current()->login, name, MIN(size, MAXLOGNAME)) ? 0 : -1;
}
DARWIN_CALL(__getlogin)

int shim_setlogin(const char *name) {
    return cred_change(^int(darwin_cred *cred) {
        if (cred->uid != 0) {
            return EPERM;
        }
        if (copyin_string(name, cred->login, MAXLOGNAME - 1)) {
            return 0;
        }
        return errno == ENAMETOOLONG ? EINVAL : errno;
    });
}
DARWIN_CALL(setlogin)

int shim_getauid(au_id_t *auid) {
    return copyout(&darwin_cred_current()->auid, auid, sizeof(*auid)) ? 0 : -1;
}
DARWIN_CALL(getauid)

int shim_setauid(const au_id_t *auid) {
    return cred_change(^int(darwin_cred *cred) {
        if (cred->uid != 0) {
            return EPERM;
        }
        return copyin(auid, &cred->auid, sizeof(*auid)) ? 0 : errno;
    });
}
DARWIN_CALL(setauid)

int shim_getaudit_addr(auditinfo_addr_t *info, int length) {
    if (length < (int)sizeof(*info)) {
        return shim_fail(EOVERFLOW);
    }
    auditinfo_addr_t current_info = {
        .ai_auid = darwin_cred_current()->auid,
        .ai_termid = {.at_type = AU_IPv4},
        .ai_asid = getsid(0),
    };
    return copyout(&current_info, info, sizeof(*info)) ? 0 : -1;
}
DARWIN_CALL(getaudit_addr)

int shim_setaudit_addr(const auditinfo_addr_t *info, int length) {
    if (length < (int)sizeof(*info)) {
        return shim_fail(EOVERFLOW);
    }
    return shim_setauid(&info->ai_auid);
}
DARWIN_CALL(setaudit_addr)
