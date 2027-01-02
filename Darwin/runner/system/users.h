#pragma once

#include "shared/common.h"

#include <grp.h>
#include <pwd.h>
#include <uuid/uuid.h>

typedef struct {
    bool group;
    id_t id;
    uuid_t uuid;
} darwin_identity;

// Sets what the attributes of files tell about their users and groups, and takes the entries over.
void darwin_identities_set(darwin_identity *identities, size_t count);
// The UUID of a user or group that has none of its own, which ends in the ID.
void darwin_identity_uuid(bool group, id_t id, uuid_t uuid);

int shim_mbr_uid_to_uuid(uid_t uid, uuid_t uuid);
struct passwd *shim_getpwnam(const char *name);
struct group *shim_getgrnam(const char *name);
int shim_getgrouplist(const char *name, int base, int *groups, int *count);
