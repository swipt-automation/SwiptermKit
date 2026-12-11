#include "darwin_internal.h"
#include "darwin_libc.h"

#include <bsm/audit.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// MARK: - Credentials

static const uid_t no_id = (uid_t)-1;

darwin_cred *darwin_cred_create(uid_t uid, const gid_t *groups, uint32_t ngroups) {
    darwin_cred *cred = calloc(1, sizeof(*cred));
    atomic_init(&cred->refs, 1);
    cred->uid = cred->ruid = cred->svuid = cred->auid = uid;
    cred->rgid = cred->svgid = groups[0];
    cred->ngroups = ngroups < DARWIN_NGROUPS ? ngroups : DARWIN_NGROUPS;
    memcpy(cred->groups, groups, cred->ngroups * sizeof(gid_t));
    return cred;
}

darwin_cred *darwin_cred_retain(darwin_cred *cred) {
    atomic_fetch_add_explicit(&cred->refs, 1, memory_order_relaxed);
    return cred;
}

void darwin_cred_release(darwin_cred *cred) {
    if (cred != nullptr && atomic_fetch_sub_explicit(&cred->refs, 1, memory_order_acq_rel) == 1) {
        free(cred);
    }
}

static darwin_cred *cred_copy(const darwin_cred *cred) {
    darwin_cred *copy = malloc(sizeof(*copy));
    memcpy(copy, cred, sizeof(*copy));
    atomic_init(&copy->refs, 1);
    return copy;
}

static bool cred_equal(const darwin_cred *left, const darwin_cred *right) {
    return left->uid == right->uid && left->ruid == right->ruid && left->svuid == right->svuid &&
           left->rgid == right->rgid && left->svgid == right->svgid && left->ngroups == right->ngroups &&
           memcmp(left->groups, right->groups, left->ngroups * sizeof(gid_t)) == 0 && left->auid == right->auid &&
           left->sugid == right->sugid && strcmp(left->login, right->login) == 0;
}

const darwin_cred *darwin_process_cred(const darwin_process *process) {
    return atomic_load_explicit((_Atomic(darwin_cred *) *)&process->cred, memory_order_acquire);
}

const darwin_cred *darwin_cred_current(void) {
    return darwin_process_cred(darwin_process_current());
}

void darwin_process_set_cred(darwin_process *process, darwin_cred *cred) {
    darwin_container *container = process->container;
    pthread_mutex_lock(&container->lock);
    darwin_cred *current = atomic_load_explicit(&process->cred, memory_order_relaxed);
    // Programs that switch back and forth between two identities reuse the earlier credentials.
    for (uint32_t index = 0; index < process->cred_history_count; ++index) {
        if (cred_equal(process->cred_history[index], cred)) {
            darwin_cred_release(cred);
            cred = process->cred_history[index];
            process->cred_history[index] = current;
            current = nullptr;
            break;
        }
    }
    if (current != nullptr) {
        process->cred_history =
            realloc(process->cred_history, (process->cred_history_count + 1) * sizeof(*process->cred_history));
        process->cred_history[process->cred_history_count++] = current;
    }
    atomic_store_explicit(&process->cred, cred, memory_order_release);
    pthread_mutex_unlock(&container->lock);
}

bool darwin_cred_member(const darwin_cred *cred, gid_t gid) {
    for (uint32_t index = 0; index < cred->ngroups; ++index) {
        if (cred->groups[index] == gid) {
            return true;
        }
    }
    return false;
}

bool darwin_cred_permits(const darwin_cred *cred, const darwin_attr *attr, int mode, bool effective) {
    uid_t uid = effective ? cred->uid : cred->ruid;
    if (uid == 0) {
        return (mode & X_OK) == 0 || S_ISDIR(attr->mode) || (attr->mode & 0111) != 0;
    }
    mode_t granted;
    if (uid == attr->uid) {
        granted = attr->mode >> 6;
    } else if (effective ? darwin_cred_member(cred, attr->gid)
                         : cred->rgid == attr->gid ||
                               (cred->groups[0] != attr->gid && darwin_cred_member(cred, attr->gid))) {
        granted = attr->mode >> 3;
    } else {
        granted = attr->mode;
    }
    return (mode & ~(int)(granted & 07)) == 0;
}

bool darwin_cred_can_signal(const darwin_cred *sender, const darwin_cred *target) {
    return sender->uid == 0 || sender->ruid == target->ruid || sender->ruid == target->svuid ||
           sender->uid == target->ruid || sender->uid == target->svuid;
}

