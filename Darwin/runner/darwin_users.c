#include "darwin_directory.h"

#include <CommonCrypto/CommonCryptoError.h>
#include <CommonCrypto/CommonKeyDerivation.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <membership.h>
#include <pwd.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <uuid/uuid.h>

static _Thread_local struct {
    struct passwd passwd;
    char passwd_buffer[2048];
    struct group group;
    char group_buffer[2048];
    char *group_members[64];
    size_t passwd_cursor;
    size_t group_cursor;
    char crypt_result[512];
} records;

static int passwd_out(const user_entry *user, struct passwd *out, char *buffer, size_t size) {
    const char *password = user->password != nullptr && darwin_cred_current()->uid == 0 ? user->password : "********";
    const char *strings[] = {
        user->name, password, user->gecos == nullptr ? "" : user->gecos, user->home == nullptr ? "/var/empty" : user->home,
        user->shell == nullptr ? "/usr/bin/false" : user->shell, "",
    };
    char *copies[6];
    size_t used = 0;
    for (size_t index = 0; index < 6; ++index) {
        size_t length = strlen(strings[index]) + 1;
        if (used + length > size) {
            return ERANGE;
        }
        copies[index] = memcpy(buffer + used, strings[index], length);
        used += length;
    }
    *out = (struct passwd){
        .pw_name = copies[0],
        .pw_passwd = copies[1],
        .pw_uid = user->uid,
        .pw_gid = user->gid,
        .pw_gecos = copies[2],
        .pw_dir = copies[3],
        .pw_shell = copies[4],
        .pw_class = copies[5],
    };
    return 0;
}

typedef enum {
    QUERY_NAME,
    QUERY_ID,
    QUERY_INDEX,
} query_kind;

typedef struct {
    query_kind kind;
    const char *name;
    uint32_t id;
    size_t index;
} query;

static const user_entry *user_query(const struct darwin_directory *directory, const query *request) {
    switch (request->kind) {
    case QUERY_NAME:
        return darwin_user_by_name(directory, request->name);
    case QUERY_ID:
        return darwin_user_by_uid(directory, request->id);
    case QUERY_INDEX:
        return request->index < directory->user_count ? &directory->users[request->index] : nullptr;
    }
    return nullptr;
}

static int passwd_find(const query *request, struct passwd *out, char *buffer, size_t size) {
    darwin_container *container = &darwin_runtime;
    const struct darwin_directory *directory = darwin_directory_lock(container);
    const user_entry *user = user_query(directory, request);
    int result = user == nullptr ? -1 : passwd_out(user, out, buffer, size);
    darwin_directory_unlock(container);
    return result;
}

static struct passwd *passwd_static(const query *request) {
    int error = passwd_find(request, &records.passwd, records.passwd_buffer, sizeof(records.passwd_buffer));
    return error == 0 ? &records.passwd : nullptr;
}

static int passwd_reentrant(const query *request, struct passwd *out, char *buffer, size_t size,
                            struct passwd **result) {
    int found = passwd_find(request, out, buffer, size);
    *result = found == 0 ? out : nullptr;
    return found < 0 ? 0 : found;
}

struct passwd *shim_getpwnam(const char *name) {
    return passwd_static(&(query){.kind = QUERY_NAME, .name = name});
}
DARWIN_SHIM(getpwnam)

struct passwd *shim_getpwuid(uid_t uid) {
    return passwd_static(&(query){.kind = QUERY_ID, .id = uid});
}
DARWIN_SHIM(getpwuid)

int shim_getpwnam_r(const char *name, struct passwd *out, char *buffer, size_t size, struct passwd **result) {
    return passwd_reentrant(&(query){.kind = QUERY_NAME, .name = name}, out, buffer, size, result);
}
DARWIN_SHIM(getpwnam_r)

int shim_getpwuid_r(uid_t uid, struct passwd *out, char *buffer, size_t size, struct passwd **result) {
    return passwd_reentrant(&(query){.kind = QUERY_ID, .id = uid}, out, buffer, size, result);
}
DARWIN_SHIM(getpwuid_r)

void shim_setpwent(void) {
    records.passwd_cursor = 0;
}
DARWIN_SHIM(setpwent)

int shim_setpassent(int stay_open) {
    (void)stay_open;
    shim_setpwent();
    return 1;
}
DARWIN_SHIM(setpassent)

void shim_endpwent(void) {
    records.passwd_cursor = 0;
}
DARWIN_SHIM(endpwent)

struct passwd *shim_getpwent(void) {
    struct passwd *result = passwd_static(&(query){.kind = QUERY_INDEX, .index = records.passwd_cursor});
    if (result != nullptr) {
        records.passwd_cursor++;
    }
    return result;
}
DARWIN_SHIM(getpwent)

