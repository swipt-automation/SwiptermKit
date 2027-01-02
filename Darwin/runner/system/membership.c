#include "runner/system/users.h"

#include "runner/filesystem/filesystem.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "shared/allocation.h"
#include "shared/directory.h"

#include <errno.h>
#include <membership.h>
#include <string.h>

static void uuid_for(const char *generated, bool group, uint32_t id, uuid_t uuid) {
    if (generated == nullptr || uuid_parse(generated, uuid) != 0) {
        darwin_identity_uuid(group, id, uuid);
    }
}

static bool uuid_matches(const char *generated, bool group, uint32_t id, const uuid_t uuid) {
    uuid_t expected;
    uuid_for(generated, group, id, expected);
    return uuid_compare(expected, uuid) == 0;
}

int shim_mbr_uid_to_uuid(uid_t uid, uuid_t uuid) {
    const struct darwin_directory *directory = darwin_directory_lock(&darwin_runtime);
    const user_entry *user = darwin_user_by_uid(directory, uid);
    uuid_for(user == nullptr ? nullptr : user->uuid, false, uid, uuid);
    darwin_directory_unlock(&darwin_runtime);
    return 0;
}
DARWIN_SHIM(mbr_uid_to_uuid)

int shim_mbr_gid_to_uuid(gid_t gid, uuid_t uuid) {
    const struct darwin_directory *directory = darwin_directory_lock(&darwin_runtime);
    const group_entry *group = darwin_group_by_gid(directory, gid);
    uuid_for(group == nullptr ? nullptr : group->uuid, true, gid, uuid);
    darwin_directory_unlock(&darwin_runtime);
    return 0;
}
DARWIN_SHIM(mbr_gid_to_uuid)

int shim_mbr_uuid_to_id(const uuid_t uuid, id_t *id, int *type) {
    const struct darwin_directory *directory = darwin_directory_lock(&darwin_runtime);
    int result = ENOENT;
    for (size_t index = 0; index < directory->user_count && result != 0; ++index) {
        const user_entry *user = &directory->users[index];
        if (uuid_matches(user->uuid, false, user->uid, uuid)) {
            *id = user->uid;
            *type = ID_TYPE_UID;
            result = 0;
        }
    }
    for (size_t index = 0; index < directory->group_count && result != 0; ++index) {
        const group_entry *group = &directory->groups[index];
        if (uuid_matches(group->uuid, true, group->gid, uuid)) {
            *id = group->gid;
            *type = ID_TYPE_GID;
            result = 0;
        }
    }
    darwin_directory_unlock(&darwin_runtime);
    id_t number = (id_t)uuid[12] << 24 | (id_t)uuid[13] << 16 | (id_t)uuid[14] << 8 | uuid[15];
    bool user = uuid_matches(nullptr, false, number, uuid);
    if (result != 0 && (user || uuid_matches(nullptr, true, number, uuid))) {
        *id = number;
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

// MARK: - Attribute lists

// Tells the UUIDs that a list of attributes asks for, as the kernel only knows the IDs.
static void identities_prepare(const void *list) {
    if (!darwin_attrlist_needs_identities(list)) {
        return;
    }
    int saved = errno;
    const struct darwin_directory *directory = darwin_directory_lock(&darwin_runtime);
    size_t count = 0;
    darwin_identity *identities =
        runtime_calloc(directory->user_count + directory->group_count + 1, sizeof(*identities));
    if (identities != nullptr) {
        for (size_t index = 0; index < directory->user_count; ++index) {
            const user_entry *user = &directory->users[index];
            identities[count] = (darwin_identity){.id = user->uid};
            uuid_for(user->uuid, false, user->uid, identities[count++].uuid);
        }
        for (size_t index = 0; index < directory->group_count; ++index) {
            const group_entry *group = &directory->groups[index];
            identities[count] = (darwin_identity){.group = true, .id = group->gid};
            uuid_for(group->uuid, true, group->gid, identities[count++].uuid);
        }
        darwin_identities_set(identities, count);
    }
    darwin_directory_unlock(&darwin_runtime);
    errno = saved;
}

int shim_fgetattrlist(int fd, void *list, void *buffer, size_t size, unsigned int options) {
    identities_prepare(list);
    return darwin_fgetattrlist(fd, list, buffer, size, options);
}
DARWIN_SHIM(fgetattrlist)

int shim_getattrlistat(int dirfd, const char *path, void *list, void *buffer, size_t size, unsigned long options) {
    identities_prepare(list);
    return darwin_getattrlistat(dirfd, path, list, buffer, size, options);
}
DARWIN_SHIM(getattrlistat)

static int shim_getattrlist(const char *path, void *list, void *buffer, size_t size, unsigned int options) {
    return shim_getattrlistat(AT_FDCWD, path, list, buffer, size, options);
}
DARWIN_SHIM(getattrlist)

static int shim_getattrlistbulk(int fd, void *list, void *buffer, size_t size, uint64_t options) {
    identities_prepare(list);
    return darwin_getattrlistbulk(fd, list, buffer, size, options);
}
DARWIN_SHIM(getattrlistbulk)
