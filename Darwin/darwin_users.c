#include "darwin_internal.h"
#include "darwin_libc.h"

#include <CommonCrypto/CommonCryptoError.h>
#include <CommonCrypto/CommonKeyDerivation.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <membership.h>
#include <pwd.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <uuid/uuid.h>

// The local directory as macOS keeps it: one property list per record, each attribute an array of strings.
static const char directory_path[] = "/private/var/db/dslocal/nodes/Default";

static const char pbkdf2_prefix[] = "$pbkdf2-sha512$";

enum : size_t {
    PBKDF2_SALT_SIZE = 32,
    PBKDF2_ENTROPY_SIZE = 128,
    PBKDF2_ITERATIONS = 100000,
};

typedef struct {
    char *name;
    char *gecos;
    char *home;
    char *shell;
    char *uuid;
    // The SALTED-SHA512-PBKDF2 verifier as a crypt(3) setting, or nullptr.
    char *password;
    uid_t uid;
    gid_t gid;
} user_entry;

typedef struct {
    char *name;
    char *uuid;
    gid_t gid;
    // Comma-separated user names, as /etc/group lists them.
    char *members;
    // generateduid of each member, separated by commas.
    char *member_uuids;
} group_entry;

struct darwin_directory {
    user_entry *users;
    size_t user_count;
    group_entry *groups;
    size_t group_count;
    // What the record directories looked like when they were read.
    struct timespec users_time;
    struct timespec groups_time;
    ino_t users_inode;
    ino_t groups_inode;
};

void darwin_users_init(darwin_container *container) {
    pthread_mutex_init(&container->directory_lock, nullptr);
}