darwin_cred *darwin_cred_exec(const darwin_cred *cred, const darwin_attr *attr) {
    uid_t uid = (attr->mode & S_ISUID) != 0 ? attr->uid : cred->uid;
    gid_t gid = (attr->mode & S_ISGID) != 0 ? attr->gid : cred->groups[0];
    bool sugid = uid != cred->uid || gid != cred->groups[0] || uid != cred->ruid || gid != cred->rgid;
    if (uid == cred->uid && gid == cred->groups[0] && uid == cred->svuid && gid == cred->svgid &&
        sugid == cred->sugid) {
        return nullptr;
    }
    darwin_cred *next = cred_copy(cred);
    next->uid = next->svuid = uid;
    next->groups[0] = next->svgid = gid;
    next->sugid = sugid;
    return next;
}

// MARK: - Process credentials

static int cred_fail(int error) {
    errno = error;
    return -1;
}

// Installs a copy of the current credentials that `change` edits, marking the process as having changed IDs.
#define CRED_CHANGE(change)                                                                                            \
    do {                                                                                                               \
        darwin_process *process_ = darwin_process_current();                                                           \
        darwin_cred *next = cred_copy(darwin_process_cred(process_));                                                  \
        change;                                                                                                        \
        next->sugid = true;                                                                                            \
        darwin_process_set_cred(process_, next);                                                                       \
    } while (0)

uid_t shim_getuid(void) {
    return darwin_cred_current()->ruid;
}
DARWIN_SHIM(getuid)

uid_t shim_geteuid(void) {
    return darwin_cred_current()->uid;
}
DARWIN_SHIM(geteuid)

gid_t shim_getgid(void) {
    return darwin_cred_current()->rgid;
}
DARWIN_SHIM(getgid)

gid_t shim_getegid(void) {
    return darwin_cred_current()->groups[0];
}
DARWIN_SHIM(getegid)

int shim_setuid(uid_t uid) {
    const darwin_cred *cred = darwin_cred_current();
    bool privileged = cred->uid == 0;
    if (uid != cred->ruid && uid != cred->svuid && !privileged) {
        return cred_fail(EPERM);
    }
    CRED_CHANGE({
        next->uid = uid;
        if (privileged) {
            next->ruid = next->svuid = uid;
        }
    });
    return 0;
}
DARWIN_SHIM(setuid)

int shim_seteuid(uid_t uid) {
    const darwin_cred *cred = darwin_cred_current();
    if (uid != cred->ruid && uid != cred->svuid && cred->uid != 0) {
        return cred_fail(EPERM);
    }
    CRED_CHANGE(next->uid = uid);
    return 0;
}
DARWIN_SHIM(seteuid)

int shim_setgid(gid_t gid) {
    const darwin_cred *cred = darwin_cred_current();
    bool privileged = cred->uid == 0;
    if (gid != cred->rgid && gid != cred->svgid && !privileged) {
        return cred_fail(EPERM);
    }
    CRED_CHANGE({
        next->groups[0] = gid;
        if (privileged) {
            next->rgid = next->svgid = gid;
        }
    });
    return 0;
}
DARWIN_SHIM(setgid)

int shim_setegid(gid_t gid) {
    const darwin_cred *cred = darwin_cred_current();
    if (gid != cred->rgid && gid != cred->svgid && cred->uid != 0) {
        return cred_fail(EPERM);
    }
    CRED_CHANGE(next->groups[0] = gid);
    return 0;
}
DARWIN_SHIM(setegid)

int shim_setreuid(uid_t real, uid_t effective) {
    const darwin_cred *cred = darwin_cred_current();
    bool real_allowed = real == no_id || real == cred->ruid || real == cred->svuid;
    bool effective_allowed =
        effective == no_id || effective == cred->uid || effective == cred->ruid || effective == cred->svuid;
    if ((!real_allowed || !effective_allowed) && cred->uid != 0) {
        return cred_fail(EPERM);
    }
    CRED_CHANGE({
        if (effective != no_id) {
            next->uid = effective;
        }
        if (real != no_id) {
            next->ruid = real;
        }
        if (real != no_id || (effective != no_id && effective != cred->ruid)) {
            next->svuid = next->uid;
        }
    });
    return 0;
}
DARWIN_SHIM(setreuid)