// MARK: - Group database

static int group_out(const group_entry *group, struct group *out, char **members_out, size_t members_capacity,
                     char *buffer, size_t size) {
    size_t name_length = strlen(group->name) + 1;
    size_t members_length = strlen(group->members) + 1;
    if (name_length + 2 + members_length > size) {
        return ERANGE;
    }
    char *name = memcpy(buffer, group->name, name_length);
    char *password = memcpy(buffer + name_length, "*", 2);
    char *members = memcpy(buffer + name_length + 2, group->members, members_length);
    size_t count = 0;
    char *member;
    while ((member = strsep(&members, ",")) != nullptr) {
        if (*member == '\0') {
            continue;
        }
        if (count + 1 >= members_capacity) {
            return ERANGE;
        }
        members_out[count++] = member;
    }
    members_out[count] = nullptr;
    *out = (struct group){.gr_name = name, .gr_passwd = password, .gr_gid = group->gid, .gr_mem = members_out};
    return 0;
}

static const group_entry *group_query(const struct darwin_directory *directory, const query *request) {
    switch (request->kind) {
    case QUERY_NAME:
        return darwin_group_by_name(directory, request->name);
    case QUERY_ID:
        return darwin_group_by_gid(directory, request->id);
    case QUERY_INDEX:
        return request->index < directory->group_count ? &directory->groups[request->index] : nullptr;
    }
    return nullptr;
}

static struct group *group_static(const query *request) {
    darwin_container *container = &darwin_runtime;
    const struct darwin_directory *directory = darwin_directory_lock(container);
    const group_entry *group = group_query(directory, request);
    bool found = group != nullptr && group_out(group, &records.group, records.group_members,
                                               sizeof(records.group_members) / sizeof(records.group_members[0]),
                                               records.group_buffer, sizeof(records.group_buffer)) == 0;
    darwin_directory_unlock(container);
    return found ? &records.group : nullptr;
}

static int group_reentrant(const query *request, struct group *out, char *buffer, size_t size, struct group **result) {
    darwin_container *container = &darwin_runtime;
    const struct darwin_directory *directory = darwin_directory_lock(container);
    const group_entry *group = group_query(directory, request);
    int error = 0;
    *result = nullptr;
    if (group != nullptr) {
        size_t strings = strlen(group->name) + 3 + strlen(group->members) + 1;
        size_t offset = (strings + sizeof(char *) - 1) & ~(sizeof(char *) - 1);
        error = offset >= size ? ERANGE
                               : group_out(group, out, (char **)(buffer + offset), (size - offset) / sizeof(char *),
                                           buffer, offset);
        *result = error == 0 ? out : nullptr;
    }
    darwin_directory_unlock(container);
    return error;
}

struct group *shim_getgrnam(const char *name) {
    return group_static(&(query){.kind = QUERY_NAME, .name = name});
}
DARWIN_SHIM(getgrnam)

struct group *shim_getgrgid(gid_t gid) {
    return group_static(&(query){.kind = QUERY_ID, .id = gid});
}
DARWIN_SHIM(getgrgid)

int shim_getgrnam_r(const char *name, struct group *out, char *buffer, size_t size, struct group **result) {
    return group_reentrant(&(query){.kind = QUERY_NAME, .name = name}, out, buffer, size, result);
}
DARWIN_SHIM(getgrnam_r)

int shim_getgrgid_r(gid_t gid, struct group *out, char *buffer, size_t size, struct group **result) {
    return group_reentrant(&(query){.kind = QUERY_ID, .id = gid}, out, buffer, size, result);
}
DARWIN_SHIM(getgrgid_r)

void shim_setgrent(void) {
    records.group_cursor = 0;
}
DARWIN_SHIM(setgrent)

int shim_setgroupent(int stay_open) {
    (void)stay_open;
    shim_setgrent();
    return 1;
}
DARWIN_SHIM(setgroupent)

void shim_endgrent(void) {
    records.group_cursor = 0;
}
DARWIN_SHIM(endgrent)

struct group *shim_getgrent(void) {
    struct group *result = group_static(&(query){.kind = QUERY_INDEX, .index = records.group_cursor});
    if (result != nullptr) {
        records.group_cursor++;
    }
    return result;
}
DARWIN_SHIM(getgrent)