static void directory_free(struct darwin_directory *directory) {
    if (directory == nullptr) {
        return;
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

// MARK: - Property lists

static CFPropertyListRef plist_read(int directory, const char *name) {
    int fd = openat(directory, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        return nullptr;
    }
    struct stat info;
    CFPropertyListRef plist = nullptr;
    if (fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 0 && info.st_size < (16 << 20)) {
        uint8_t *bytes = malloc((size_t)info.st_size);
        if (read(fd, bytes, (size_t)info.st_size) == info.st_size) {
            CFDataRef data = CFDataCreateWithBytesNoCopy(nullptr, bytes, info.st_size, kCFAllocatorNull);
            plist = CFPropertyListCreateWithData(nullptr, data, kCFPropertyListMutableContainers, nullptr, nullptr);
            CFRelease(data);
        }
        free(bytes);
    }
    close(fd);
    if (plist != nullptr && CFGetTypeID(plist) != CFDictionaryGetTypeID()) {
        CFRelease(plist);
        plist = nullptr;
    }
    return plist;
}

static char *cf_string_copy(CFTypeRef value) {
    if (value == nullptr || CFGetTypeID(value) != CFStringGetTypeID()) {
        return nullptr;
    }
    CFIndex size = CFStringGetMaximumSizeForEncoding(CFStringGetLength(value), kCFStringEncodingUTF8) + 1;
    char *string = malloc((size_t)size);
    if (!CFStringGetCString(value, string, size, kCFStringEncodingUTF8)) {
        free(string);
        return nullptr;
    }
    return string;
}

static CFArrayRef record_values(CFDictionaryRef record, const char *key) {
    CFStringRef name = CFStringCreateWithCString(nullptr, key, kCFStringEncodingUTF8);
    CFTypeRef value = CFDictionaryGetValue(record, name);
    CFRelease(name);
    return value != nullptr && CFGetTypeID(value) == CFArrayGetTypeID() ? value : nullptr;
}

// The first value of the attribute `key`, or nullptr.
static char *record_string(CFDictionaryRef record, const char *key) {
    CFArrayRef values = record_values(record, key);
    return values == nullptr || CFArrayGetCount(values) == 0 ? nullptr
                                                             : cf_string_copy(CFArrayGetValueAtIndex(values, 0));
}

// Every value of the attribute `key` joined with commas.
static char *record_list(CFDictionaryRef record, const char *key) {
    CFArrayRef values = record_values(record, key);
    size_t used = 0;
    char *list = calloc(1, 1);
    for (CFIndex index = 0; values != nullptr && index < CFArrayGetCount(values); ++index) {
        char *value = cf_string_copy(CFArrayGetValueAtIndex(values, index));
        if (value == nullptr) {
            continue;
        }
        size_t length = strlen(value);
        list = realloc(list, used + length + 2);
        if (used > 0) {
            list[used++] = ',';
        }
        memcpy(list + used, value, length + 1);
        used += length;
        free(value);
    }
    return list;
}

static bool record_id(CFDictionaryRef record, const char *key, uint32_t *id) {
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

static void hex_append(char *out, const uint8_t *bytes, size_t size) {
    for (size_t index = 0; index < size; ++index) {
        snprintf(out + 2 * index, 3, "%02x", bytes[index]);
    }
}

// The crypt(3) setting that stands for a SALTED-SHA512-PBKDF2 verifier: "$pbkdf2-sha512$rounds$salt$entropy".
static char *shadow_setting(CFDictionaryRef record) {
    CFArrayRef values = record_values(record, "ShadowHashData");
    if (values == nullptr || CFArrayGetCount(values) == 0 ||
        CFGetTypeID(CFArrayGetValueAtIndex(values, 0)) != CFDataGetTypeID()) {
        return nullptr;
    }
    CFPropertyListRef hashes =
        CFPropertyListCreateWithData(nullptr, CFArrayGetValueAtIndex(values, 0), kCFPropertyListImmutable, nullptr,
                                     nullptr);
    if (hashes == nullptr) {
        return nullptr;
    }
    char *setting = nullptr;
    CFTypeRef pbkdf2 = CFGetTypeID(hashes) == CFDictionaryGetTypeID()
                           ? CFDictionaryGetValue(hashes, CFSTR("SALTED-SHA512-PBKDF2"))
                           : nullptr;
    if (pbkdf2 != nullptr && CFGetTypeID(pbkdf2) == CFDictionaryGetTypeID()) {
        CFTypeRef salt = CFDictionaryGetValue(pbkdf2, CFSTR("salt"));
        CFTypeRef entropy = CFDictionaryGetValue(pbkdf2, CFSTR("entropy"));
        CFTypeRef iterations = CFDictionaryGetValue(pbkdf2, CFSTR("iterations"));
        uint32_t rounds = 0;
        if (salt != nullptr && CFGetTypeID(salt) == CFDataGetTypeID() && entropy != nullptr &&
            CFGetTypeID(entropy) == CFDataGetTypeID() && iterations != nullptr &&
            CFGetTypeID(iterations) == CFNumberGetTypeID() &&
            CFNumberGetValue(iterations, kCFNumberSInt32Type, &rounds) && rounds > 0) {
            size_t salt_size = (size_t)CFDataGetLength(salt);
            size_t entropy_size = (size_t)CFDataGetLength(entropy);
            setting = malloc(sizeof(pbkdf2_prefix) + 16 + 2 * (salt_size + entropy_size) + 2);
            int length = sprintf(setting, "%s%u$", pbkdf2_prefix, rounds);
            hex_append(setting + length, CFDataGetBytePtr(salt), salt_size);
            length += (int)(2 * salt_size);
            setting[length++] = '$';
            hex_append(setting + length, CFDataGetBytePtr(entropy), entropy_size);
        }
    }
    CFRelease(hashes);
    return setting;
}

// MARK: - Directory

static bool directory_stamp(int base, const char *name, struct timespec *time, ino_t *inode) {
    struct stat info;
    if (fstatat(base, name, &info, 0) != 0) {
        *time = (struct timespec){};
        *inode = 0;
        return false;
    }
    *time = info.st_mtimespec;
    *inode = info.st_ino;
    return true;
}

typedef void (*record_visitor)(struct darwin_directory *directory, CFDictionaryRef record);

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
        CFPropertyListRef record = plist_read(dirfd(listing), entry->d_name);
        if (record != nullptr) {
            visit(directory, record);
            CFRelease(record);
        }
    }
    closedir(listing);
}

static void user_record_add(struct darwin_directory *directory, CFDictionaryRef record) {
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

static void group_record_add(struct darwin_directory *directory, CFDictionaryRef record) {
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

static bool same_time(struct timespec left, struct timespec right) {
    return left.tv_sec == right.tv_sec && left.tv_nsec == right.tv_nsec;
}

// Returns the directory with the container's directory lock held, reading it again when its records changed.
static struct darwin_directory *directory_lock(darwin_container *container) {
    pthread_mutex_lock(&container->directory_lock);
    int base = darwin_namespace_open(container, directory_path, O_RDONLY | O_DIRECTORY);
    struct darwin_directory current = {};
    if (base >= 0) {
        directory_stamp(base, "users", &current.users_time, &current.users_inode);
        directory_stamp(base, "groups", &current.groups_time, &current.groups_inode);
    }
    struct darwin_directory *directory = container->directory;
    if (directory == nullptr || !same_time(directory->users_time, current.users_time) ||
        !same_time(directory->groups_time, current.groups_time) || directory->users_inode != current.users_inode ||
        directory->groups_inode != current.groups_inode) {
        directory_free(directory);
        directory = calloc(1, sizeof(*directory));
        *directory = current;
        if (base >= 0) {
            records_read(base, "users", directory, user_record_add);
            records_read(base, "groups", directory, group_record_add);
        }
        qsort(directory->users, directory->user_count, sizeof(user_entry), user_order);
        qsort(directory->groups, directory->group_count, sizeof(group_entry), group_order);
        container->directory = directory;
    }
    if (base >= 0) {
        close(base);
    }
    return directory;
}

static void directory_unlock(darwin_container *container) {
    pthread_mutex_unlock(&container->directory_lock);
}

static const user_entry *user_by_name(const struct darwin_directory *directory, const char *name) {
    for (size_t index = 0; index < directory->user_count; ++index) {
        if (strcmp(directory->users[index].name, name) == 0) {
            return &directory->users[index];
        }
    }
    return nullptr;
}

static const user_entry *user_by_uid(const struct darwin_directory *directory, uid_t uid) {
    for (size_t index = 0; index < directory->user_count; ++index) {
        if (directory->users[index].uid == uid) {
            return &directory->users[index];
        }
    }
    return nullptr;
}

static const group_entry *group_by_name(const struct darwin_directory *directory, const char *name) {
    for (size_t index = 0; index < directory->group_count; ++index) {
        if (strcmp(directory->groups[index].name, name) == 0) {
            return &directory->groups[index];
        }
    }
    return nullptr;
}

static const group_entry *group_by_gid(const struct darwin_directory *directory, gid_t gid) {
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

static bool group_has_user(const group_entry *group, const char *name, const char *uuid) {
    return list_contains(group->members, name) || list_contains(group->member_uuids, uuid);
}

// Fills `groups` with `base` followed by the other groups of `name`; returns how many there are.
static int memberships_locked(const struct darwin_directory *directory, const char *name, gid_t base, gid_t *groups,
                              int capacity) {
    const user_entry *user = user_by_name(directory, name);
    int count = 0;
    if (capacity > 0) {
        groups[0] = base;
    }
    count++;
    for (size_t index = 0; index < directory->group_count; ++index) {
        const group_entry *group = &directory->groups[index];
        if (group->gid == base || !group_has_user(group, name, user == nullptr ? nullptr : user->uuid)) {
            continue;
        }
        if (count < capacity) {
            groups[count] = group->gid;
        }
        count++;
    }
    return count;
}

darwin_cred *darwin_users_login(darwin_container *container, const char *name) {
    gid_t groups[DARWIN_NGROUPS];
    struct darwin_directory *directory = directory_lock(container);
    const user_entry *user = user_by_name(directory, name);
    uid_t uid = user == nullptr ? 0 : user->uid;
    int count = user == nullptr ? 0 : memberships_locked(directory, user->name, user->gid, groups, (int)DARWIN_NGROUPS);
    directory_unlock(container);
    if (user == nullptr) {
        return nullptr;
    }
    darwin_cred *cred = darwin_cred_create(uid, groups, (uint32_t)(count < (int)DARWIN_NGROUPS ? count : DARWIN_NGROUPS));
    strlcpy(cred->login, name, sizeof(cred->login));
    return cred;
}

bool darwin_users_name(darwin_container *container, uid_t uid, char *name, size_t size) {
    const struct darwin_directory *directory = directory_lock(container);
    const user_entry *user = user_by_uid(directory, uid);
    if (user != nullptr) {
        strlcpy(name, user->name, size);
    }
    directory_unlock(container);
    return user != nullptr;
}

bool darwin_users_home(darwin_container *container, uid_t uid, char home[DARWIN_PATH_MAX],
                       char shell[DARWIN_PATH_MAX]) {
    const struct darwin_directory *directory = directory_lock(container);
    const user_entry *user = user_by_uid(directory, uid);
    bool found = user != nullptr && user->home != nullptr;
    if (found) {
        strlcpy(home, user->home, DARWIN_PATH_MAX);
    }
    if (found && shell != nullptr) {
        strlcpy(shell, user->shell != nullptr ? user->shell : "", DARWIN_PATH_MAX);
    }
    directory_unlock(container);
    return found;
}

// MARK: - Password database

static darwin_container *current_container(void) {
    return darwin_process_current()->container;
}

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
        return user_by_name(directory, request->name);
    case QUERY_ID:
        return user_by_uid(directory, request->id);
    case QUERY_INDEX:
        return request->index < directory->user_count ? &directory->users[request->index] : nullptr;
    }
    return nullptr;
}

// Copies the user that `request` finds into `out`; returns 0, ERANGE, or -1 when there is none.
static int passwd_find(const query *request, struct passwd *out, char *buffer, size_t size) {
    darwin_container *container = current_container();
    const struct darwin_directory *directory = directory_lock(container);
    const user_entry *user = user_query(directory, request);
    int result = user == nullptr ? -1 : passwd_out(user, out, buffer, size);
    directory_unlock(container);
    return result;
}

static struct passwd *passwd_static(const query *request) {
    darwin_libc *libc = darwin_libc_current();
    return passwd_find(request, &libc->passwd, libc->passwd_buffer, sizeof(libc->passwd_buffer)) == 0 ? &libc->passwd
                                                                                                     : nullptr;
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
    darwin_libc_current()->passwd_cursor = 0;
}
DARWIN_SHIM(setpwent)

int shim_setpassent(int stay_open) {
    (void)stay_open;
    shim_setpwent();
    return 1;
}
DARWIN_SHIM(setpassent)

void shim_endpwent(void) {
    darwin_libc_current()->passwd_cursor = 0;
}
DARWIN_SHIM(endpwent)

struct passwd *shim_getpwent(void) {
    darwin_libc *libc = darwin_libc_current();
    struct passwd *result = passwd_static(&(query){.kind = QUERY_INDEX, .index = libc->passwd_cursor});
    if (result != nullptr) {
        libc->passwd_cursor++;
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
        return group_by_name(directory, request->name);
    case QUERY_ID:
        return group_by_gid(directory, request->id);
    case QUERY_INDEX:
        return request->index < directory->group_count ? &directory->groups[request->index] : nullptr;
    }
    return nullptr;
}

static struct group *group_static(const query *request) {
    darwin_container *container = current_container();
    darwin_libc *libc = darwin_libc_current();
    const struct darwin_directory *directory = directory_lock(container);
    const group_entry *group = group_query(directory, request);
    bool found = group != nullptr && group_out(group, &libc->group, libc->group_members,
                                               sizeof(libc->group_members) / sizeof(libc->group_members[0]),
                                               libc->group_buffer, sizeof(libc->group_buffer)) == 0;
    directory_unlock(container);
    return found ? &libc->group : nullptr;
}

// Places the member list after the strings in the caller's buffer, aligned for pointers.
static int group_reentrant(const query *request, struct group *out, char *buffer, size_t size, struct group **result) {
    darwin_container *container = current_container();
    const struct darwin_directory *directory = directory_lock(container);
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
    directory_unlock(container);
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
    darwin_libc_current()->group_cursor = 0;
}
DARWIN_SHIM(setgrent)

int shim_setgroupent(int stay_open) {
    (void)stay_open;
    shim_setgrent();
    return 1;
}
DARWIN_SHIM(setgroupent)

void shim_endgrent(void) {
    darwin_libc_current()->group_cursor = 0;
}
DARWIN_SHIM(endgrent)

struct group *shim_getgrent(void) {
    darwin_libc *libc = darwin_libc_current();
    struct group *result = group_static(&(query){.kind = QUERY_INDEX, .index = libc->group_cursor});
    if (result != nullptr) {
        libc->group_cursor++;
    }
    return result;
}
DARWIN_SHIM(getgrent)

int shim_getgrouplist(const char *name, int base, int *groups, int *count) {
    darwin_container *container = current_container();
    const struct darwin_directory *directory = directory_lock(container);
    int total = memberships_locked(directory, name, (gid_t)base, (gid_t *)groups, *count);
    directory_unlock(container);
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
    darwin_container *container = current_container();
    const struct darwin_directory *directory = directory_lock(container);
    int count = memberships_locked(directory, name, base, nullptr, 0);
    gid_t *list = darwin_malloc((size_t)count * sizeof(gid_t));
    if (list != nullptr) {
        memberships_locked(directory, name, base, list, count);
    }
    directory_unlock(container);
    *groups = list;
    return list == nullptr ? -1 : count;
}
DARWIN_SHIM(getgrouplist_2)

int32_t shim_getgroupcount(const char *name, gid_t base) {
    darwin_container *container = current_container();
    const struct darwin_directory *directory = directory_lock(container);
    int count = memberships_locked(directory, name, base, nullptr, 0);
    directory_unlock(container);
    return count;
}
DARWIN_SHIM(getgroupcount)

// user_from_uid and group_from_gid return names that stay valid, so each lookup is kept.
typedef struct darwin_name_cache {
    struct darwin_name_cache *next;
    uint32_t id;
    char name[];
} darwin_name_cache;

static const char *name_cached(darwin_name_cache **cache, uint32_t id, const char *name) {
    for (darwin_name_cache *entry = *cache; entry != nullptr; entry = entry->next) {
        if (entry->id == id) {
            return entry->name;
        }
    }
    size_t length = strlen(name) + 1;
    darwin_name_cache *entry = darwin_malloc(sizeof(*entry) + length);
    if (entry == nullptr) {
        return nullptr;
    }
    entry->id = id;
    memcpy(entry->name, name, length);
    entry->next = *cache;
    *cache = entry;
    return entry->name;
}

char *shim_user_from_uid(uid_t uid, int nouser) {
    darwin_libc *libc = darwin_libc_current();
    struct passwd *user = shim_getpwuid(uid);
    char number[16];
    if (user == nullptr) {
        if (nouser) {
            return nullptr;
        }
        snprintf(number, sizeof(number), "%u", uid);
    }
    return (char *)name_cached(&libc->user_names, uid, user == nullptr ? number : user->pw_name);
}
DARWIN_SHIM(user_from_uid)

char *shim_group_from_gid(gid_t gid, int nogroup) {
    darwin_libc *libc = darwin_libc_current();
    struct group *group = shim_getgrgid(gid);
    char number[16];
    if (group == nullptr) {
        if (nogroup) {
            return nullptr;
        }
        snprintf(number, sizeof(number), "%u", gid);
    }
    return (char *)name_cached(&libc->group_names, gid, group == nullptr ? number : group->gr_name);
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
    darwin_container *container = current_container();
    const struct darwin_directory *directory = directory_lock(container);
    const user_entry *user = user_by_uid(directory, uid);
    uuid_for(user == nullptr ? nullptr : user->uuid, user_uuid_prefix, uid, uuid);
    directory_unlock(container);
    return 0;
}
DARWIN_SHIM(mbr_uid_to_uuid)

int shim_mbr_gid_to_uuid(gid_t gid, uuid_t uuid) {
    darwin_container *container = current_container();
    const struct darwin_directory *directory = directory_lock(container);
    const group_entry *group = group_by_gid(directory, gid);
    uuid_for(group == nullptr ? nullptr : group->uuid, group_uuid_prefix, gid, uuid);
    directory_unlock(container);
    return 0;
}
DARWIN_SHIM(mbr_gid_to_uuid)

int shim_mbr_uuid_to_id(const uuid_t uuid, id_t *id, int *type) {
    darwin_container *container = current_container();
    const struct darwin_directory *directory = directory_lock(container);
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
    directory_unlock(container);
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
    darwin_container *container = current_container();
    const struct darwin_directory *directory = directory_lock(container);
    const user_entry *entry = user_by_uid(directory, user_id);
    const group_entry *target = group_by_gid(directory, group_id);
    *member = entry != nullptr && target != nullptr &&
              (entry->gid == group_id || group_has_user(target, entry->name, entry->uuid));
    directory_unlock(container);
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

// Derives the verifier of `key` for a "$pbkdf2-sha512$rounds$salt$entropy" setting into `out`.
static bool pbkdf2_crypt(const char *key, const char *setting, char *out, size_t size) {
    char *end;
    unsigned long rounds = strtoul(setting + sizeof(pbkdf2_prefix) - 1, &end, 10);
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
    hex_append(out + prefix, entropy, sizeof(entropy));
    return true;
}

char *shim_crypt(const char *key, const char *setting) {
    darwin_libc *libc = darwin_libc_current();
    if (strncmp(setting, pbkdf2_prefix, sizeof(pbkdf2_prefix) - 1) == 0) {
        if (!pbkdf2_crypt(key, setting, libc->crypt_result, sizeof(libc->crypt_result))) {
            errno = EINVAL;
            return nullptr;
        }
        return libc->crypt_result;
    }
    const char *result = crypt(key, setting);
    if (result == nullptr) {
        return nullptr;
    }
    strlcpy(libc->crypt_result, result, sizeof(libc->crypt_result));
    return libc->crypt_result;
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

// Creates the directory at the guest path `path` owned by `attr` unless it exists.
static void folder_create(darwin_container *container, const char *path, const darwin_attr *attr) {
    darwin_node node;
    if (!darwin_namespace_resolve(container, path, true, &node) || node.kind != DARWIN_NODE_HOST || node.exists ||
        (node.mount->options.flags & MNT_RDONLY) != 0) {
        return;
    }
    if (mkdirat(node.mount->fd, node.rel, darwin_meta_host_mode(attr->mode)) != 0) {
        return;
    }
    struct stat info;
    if (fstatat(node.mount->fd, node.rel, &info, AT_SYMLINK_NOFOLLOW) == 0) {
        darwin_meta_set(node.mount, -1, node.rel, &info, attr);
    }
}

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
    darwin_container *container = current_container();
    const darwin_cred *cred = darwin_cred_current();
    char folder[DARWIN_PATH_MAX];
    user_folder(cred->uid, folder, sizeof(folder));
    char parent[DARWIN_PATH_MAX];
    snprintf(parent, sizeof(parent), "%.*s", (int)(strrchr(folder, '/') - folder), folder);
    folder_create(container, parent, &(darwin_attr){.uid = 0, .gid = 0, .mode = S_IFDIR | 0755});
    folder_create(container, folder, &(darwin_attr){.uid = cred->uid, .gid = cred->groups[0], .mode = S_IFDIR | 0755});
    char path[DARWIN_PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", folder, leaf);
    folder_create(container, path, &(darwin_attr){.uid = cred->uid, .gid = cred->groups[0], .mode = S_IFDIR | 0700});
    int length = snprintf(buffer, size, "%s/", path);
    return (size_t)length + 1;
}

// MARK: - Data layer

static CFArrayRef string_array(const char *value) {
    CFStringRef string = CFStringCreateWithCString(nullptr, value, kCFStringEncodingUTF8);
    CFArrayRef array = CFArrayCreate(nullptr, (const void **)&string, 1, &kCFTypeArrayCallBacks);
    CFRelease(string);
    return array;
}

static void record_set(CFMutableDictionaryRef record, const char *key, const char *value) {
    CFStringRef name = CFStringCreateWithCString(nullptr, key, kCFStringEncodingUTF8);
    CFArrayRef values = string_array(value);
    CFDictionarySetValue(record, name, values);
    CFRelease(values);
    CFRelease(name);
}

static void record_append(CFMutableDictionaryRef record, const char *key, const char *value) {
    CFStringRef name = CFStringCreateWithCString(nullptr, key, kCFStringEncodingUTF8);
    CFStringRef string = CFStringCreateWithCString(nullptr, value, kCFStringEncodingUTF8);
    CFTypeRef existing = CFDictionaryGetValue(record, name);
    CFMutableArrayRef values = existing != nullptr && CFGetTypeID(existing) == CFArrayGetTypeID()
                                   ? CFArrayCreateMutableCopy(nullptr, 0, existing)
                                   : CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks);
    if (!CFArrayContainsValue(values, CFRangeMake(0, CFArrayGetCount(values)), string)) {
        CFArrayAppendValue(values, string);
    }
    CFDictionarySetValue(record, name, values);
    CFRelease(values);
    CFRelease(string);
    CFRelease(name);
}

static CFDataRef shadow_hash(const char *password) {
    uint8_t salt[PBKDF2_SALT_SIZE];
    uint8_t entropy[PBKDF2_ENTROPY_SIZE];
    arc4random_buf(salt, sizeof(salt));
    CCKeyDerivationPBKDF(kCCPBKDF2, password, strlen(password), salt, sizeof(salt), kCCPRFHmacAlgSHA512,
                         PBKDF2_ITERATIONS, entropy, sizeof(entropy));
    CFMutableDictionaryRef pbkdf2 =
        CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDataRef salt_data = CFDataCreate(nullptr, salt, sizeof(salt));
    CFDataRef entropy_data = CFDataCreate(nullptr, entropy, sizeof(entropy));
    int rounds = PBKDF2_ITERATIONS;
    CFNumberRef iterations = CFNumberCreate(nullptr, kCFNumberIntType, &rounds);
    CFDictionarySetValue(pbkdf2, CFSTR("salt"), salt_data);
    CFDictionarySetValue(pbkdf2, CFSTR("entropy"), entropy_data);
    CFDictionarySetValue(pbkdf2, CFSTR("iterations"), iterations);
    CFRelease(salt_data);
    CFRelease(entropy_data);
    CFRelease(iterations);
    CFDictionaryRef hashes = CFDictionaryCreate(nullptr, (const void **)&(CFStringRef){CFSTR("SALTED-SHA512-PBKDF2")},
                                                (const void **)&pbkdf2, 1, &kCFTypeDictionaryKeyCallBacks,
                                                &kCFTypeDictionaryValueCallBacks);
    CFRelease(pbkdf2);
    CFDataRef data = CFPropertyListCreateData(nullptr, hashes, kCFPropertyListBinaryFormat_v1_0, 0, nullptr);
    CFRelease(hashes);
    return data;
}

// Writes the record to `name` in the directory `fd` through a temporary file, owned by root and readable by root
// only, as the directory keeps its records. Returns 0 or an errno value.
static int record_write(const char *data_path, int fd, const char *kind, const char *name,
                        CFDictionaryRef record) {
    CFDataRef data = CFPropertyListCreateData(nullptr, record, kCFPropertyListBinaryFormat_v1_0, 0, nullptr);
    char temporary[NAME_MAX + 1];
    snprintf(temporary, sizeof(temporary), ".%s.%08x", name, arc4random());
    int file = openat(fd, temporary, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    int error = file < 0 ? errno : 0;
    if (error == 0) {
        size_t size = (size_t)CFDataGetLength(data);
        error = write(file, CFDataGetBytePtr(data), size) == (ssize_t)size ? 0 : errno;
        close(file);
        if (error == 0 && renameat(fd, temporary, fd, name) != 0) {
            error = errno;
        }
        if (error != 0) {
            unlinkat(fd, temporary, 0);
        }
    }
    CFRelease(data);
    if (error == 0) {
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s/%s", directory_path + 1, kind, name);
        error = swipterm_darwin_data_set_attributes(data_path, path, 0, 0, S_IFREG | 0600);
    }
    return error;
}

int darwin_users_add(const char *data_path, const char *name, const char *real_name, uid_t uid, gid_t primary_gid,
                     const char *home, const char *shell, const char *password, bool administrator) {
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", data_path, directory_path + 1);
    int base = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (base < 0) {
        return errno;
    }
    int users = openat(base, "users", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int groups = openat(base, "groups", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    close(base);
    int error = users < 0 || groups < 0 ? errno : 0;
    char file[NAME_MAX + 1];
    uuid_t uuid;
    char uuid_text[37];
    uuid_generate_random(uuid);
    uuid_unparse_upper(uuid, uuid_text);
    if (error == 0) {
        CFMutableDictionaryRef record =
            CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        char number[16];
        record_set(record, "name", name);
        record_set(record, "realname", real_name);
        snprintf(number, sizeof(number), "%u", uid);
        record_set(record, "uid", number);
        snprintf(number, sizeof(number), "%u", primary_gid);
        record_set(record, "gid", number);
        record_set(record, "home", home);
        record_set(record, "shell", shell);
        record_set(record, "generateduid", uuid_text);
        record_set(record, "passwd", "********");
        if (password != nullptr) {
            CFDataRef hash = shadow_hash(password);
            CFArrayRef values = CFArrayCreate(nullptr, (const void **)&hash, 1, &kCFTypeArrayCallBacks);
            CFDictionarySetValue(record, CFSTR("ShadowHashData"), values);
            CFRelease(values);
            CFRelease(hash);
        }
        snprintf(file, sizeof(file), "%s.plist", name);
        error = record_write(data_path, users, "users", file, record);
        CFRelease(record);
    }
    if (error == 0 && administrator) {
        CFMutableDictionaryRef group = (CFMutableDictionaryRef)plist_read(groups, "admin.plist");
        if (group == nullptr) {
            error = ENOENT;
        } else {
            record_append(group, "users", name);
            record_append(group, "groupmembers", uuid_text);
            error = record_write(data_path, groups, "groups", "admin.plist", group);
            CFRelease(group);
        }
    }
    if (users >= 0) {
        close(users);
    }
    if (groups >= 0) {
        close(groups);
    }
    return error;
}