int shim_setregid(gid_t real, gid_t effective) {
    const darwin_cred *cred = darwin_cred_current();
    bool real_allowed = real == no_id || real == cred->rgid || real == cred->svgid;
    bool effective_allowed =
        effective == no_id || effective == cred->groups[0] || effective == cred->rgid || effective == cred->svgid;
    if ((!real_allowed || !effective_allowed) && cred->uid != 0) {
        return cred_fail(EPERM);
    }
    CRED_CHANGE({
        if (effective != no_id) {
            next->groups[0] = effective;
        }
        if (real != no_id) {
            next->rgid = real;
        }
        if (real != no_id || (effective != no_id && effective != cred->rgid)) {
            next->svgid = next->groups[0];
        }
    });
    return 0;
}
DARWIN_SHIM(setregid)

int shim_setruid(uid_t uid) {
    return shim_setreuid(uid, no_id);
}
DARWIN_SHIM(setruid)

int shim_setrgid(gid_t gid) {
    return shim_setregid(gid, no_id);
}
DARWIN_SHIM(setrgid)

int shim_getgroups(int capacity, gid_t *groups) {
    const darwin_cred *cred = darwin_cred_current();
    if (capacity == 0) {
        return (int)cred->ngroups;
    }
    if (capacity < (int)cred->ngroups) {
        return cred_fail(EINVAL);
    }
    memcpy(groups, cred->groups, cred->ngroups * sizeof(gid_t));
    return (int)cred->ngroups;
}
DARWIN_SHIM(getgroups)

int shim_setgroups(int count, const gid_t *groups) {
    if (darwin_cred_current()->uid != 0) {
        return cred_fail(EPERM);
    }
    if (count < 0 || count > (int)DARWIN_NGROUPS) {
        return cred_fail(EINVAL);
    }
    CRED_CHANGE({
        if (count == 0) {
            next->ngroups = 1;
        } else {
            next->ngroups = (uint32_t)count;
            memcpy(next->groups, groups, (size_t)count * sizeof(gid_t));
        }
    });
    return 0;
}
DARWIN_SHIM(setgroups)

int shim_getgrouplist(const char *name, int base, int *groups, int *count);

int shim_initgroups(const char *name, int base) {
    gid_t groups[DARWIN_NGROUPS];
    int count = (int)DARWIN_NGROUPS;
    shim_getgrouplist(name, base, (int *)groups, &count);
    return shim_setgroups(count, groups);
}
DARWIN_SHIM(initgroups)

int shim_issetugid(void) {
    return darwin_cred_current()->sugid ? 1 : 0;
}
DARWIN_SHIM(issetugid)

char *shim_getlogin(void) {
    darwin_libc *libc = darwin_libc_current();
    strlcpy(libc->login, darwin_cred_current()->login, sizeof(libc->login));
    return libc->login[0] == '\0' ? nullptr : libc->login;
}
DARWIN_SHIM(getlogin)

int shim_getlogin_r(char *name, size_t size) {
    const char *login = darwin_cred_current()->login;
    if (strlen(login) >= size) {
        return ERANGE;
    }
    strcpy(name, login);
    return 0;
}
DARWIN_SHIM(getlogin_r)

int shim_setlogin(const char *name) {
    if (darwin_cred_current()->uid != 0) {
        return cred_fail(EPERM);
    }
    if (strlen(name) >= sizeof(((darwin_cred *)nullptr)->login)) {
        return cred_fail(EINVAL);
    }
    CRED_CHANGE(strcpy(next->login, name));
    return 0;
}
DARWIN_SHIM(setlogin)

int shim_getauid(au_id_t *auid) {
    *auid = darwin_cred_current()->auid;
    return 0;
}
DARWIN_SHIM(getauid)

int shim_setauid(const au_id_t *auid) {
    if (darwin_cred_current()->uid != 0) {
        return cred_fail(EPERM);
    }
    CRED_CHANGE(next->auid = *auid);
    return 0;
}
DARWIN_SHIM(setauid)

int shim_getaudit_addr(auditinfo_addr_t *info, int length) {
    if ((size_t)length < sizeof(*info)) {
        return cred_fail(EOVERFLOW);
    }
    darwin_process *process = darwin_process_current();
    *info = (auditinfo_addr_t){
        .ai_auid = darwin_process_cred(process)->auid,
        .ai_termid = {.at_type = AU_IPv4},
        .ai_asid = process->sid,
    };
    return 0;
}
DARWIN_SHIM(getaudit_addr)

int shim_setaudit_addr(const auditinfo_addr_t *info, int length) {
    if ((size_t)length < sizeof(*info)) {
        return cred_fail(EOVERFLOW);
    }
    return shim_setauid(&info->ai_auid);
}
DARWIN_SHIM(setaudit_addr)