int shim_getgrouplist(const char *name, int base, int *groups, int *count) {
    darwin_container *container = &darwin_runtime;
    const struct darwin_directory *directory = darwin_directory_lock(container);
    int total = darwin_memberships_locked(directory, name, (gid_t)base, (gid_t *)groups, *count);
    darwin_directory_unlock(container);
    bool fits = total <= *count;
    *count = fits ? total : *count;
    if (!fits) {
        errno = EINVAL;
        return -1;
    }
    return 0;
}
DARWIN_SHIM(getgrouplist)

int32_t shim_getgrouplist_2(const char *name, gid_t base, gid_t **groups) {
    if (name == nullptr || groups == nullptr) {
        return 0;
    }
    darwin_container *container = &darwin_runtime;
    const struct darwin_directory *directory = darwin_directory_lock(container);
    int count = darwin_memberships_locked(directory, name, base, nullptr, 0);
    gid_t *list = malloc((size_t)count * sizeof(gid_t));
    if (list != nullptr) {
        darwin_memberships_locked(directory, name, base, list, count);
    }
    darwin_directory_unlock(container);
    *groups = list;
    return list == nullptr ? -1 : count;
}
DARWIN_SHIM(getgrouplist_2)

int32_t shim_getgroupcount(const char *name, gid_t base) {
    darwin_container *container = &darwin_runtime;
    const struct darwin_directory *directory = darwin_directory_lock(container);
    int count = darwin_memberships_locked(directory, name, base, nullptr, 0);
    darwin_directory_unlock(container);
    return count;
}
DARWIN_SHIM(getgroupcount)

// user_from_uid and group_from_gid return names that stay valid, so each lookup is kept.
typedef struct darwin_name_cache {
    struct darwin_name_cache *next;
    uint32_t id;
    char name[];
} darwin_name_cache;

static char *name_from_id(uint32_t id, bool group, bool required) {
    static darwin_name_cache *user_names, *group_names;
    darwin_name_cache **cache = group ? &group_names : &user_names;
    const struct darwin_directory *directory = darwin_directory_lock(&darwin_runtime);
    const char *name = nullptr;
    if (group) {
        const group_entry *entry = darwin_group_by_gid(directory, id);
        if (entry) {
            name = entry->name;
        }
    } else {
        const user_entry *entry = darwin_user_by_uid(directory, id);
        if (entry) {
            name = entry->name;
        }
    }
    bool numeric = name == nullptr;
    if (numeric && required) {
        darwin_directory_unlock(&darwin_runtime);
        return nullptr;
    }
    char number[16];
    if (numeric) {
        snprintf(number, sizeof(number), "%u", id);
        name = number;
    }
    darwin_name_cache *entry = *cache;
    while (entry && (entry->id != id || strcmp(entry->name, name) != 0)) {
        entry = entry->next;
    }
    if (entry == nullptr) {
        size_t length = strlen(name) + 1;
        entry = malloc(sizeof(*entry) + length);
        if (entry) {
            entry->id = id;
            memcpy(entry->name, name, length);
            entry->next = *cache;
            *cache = entry;
        }
    }
    darwin_directory_unlock(&darwin_runtime);
    return entry ? entry->name : nullptr;
}

char *shim_user_from_uid(uid_t uid, int nouser) {
    return name_from_id(uid, false, nouser != 0);
}
DARWIN_SHIM(user_from_uid)

char *shim_group_from_gid(gid_t gid, int nogroup) {
    return name_from_id(gid, true, nogroup != 0);
}
DARWIN_SHIM(group_from_gid)

// MARK: - Membership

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
    darwin_container *container = &darwin_runtime;
    const struct darwin_directory *directory = darwin_directory_lock(container);
    const user_entry *user = darwin_user_by_uid(directory, uid);
    uuid_for(user == nullptr ? nullptr : user->uuid, user_uuid_prefix, uid, uuid);
    darwin_directory_unlock(container);
    return 0;
}
DARWIN_SHIM(mbr_uid_to_uuid)

int shim_mbr_gid_to_uuid(gid_t gid, uuid_t uuid) {
    darwin_container *container = &darwin_runtime;
    const struct darwin_directory *directory = darwin_directory_lock(container);
    const group_entry *group = darwin_group_by_gid(directory, gid);
    uuid_for(group == nullptr ? nullptr : group->uuid, group_uuid_prefix, gid, uuid);
    darwin_directory_unlock(container);
    return 0;
}
DARWIN_SHIM(mbr_gid_to_uuid)

