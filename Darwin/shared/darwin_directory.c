#include "darwin_directory.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xpc/xpc.h>

extern xpc_object_t xpc_create_from_plist(const void *bytes, size_t length);

void darwin_users_init(darwin_container *container) {
    pthread_mutex_init(&container->directory_lock, nullptr);
}

static void directory_free(struct darwin_directory *directory) {
    if (directory == nullptr) {
        return;
    }
    if (directory->base >= 0) {
        close(directory->base);
    }
    for (size_t index = 0; index < directory->user_count; ++index) {
        user_entry *user = &directory->users[index];
        free(user->name);
        free(user->gecos);
        free(user->home);
        free(user->shell);
        free(user->uuid);
        free(user->password);
    }
    for (size_t index = 0; index < directory->group_count; ++index) {
        group_entry *group = &directory->groups[index];
        free(group->name);
        free(group->uuid);
        free(group->members);
        free(group->member_uuids);
    }
    free(directory->users);
    free(directory->groups);
    free(directory);
}

void darwin_users_free(darwin_container *container) {
    directory_free(container->directory);
    container->directory = nullptr;
    pthread_mutex_destroy(&container->directory_lock);
}

static xpc_object_t plist_read(int directory, const char *name) {
    int fd = openat(directory, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        return nullptr;
    }
    struct stat info;
    xpc_object_t record = nullptr;
    if (fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 0 && info.st_size < (16 << 20)) {
        size_t size = (size_t)info.st_size;
        void *data = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (data != MAP_FAILED) {
            record = xpc_create_from_plist(data, size);
            munmap(data, size);
        }
    }
    close(fd);
    if (record != nullptr && xpc_get_type(record) != XPC_TYPE_DICTIONARY) {
        xpc_release(record);
        return nullptr;
    }
    return record;
}

static char *record_string(xpc_object_t record, const char *key) {
    xpc_object_t values = xpc_dictionary_get_array(record, key);
    const char *value = values && xpc_array_get_count(values) ? xpc_array_get_string(values, 0) : nullptr;
    return value ? strdup(value) : nullptr;
}

static char *record_list(xpc_object_t record, const char *key) {
    xpc_object_t values = xpc_dictionary_get_array(record, key);
    size_t count = values ? xpc_array_get_count(values) : 0;
    size_t used = 0;
    char *list = calloc(1, 1);
    for (size_t index = 0; index < count; ++index) {
        const char *value = xpc_array_get_string(values, index);
        if (!value) {
            continue;
        }
        size_t length = strlen(value);
        list = realloc(list, used + length + 2);
        if (used > 0) {
            list[used++] = ',';
        }
        memcpy(list + used, value, length + 1);
        used += length;
    }
    return list;
}

static bool record_id(xpc_object_t record, const char *key, uint32_t *id) {
    char *value = record_string(record, key);
    if (value == nullptr) {
        return false;
    }
    char *end;
    long long number = strtoll(value, &end, 10);
    bool valid = *value != '\0' && *end == '\0';
    free(value);
    *id = (uint32_t)number;
    return valid;
}

void darwin_hex_append(char *out, const uint8_t *bytes, size_t size) {
    for (size_t index = 0; index < size; ++index) {
        snprintf(out + 2 * index, 3, "%02x", bytes[index]);
    }
}

static char *shadow_setting(xpc_object_t record) {
    xpc_object_t values = xpc_dictionary_get_array(record, "ShadowHashData");
    if (values == nullptr || xpc_array_get_count(values) == 0) {
        return nullptr;
    }
    size_t length;
    const void *data = xpc_array_get_data(values, 0, &length);
    xpc_object_t hashes = data ? xpc_create_from_plist(data, length) : nullptr;
    if (!hashes) {
        return nullptr;
    }
    char *setting = nullptr;
    xpc_object_t parameters = xpc_get_type(hashes) == XPC_TYPE_DICTIONARY
                                  ? xpc_dictionary_get_dictionary(hashes, "SALTED-SHA512-PBKDF2")
                                  : nullptr;
    if (parameters) {
        size_t salt_size, entropy_size;
        const void *salt = xpc_dictionary_get_data(parameters, "salt", &salt_size);
        const void *entropy = xpc_dictionary_get_data(parameters, "entropy", &entropy_size);
        int64_t rounds = xpc_dictionary_get_int64(parameters, "iterations");
        if (salt && entropy && rounds > 0 && rounds <= UINT32_MAX) {
            size_t size = sizeof(PBKDF2_PREFIX) + 16 + 2 * (salt_size + entropy_size) + 2;
            setting = malloc(size);
            int used = snprintf(setting, size, PBKDF2_PREFIX "%u$", (uint32_t)rounds);
            darwin_hex_append(setting + used, salt, salt_size);
            used += (int)(2 * salt_size);
            setting[used++] = '$';
            darwin_hex_append(setting + used, entropy, entropy_size);
        }
    }
    xpc_release(hashes);
    return setting;
}

