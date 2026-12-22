#include "runner/system/users.h"

#include "runner/runtime.h"
#include "runner/shim.h"
#include "shared/directory.h"

#include <errno.h>
#include <membership.h>
#include <string.h>

// macOS gives records without a generateduid these UUIDs, which end in the ID.
static const uint8_t user_uuid_prefix[12] = {0xFF, 0xFF, 0xEE, 0xEE, 0xDD, 0xDD, 0xCC, 0xCC, 0xBB, 0xBB, 0xAA, 0xAA};
static const uint8_t group_uuid_prefix[12] = {0xAB, 0xCD, 0xEF, 0xAB, 0xCD, 0xEF, 0xAB, 0xCD, 0xEF, 0xAB, 0xCD, 0xEF};

static void uuid_for(const char *generated, const uint8_t prefix[12], uint32_t id, uuid_t uuid) {
    if (generated != nullptr && uuid_parse(generated, uuid) == 0) {
        return;
    }
    memcpy(uuid, prefix, 12);
    uuid[12] = (uint8_t)(id >> 24);
    uuid[13] = (uint8_t)(id >> 16);
    uuid[14] = (uint8_t)(id >> 8);
    uuid[15] = (uint8_t)id;
}

static bool uuid_matches(const char *generated, const uint8_t prefix[12], uint32_t id, const uuid_t uuid) {
    uuid_t expected;
    uuid_for(generated, prefix, id, expected);
    return uuid_compare(expected, uuid) == 0;
}

int shim_mbr_uid_to_uuid(uid_t uid, uuid_t uuid) {
    const struct darwin_directory *directory = darwin_directory_lock(&darwin_runtime);
    const user_entry *user = darwin_user_by_uid(directory, uid);
    uuid_for(user == nullptr ? nullptr : user->uuid, user_uuid_prefix, uid, uuid);
    darwin_directory_unlock(&darwin_runtime);
    return 0;
}
DARWIN_SHIM(mbr_uid_to_uuid)

int shim_mbr_gid_to_uuid(gid_t gid, uuid_t uuid) {
    const struct darwin_directory *directory = darwin_directory_lock(&darwin_runtime);
    const group_entry *group = darwin_group_by_gid(directory, gid);
    uuid_for(group == nullptr ? nullptr : group->uuid, group_uuid_prefix, gid, uuid);
    darwin_directory_unlock(&darwin_runtime);
    return 0;
}
DARWIN_SHIM(mbr_gid_to_uuid)

int shim_mbr_uuid_to_id(const uuid_t uuid, id_t *id, int *type) {
    const struct darwin_directory *directory = darwin_directory_lock(&darwin_runtime);
    int result = ENOENT;
    for (size_t index = 0; index < directory->user_count && result != 0; ++index) {
        const user_entry *user = &directory->users[index];
        if (uuid_matches(user->uuid, user_uuid_prefix, user->uid, uuid)) {
            *id = user->uid;
            *type = ID_TYPE_UID;
            result = 0;
        }
    }
    for (size_t index = 0; index < directory->group_count && result != 0; ++index) {
        const group_entry *group = &directory->groups[index];
        if (uuid_matches(group->uuid, group_uuid_prefix, group->gid, uuid)) {
            *id = group->gid;
            *type = ID_TYPE_GID;
            result = 0;
        }
    }
    darwin_directory_unlock(&darwin_runtime);
    bool user = memcmp(uuid, user_uuid_prefix, 12) == 0;
    if (result != 0 && (user || memcmp(uuid, group_uuid_prefix, 12) == 0)) {
        *id = (id_t)uuid[12] << 24 | (id_t)uuid[13] << 16 | (id_t)uuid[14] << 8 | uuid[15];
        *type = user ? ID_TYPE_UID : ID_TYPE_GID;
        result = 0;
    }
    return result;
}
DARWIN_SHIM(mbr_uuid_to_id)

int shim_mbr_user_name_to_uuid(const char *name, uuid_t uuid) {
    struct passwd *user = shim_getpwnam(name);
    return user == nullptr ? ENOENT : shim_mbr_uid_to_uuid(user->pw_uid, uuid);
}
DARWIN_SHIM(mbr_user_name_to_uuid)

int shim_mbr_group_name_to_uuid(const char *name, uuid_t uuid) {
    struct group *group = shim_getgrnam(name);
    return group == nullptr ? ENOENT : shim_mbr_gid_to_uuid(group->gr_gid, uuid);
}
DARWIN_SHIM(mbr_group_name_to_uuid)

int shim_mbr_check_membership(const uuid_t user, const uuid_t group, int *member) {
    id_t user_id;
    id_t group_id;
    int user_type;
    int group_type;
    if (shim_mbr_uuid_to_id(user, &user_id, &user_type) != 0 || user_type != ID_TYPE_UID ||
        shim_mbr_uuid_to_id(group, &group_id, &group_type) != 0 || group_type != ID_TYPE_GID) {
        return ENOENT;
    }
    const struct darwin_directory *directory = darwin_directory_lock(&darwin_runtime);
    const user_entry *entry = darwin_user_by_uid(directory, user_id);
    const group_entry *target = darwin_group_by_gid(directory, group_id);
    *member = entry != nullptr && target != nullptr &&
              (entry->gid == group_id || darwin_group_has_user(target, entry->name, entry->uuid));
    darwin_directory_unlock(&darwin_runtime);
    return 0;
}
DARWIN_SHIM(mbr_check_membership)

// Without service access groups every user may use every service, as on a Mac that defines none.
int shim_mbr_check_service_membership(const uuid_t user, const char *service, int *member) {
    (void)user;
    (void)service;
    (void)member;
    return ENOENT;
}
DARWIN_SHIM(mbr_check_service_membership)
