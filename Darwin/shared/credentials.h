#pragma once

#include "shared/common.h"

#include <sys/stat.h>

enum : uint32_t {
    DARWIN_NGROUPS = 16,
    DARWIN_DATA_OWNER = 501,
    DARWIN_DATA_GROUP = 20,
};

typedef struct darwin_cred {
    uid_t uid;
    uid_t ruid;
    uid_t svuid;
    gid_t rgid;
    gid_t svgid;
    // groups[0] is the effective group ID.
    uint32_t ngroups;
    gid_t groups[DARWIN_NGROUPS];
    uid_t auid;
    char login[256];
    // The IDs changed since the last exec, as issetugid(2) reports.
    bool sugid;
} darwin_cred;

typedef struct {
    uid_t uid;
    gid_t gid;
    mode_t mode;
} darwin_attr;

static inline darwin_attr darwin_attr_from(const struct stat *info) {
    return (darwin_attr){.uid = info->st_uid, .gid = info->st_gid, .mode = info->st_mode};
}

const darwin_cred *darwin_cred_current(void);

bool darwin_cred_member(const darwin_cred *cred, gid_t gid);
bool darwin_cred_permits(const darwin_cred *cred, const darwin_attr *attr, int mode, bool effective);
bool darwin_cred_can_signal(const darwin_cred *sender, const darwin_cred *target);
void darwin_cred_exec(darwin_cred *cred, const darwin_attr *attr);