static record_stamp directory_stamp(int base, const char *name) {
    struct stat info;
    if (fstatat(base, name, &info, 0) != 0) {
        return (record_stamp){};
    }
    return (record_stamp){
        .id = {.device = info.st_dev, .inode = info.st_ino},
        .modified = info.st_mtimespec,
    };
}

typedef void (*record_visitor)(struct darwin_directory *directory, xpc_object_t record);

static void records_read(int base, const char *kind, struct darwin_directory *directory, record_visitor visit) {
    int fd = openat(base, kind, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR *listing = fd < 0 ? nullptr : fdopendir(fd);
    if (listing == nullptr) {
        if (fd >= 0) {
            close(fd);
        }
        return;
    }
    struct dirent *entry;
    while ((entry = readdir(listing)) != nullptr) {
        size_t length = strlen(entry->d_name);
        if (entry->d_name[0] == '.' || length < 7 || strcmp(entry->d_name + length - 6, ".plist") != 0) {
            continue;
        }
        xpc_object_t record = plist_read(dirfd(listing), entry->d_name);
        if (record != nullptr) {
            visit(directory, record);
            xpc_release(record);
        }
    }
    closedir(listing);
}

static void user_record_add(struct darwin_directory *directory, xpc_object_t record) {
    user_entry user = {};
    if (!record_id(record, "uid", &user.uid) || !record_id(record, "gid", &user.gid) ||
        (user.name = record_string(record, "name")) == nullptr) {
        return;
    }
    user.gecos = record_string(record, "realname");
    user.home = record_string(record, "home");
    user.shell = record_string(record, "shell");
    user.uuid = record_string(record, "generateduid");
    user.password = shadow_setting(record);
    directory->users = realloc(directory->users, (directory->user_count + 1) * sizeof(user_entry));
    directory->users[directory->user_count++] = user;
}

static void group_record_add(struct darwin_directory *directory, xpc_object_t record) {
    group_entry group = {};
    if (!record_id(record, "gid", &group.gid) || (group.name = record_string(record, "name")) == nullptr) {
        return;
    }
    group.uuid = record_string(record, "generateduid");
    group.members = record_list(record, "users");
    group.member_uuids = record_list(record, "groupmembers");
    directory->groups = realloc(directory->groups, (directory->group_count + 1) * sizeof(group_entry));
    directory->groups[directory->group_count++] = group;
}

static int user_order(const void *left, const void *right) {
    const user_entry *a = left;
    const user_entry *b = right;
    return a->uid < b->uid ? -1 : a->uid > b->uid ? 1 : strcmp(a->name, b->name);
}

static int group_order(const void *left, const void *right) {
    const group_entry *a = left;
    const group_entry *b = right;
    return a->gid < b->gid ? -1 : a->gid > b->gid ? 1 : strcmp(a->name, b->name);
}

static bool same_stamp(record_stamp left, record_stamp right) {
    return left.id.device == right.id.device && left.id.inode == right.id.inode &&
           left.modified.tv_sec == right.modified.tv_sec && left.modified.tv_nsec == right.modified.tv_nsec;
}

struct darwin_directory *darwin_directory_lock(darwin_container *container) {
    pthread_mutex_lock(&container->directory_lock);
    struct darwin_directory *directory = container->directory;
    DARWIN_NODE(node);
    bool present = darwin_namespace_resolve(container, DARWIN_DIRECTORY_PATH, true, &node) &&
                   node.exists && S_ISDIR(node.host.st_mode);
    if (!present && directory != nullptr && directory->base < 0) {
        return directory;
    }
    if (present && directory != nullptr && directory->base >= 0 && directory->device == node.mount->device &&
        directory->base_id.device == node.host.st_dev && directory->base_id.inode == node.host.st_ino &&
        same_stamp(directory->users_stamp, directory_stamp(directory->base, "users")) &&
        same_stamp(directory->groups_stamp, directory_stamp(directory->base, "groups"))) {
        return directory;
    }
    directory_free(directory);
    directory = calloc(1, sizeof(*directory));
    directory->base = present ? darwin_fd_private(darwin_node_open_host(&node, O_RDONLY | O_DIRECTORY)) : -1;
    struct stat info;
    if (directory->base >= 0 && fstat(directory->base, &info) != 0) {
        close(directory->base);
        directory->base = -1;
    }
    if (directory->base >= 0) {
        directory->device = node.mount->device;
        directory->base_id = (directory_file_id){.device = info.st_dev, .inode = info.st_ino};
        directory->users_stamp = directory_stamp(directory->base, "users");
        directory->groups_stamp = directory_stamp(directory->base, "groups");
        records_read(directory->base, "users", directory, user_record_add);
        records_read(directory->base, "groups", directory, group_record_add);
        qsort(directory->users, directory->user_count, sizeof(user_entry), user_order);
        qsort(directory->groups, directory->group_count, sizeof(group_entry), group_order);
    }
    container->directory = directory;
    return directory;
}

void darwin_directory_unlock(darwin_container *container) {
    pthread_mutex_unlock(&container->directory_lock);
}

const user_entry *darwin_user_by_name(const struct darwin_directory *directory, const char *name) {
    for (size_t index = 0; index < directory->user_count; ++index) {
        if (strcmp(directory->users[index].name, name) == 0) {
            return &directory->users[index];
        }
    }
    return nullptr;
}

const user_entry *darwin_user_by_uid(const struct darwin_directory *directory, uid_t uid) {
    for (size_t index = 0; index < directory->user_count; ++index) {
        if (directory->users[index].uid == uid) {
            return &directory->users[index];
        }
    }
    return nullptr;
}

const group_entry *darwin_group_by_name(const struct darwin_directory *directory, const char *name) {
    for (size_t index = 0; index < directory->group_count; ++index) {
        if (strcmp(directory->groups[index].name, name) == 0) {
            return &directory->groups[index];
        }
    }
    return nullptr;
}

const group_entry *darwin_group_by_gid(const struct darwin_directory *directory, gid_t gid) {
    for (size_t index = 0; index < directory->group_count; ++index) {
        if (directory->groups[index].gid == gid) {
            return &directory->groups[index];
        }
    }
    return nullptr;
}

static bool list_contains(const char *list, const char *item) {
    if (list == nullptr || item == nullptr) {
        return false;
    }
    size_t length = strlen(item);
    for (const char *cursor = list; *cursor != '\0';) {
        size_t member = strcspn(cursor, ",");
        if (member == length && strncasecmp(cursor, item, length) == 0) {
            return true;
        }
        cursor += member;
        cursor += *cursor == ',' ? 1 : 0;
    }
    return false;
}

bool darwin_group_has_user(const group_entry *group, const char *name, const char *uuid) {
    return list_contains(group->members, name) || list_contains(group->member_uuids, uuid);
}

int darwin_memberships_locked(const struct darwin_directory *directory, const char *name, gid_t base, gid_t *groups,
                              int capacity) {
    const user_entry *user = darwin_user_by_name(directory, name);
    int count = 0;
    if (capacity > 0) {
        groups[0] = base;
    }
    count++;
    for (size_t index = 0; index < directory->group_count; ++index) {
        const group_entry *group = &directory->groups[index];
        if (group->gid == base || !darwin_group_has_user(group, name, user == nullptr ? nullptr : user->uuid)) {
            continue;
        }
        if (count < capacity) {
            groups[count] = group->gid;
        }
        count++;
    }
    return count;
}

bool darwin_users_login(darwin_container *container, const char *name, darwin_cred *cred) {
    const struct darwin_directory *directory = darwin_directory_lock(container);
    const user_entry *user = darwin_user_by_name(directory, name);
    if (user != nullptr) {
        *cred = (darwin_cred){
            .uid = user->uid, .ruid = user->uid, .svuid = user->uid, .auid = user->uid,
            .rgid = user->gid, .svgid = user->gid,
        };
        int count = darwin_memberships_locked(directory, user->name, user->gid, cred->groups, DARWIN_NGROUPS);
        cred->ngroups = count < (int)DARWIN_NGROUPS ? (uint32_t)count : DARWIN_NGROUPS;
        strlcpy(cred->login, name, sizeof(cred->login));
    }
    darwin_directory_unlock(container);
    return user != nullptr;
}

bool darwin_users_name(darwin_container *container, uid_t uid, char *name, size_t size) {
    const struct darwin_directory *directory = darwin_directory_lock(container);
    const user_entry *user = darwin_user_by_uid(directory, uid);
    if (user != nullptr) {
        strlcpy(name, user->name, size);
    }
    darwin_directory_unlock(container);
    return user != nullptr;
}

bool darwin_users_home(darwin_container *container, uid_t uid, char home[DARWIN_PATH_MAX],
                       char shell[DARWIN_PATH_MAX]) {
    const struct darwin_directory *directory = darwin_directory_lock(container);
    const user_entry *user = darwin_user_by_uid(directory, uid);
    bool found = user != nullptr && user->home != nullptr;
    if (found) {
        strlcpy(home, user->home, DARWIN_PATH_MAX);
    }
    if (found && shell != nullptr) {
        strlcpy(shell, user->shell != nullptr ? user->shell : "", DARWIN_PATH_MAX);
    }
    darwin_directory_unlock(container);
    return found;
}
