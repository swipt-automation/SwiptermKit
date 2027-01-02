#include "shared/credentials.h"

#include "shared/gate.h"

#include <sys/stat.h>
#include <unistd.h>

bool darwin_cred_member(const darwin_cred *cred, gid_t gid) {
    for (uint32_t index = 0; index < cred->ngroups; ++index) {
        if (cred->groups[index] == gid) {
            return true;
        }
    }
    return false;
}
DARWIN_ENTRY(darwin_cred_member)

bool darwin_cred_permits(const darwin_cred *cred, const darwin_attr *attr, int mode, bool effective) {
    uid_t uid = effective ? cred->uid : cred->ruid;
    if (uid == 0) {
        return (mode & X_OK) == 0 || S_ISDIR(attr->mode) || (attr->mode & 0111) != 0;
    }
    mode_t granted;
    if (uid == attr->uid) {
        granted = attr->mode >> 6;
    } else if (effective
                   ? darwin_cred_member(cred, attr->gid)
                   : cred->rgid == attr->gid || (cred->groups[0] != attr->gid && darwin_cred_member(cred, attr->gid))) {
        granted = attr->mode >> 3;
    } else {
        granted = attr->mode;
    }
    return (mode & ~(int)(granted & 07)) == 0;
}
DARWIN_ENTRY(darwin_cred_permits)

bool darwin_cred_can_signal(const darwin_cred *sender, const darwin_cred *target) {
    return sender->uid == 0 || sender->ruid == target->ruid || sender->ruid == target->svuid ||
           sender->uid == target->ruid || sender->uid == target->svuid;
}

void darwin_cred_exec(darwin_cred *cred, const darwin_attr *attr) {
    uid_t uid = (attr->mode & S_ISUID) != 0 ? attr->uid : cred->uid;
    gid_t gid = (attr->mode & S_ISGID) != 0 ? attr->gid : cred->groups[0];
    bool sugid = uid != cred->uid || gid != cred->groups[0] || uid != cred->ruid || gid != cred->rgid;
    cred->uid = cred->svuid = uid;
    cred->groups[0] = cred->svgid = gid;
    cred->sugid = sugid;
}
DARWIN_ENTRY(darwin_cred_exec)