int shim_mbr_uuid_to_id(const uuid_t uuid, id_t *id, int *type) {
    darwin_container *container = &darwin_runtime;
    const struct darwin_directory *directory = darwin_directory_lock(container);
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
    darwin_directory_unlock(container);
    if (result != 0 && memcmp(uuid, user_uuid_prefix, 12) == 0) {
        *id = (id_t)uuid[12] << 24 | (id_t)uuid[13] << 16 | (id_t)uuid[14] << 8 | uuid[15];
        *type = ID_TYPE_UID;
        result = 0;
    } else if (result != 0 && memcmp(uuid, group_uuid_prefix, 12) == 0) {
        *id = (id_t)uuid[12] << 24 | (id_t)uuid[13] << 16 | (id_t)uuid[14] << 8 | uuid[15];
        *type = ID_TYPE_GID;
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
    darwin_container *container = &darwin_runtime;
    const struct darwin_directory *directory = darwin_directory_lock(container);
    const user_entry *entry = darwin_user_by_uid(directory, user_id);
    const group_entry *target = darwin_group_by_gid(directory, group_id);
    *member = entry != nullptr && target != nullptr &&
              (entry->gid == group_id || darwin_group_has_user(target, entry->name, entry->uuid));
    darwin_directory_unlock(container);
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

// MARK: - Passwords

static bool hex_decode(const char *text, size_t length, uint8_t *out) {
    for (size_t index = 0; index < length; ++index) {
        unsigned value;
        if (sscanf(text + 2 * index, "%2x", &value) != 1) {
            return false;
        }
        out[index] = (uint8_t)value;
    }
    return true;
}

static bool pbkdf2_crypt(const char *key, const char *setting, char *out, size_t size) {
    char *end;
    unsigned long rounds = strtoul(setting + sizeof(PBKDF2_PREFIX) - 1, &end, 10);
    const char *salt_text = end + 1;
    const char *dollar = *end == '$' ? strchr(salt_text, '$') : nullptr;
    if (rounds == 0 || rounds > UINT32_MAX || dollar == nullptr || (size_t)(dollar - salt_text) % 2 != 0 ||
        (size_t)(dollar - salt_text) / 2 > PBKDF2_SALT_SIZE * 4) {
        return false;
    }
    size_t salt_size = (size_t)(dollar - salt_text) / 2;
    uint8_t salt[PBKDF2_SALT_SIZE * 4];
    uint8_t entropy[PBKDF2_ENTROPY_SIZE];
    if (!hex_decode(salt_text, salt_size, salt) ||
        CCKeyDerivationPBKDF(kCCPBKDF2, key, strlen(key), salt, salt_size, kCCPRFHmacAlgSHA512, (unsigned)rounds,
                             entropy, sizeof(entropy)) != kCCSuccess) {
        return false;
    }
    size_t prefix = (size_t)(dollar - setting) + 1;
    if (prefix + 2 * sizeof(entropy) + 1 > size) {
        return false;
    }
    memcpy(out, setting, prefix);
    darwin_hex_append(out + prefix, entropy, sizeof(entropy));
    return true;
}

char *shim_crypt(const char *key, const char *setting) {
    if (strncmp(setting, PBKDF2_PREFIX, sizeof(PBKDF2_PREFIX) - 1) == 0) {
        if (!pbkdf2_crypt(key, setting, records.crypt_result, sizeof(records.crypt_result))) {
            errno = EINVAL;
            return nullptr;
        }
        return records.crypt_result;
    }
    const char *result = crypt(key, setting);
    if (result == nullptr) {
        return nullptr;
    }
    strlcpy(records.crypt_result, result, sizeof(records.crypt_result));
    return records.crypt_result;
}
DARWIN_SHIM(crypt)

// MARK: - Per-user directories

// The directory under /var/folders that macOS gives a user, derived from its UUID and user ID.
static void user_folder(uid_t uid, char *out, size_t size) {
    static const char alphabet[] = "0123456789_bcdfghjklmnpqrstvwxyz";
    uuid_t uuid;
    shim_mbr_uid_to_uuid(uid, uuid);
    uint8_t bytes[20];
    memcpy(bytes, uuid, 16);
    bytes[16] = (uint8_t)(uid >> 24);
    bytes[17] = (uint8_t)(uid >> 16);
    bytes[18] = (uint8_t)(uid >> 8);
    bytes[19] = (uint8_t)uid;
    char encoded[33];
    for (size_t index = 0; index < 32; ++index) {
        size_t bit = index * 5;
        unsigned value = (unsigned)(bytes[bit / 8] << 8 | (bit / 8 + 1 < 20 ? bytes[bit / 8 + 1] : 0));
        encoded[index] = alphabet[(value >> (11 - bit % 8)) & 31];
    }
    encoded[32] = '\0';
    snprintf(out, size, "/var/folders/%.2s/%.30s", encoded, encoded + 2);
}

static int folder_create(darwin_container *container, const char *path, const darwin_attr *attr) {
    DARWIN_NODE(node);
    if (!darwin_namespace_resolve(container, path, true, &node)) {
        return errno;
    }
    if (node.exists) {
        return 0;
    }
    if ((node.mount->options.flags & MNT_RDONLY) != 0) {
        return EROFS;
    }
    if (mkdirat(node.mount->fd, node.rel, darwin_meta_host_mode(attr->mode)) != 0) {
        return errno;
    }
    struct stat info;
    if (fstatat(node.mount->fd, node.rel, &info, AT_SYMLINK_NOFOLLOW) == 0) {
        darwin_meta_set(node.mount, -1, node.rel, &info, attr);
    }
    return 0;
}

static char directory_suffix[NAME_MAX + 1];

static bool shim__set_user_dir_suffix(const char *suffix) {
    if (!suffix || strchr(suffix, '/') || !strcmp(suffix, ".") || !strcmp(suffix, "..") ||
        strlen(suffix) >= sizeof(directory_suffix)) {
        errno = EINVAL;
        return false;
    }
    pthread_mutex_lock(&darwin_runtime.directory_lock);
    strlcpy(directory_suffix, suffix, sizeof(directory_suffix));
    pthread_mutex_unlock(&darwin_runtime.directory_lock);
    return true;
}
DARWIN_SHIM(_set_user_dir_suffix)

size_t darwin_confstr_user(int name, char *buffer, size_t size) {
    const char *leaf;
    switch (name) {
    case _CS_DARWIN_USER_DIR:
        leaf = "0";
        break;
    case _CS_DARWIN_USER_TEMP_DIR:
        leaf = "T";
        break;
    case _CS_DARWIN_USER_CACHE_DIR:
        leaf = "C";
        break;
    default:
        return 0;
    }
    darwin_container *container = &darwin_runtime;
    const darwin_cred *cred = darwin_cred_current();
    char folder[DARWIN_PATH_MAX];
    user_folder(cred->uid, folder, sizeof(folder));
    char path[DARWIN_PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", folder, leaf);
    darwin_attr attr = {.uid = cred->uid, .gid = cred->groups[0], .mode = S_IFDIR | 0700};
    if (folder_create(container, path, &attr) == ENOENT) {
        char parent[DARWIN_PATH_MAX];
        snprintf(parent, sizeof(parent), "%.*s", (int)(strrchr(folder, '/') - folder), folder);
        folder_create(container, parent, &(darwin_attr){.mode = S_IFDIR | 0755});
        folder_create(container, folder, &(darwin_attr){.uid = attr.uid, .gid = attr.gid, .mode = S_IFDIR | 0755});
        folder_create(container, path, &attr);
    }
    pthread_mutex_lock(&darwin_runtime.directory_lock);
    bool suffixed = directory_suffix[0] != 0;
    if (suffixed) {
        strlcat(path, "/", sizeof(path));
        strlcat(path, directory_suffix, sizeof(path));
    }
    pthread_mutex_unlock(&darwin_runtime.directory_lock);
    if (suffixed) {
        folder_create(container, path, &attr);
    }
    int length = snprintf(buffer, size, "%s/", path);
    return (size_t)length + 1;
}

static _Thread_local struct {
    FILE *file;
    size_t index;
    bool opened;
    char line[PATH_MAX];
} shells;

static void shim_endusershell(void) {
    if (shells.file) {
        fclose(shells.file);
    }
    memset(&shells, 0, sizeof(shells));
}
DARWIN_SHIM(endusershell)

static void shim_setusershell(void) {
    shim_endusershell();
    int fd = darwin_open_at(AT_FDCWD, "/etc/shells", O_RDONLY | O_CLOEXEC, 0);
    if (fd >= 0) {
        shells.file = fdopen(fd, "r");
        if (!shells.file) {
            close(fd);
        }
    }
    shells.opened = true;
}
DARWIN_SHIM(setusershell)

static char *shim_getusershell(void) {
    if (!shells.opened) {
        shim_setusershell();
    }
    if (!shells.file) {
        static const char *defaults[] = {"/bin/sh", "/bin/bash", "/bin/zsh"};
        if (shells.index == sizeof(defaults) / sizeof(*defaults)) {
            return nullptr;
        }
        strlcpy(shells.line, defaults[shells.index++], sizeof(shells.line));
        return shells.line;
    }
    while (fgets(shells.line, sizeof(shells.line), shells.file)) {
        char *path = shells.line + strspn(shells.line, " \t");
        if (*path == '/') {
            path[strcspn(path, " \t\n\r#")] = 0;
            return path;
        }
    }
    return nullptr;
}
DARWIN_SHIM(getusershell)
