#include "runner/system/users.h"

#include "runner/filesystem/filesystem.h"
#include "runner/process/credentials.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "runner/state.h"
#include "shared/allocation.h"
#include "shared/directory.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct static_records {
    struct passwd passwd;
    char passwd_buffer[2048];
    struct group group;
    alignas(char *) char group_buffer[2048];
    // Holds a group that does not fit in group_buffer.
    char *large_group;
    size_t large_group_size;
    size_t passwd_cursor;
    size_t group_cursor;
};

DARWIN_THREAD_STATE(struct static_records, records)
#define records (*records_state())

static int passwd_out(const user_entry *user, struct passwd *out, char *buffer, size_t size) {
    const char *password = user->password != nullptr && darwin_cred_current()->uid == 0 ? user->password : "********";
    const char *strings[] = {
        user->name, password, user->gecos ?: "", user->home ?: "/var/empty", user->shell ?: "/usr/bin/false", "",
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
    const struct darwin_directory *directory = darwin_directory_lock(&darwin_runtime);
    const user_entry *user = user_query(directory, request);
    int result = user != nullptr ? passwd_out(user, out, buffer, size) : directory->error ?: -1;
    darwin_directory_unlock(&darwin_runtime);
    return result;
}

static struct passwd *passwd_static(const query *request) {
    int error = passwd_find(request, &records.passwd, records.passwd_buffer, sizeof(records.passwd_buffer));
    if (error > 0) {
        errno = error;
    }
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
DARWIN_SHIM_AS(endpwent, shim_setpwent)

int shim_setpassent(int stay_open) {
    (void)stay_open;
    shim_setpwent();
    return 1;
}
DARWIN_SHIM(setpassent)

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

static size_t group_strings(const group_entry *group) {
    size_t size = strlen(group->name) + 3 + strlen(group->members) + 1;
    return (size + sizeof(char *) - 1) & ~(sizeof(char *) - 1);
}

static int group_fill(const group_entry *group, struct group *out, char *buffer, size_t size) {
    size_t offset = group_strings(group);
    return offset >= size
               ? ERANGE
               : group_out(group, out, (char **)(buffer + offset), (size - offset) / sizeof(char *), buffer, offset);
}

static int group_keep(const group_entry *group) {
    size_t members = 2;
    for (const char *next = group->members; (next = strchr(next, ',')); ++next) {
        ++members;
    }
    size_t size = group_strings(group) + members * sizeof(char *);
    if (size <= sizeof(records.group_buffer)) {
        return group_fill(group, &records.group, records.group_buffer, sizeof(records.group_buffer));
    }
    if (size > records.large_group_size) {
        char *buffer = process_realloc(records.large_group, size);
        if (!buffer) {
            return ENOMEM;
        }
        records.large_group = buffer;
        records.large_group_size = size;
    }
    return group_fill(group, &records.group, records.large_group, records.large_group_size);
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
    const struct darwin_directory *directory = darwin_directory_lock(&darwin_runtime);
    const group_entry *group = group_query(directory, request);
    int error = group ? group_keep(group) : directory->error;
    if (error) {
        errno = error;
    }
    darwin_directory_unlock(&darwin_runtime);
    return group && !error ? &records.group : nullptr;
}

static int group_reentrant(const query *request, struct group *out, char *buffer, size_t size, struct group **result) {
    const struct darwin_directory *directory = darwin_directory_lock(&darwin_runtime);
    const group_entry *group = group_query(directory, request);
    int error = group == nullptr ? directory->error : 0;
    *result = nullptr;
    if (group != nullptr) {
        error = group_fill(group, out, buffer, size);
        *result = error == 0 ? out : nullptr;
    }
    darwin_directory_unlock(&darwin_runtime);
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
DARWIN_SHIM_AS(endgrent, shim_setgrent)

int shim_setgroupent(int stay_open) {
    (void)stay_open;
    shim_setgrent();
    return 1;
}
DARWIN_SHIM(setgroupent)

struct group *shim_getgrent(void) {
    struct group *result = group_static(&(query){.kind = QUERY_INDEX, .index = records.group_cursor});
    if (result != nullptr) {
        records.group_cursor++;
    }
    return result;
}
DARWIN_SHIM(getgrent)

int shim_getgrouplist(const char *name, int base, int *groups, int *count) {
    const struct darwin_directory *directory = darwin_directory_lock(&darwin_runtime);
    int total = darwin_memberships_locked(directory, name, (gid_t)base, (gid_t *)groups, *count);
    darwin_directory_unlock(&darwin_runtime);
    bool fits = total <= *count;
    *count = fits ? total : *count;
    if (!fits) {
        errno = EINVAL;
        return -1;
    }
    return 0;
}
DARWIN_SHIM(getgrouplist)

int shim_initgroups(const char *name, int base) {
    gid_t groups[DARWIN_NGROUPS];
    int count = (int)DARWIN_NGROUPS;
    shim_getgrouplist(name, base, (int *)groups, &count);
    return shim_setgroups(count, groups);
}
DARWIN_SHIM(initgroups)

int32_t shim_getgrouplist_2(const char *name, gid_t base, gid_t **groups) {
    if (name == nullptr || groups == nullptr) {
        return 0;
    }
    const struct darwin_directory *directory = darwin_directory_lock(&darwin_runtime);
    int count = darwin_memberships_locked(directory, name, base, nullptr, 0);
    gid_t *found = runtime_malloc((size_t)count * sizeof(gid_t));
    if (found != nullptr) {
        darwin_memberships_locked(directory, name, base, found, count);
    }
    darwin_directory_unlock(&darwin_runtime);
    gid_t *list = found != nullptr ? guest_malloc((size_t)count * sizeof(gid_t)) : nullptr;
    if (list != nullptr) {
        memcpy(list, found, (size_t)count * sizeof(gid_t));
    }
    runtime_free(found);
    *groups = list;
    return list == nullptr ? -1 : count;
}
DARWIN_SHIM(getgrouplist_2)

int32_t shim_getgroupcount(const char *name, gid_t base) {
    const struct darwin_directory *directory = darwin_directory_lock(&darwin_runtime);
    int count = darwin_memberships_locked(directory, name, base, nullptr, 0);
    darwin_directory_unlock(&darwin_runtime);
    return count;
}
DARWIN_SHIM(getgroupcount)

// user_from_uid and group_from_gid return names that stay valid, so each lookup is kept.
typedef struct cached_name {
    struct cached_name *next;
    uint32_t id;
    char name[];
} cached_name;

static char *name_from_id(uint32_t id, bool group, bool required) {
    static cached_name *user_names, *group_names;
    cached_name **cache = group ? &group_names : &user_names;
    const struct darwin_directory *directory = darwin_directory_lock(&darwin_runtime);
    const user_entry *user = group ? nullptr : darwin_user_by_uid(directory, id);
    const group_entry *member = group ? darwin_group_by_gid(directory, id) : nullptr;
    const char *name = user != nullptr ? user->name : member != nullptr ? member->name : nullptr;
    if (name == nullptr && required) {
        darwin_directory_unlock(&darwin_runtime);
        return nullptr;
    }
    char number[16];
    if (name == nullptr) {
        snprintf(number, sizeof(number), "%u", id);
        name = number;
    }
    cached_name *entry = *cache;
    while (entry && (entry->id != id || strcmp(entry->name, name) != 0)) {
        entry = entry->next;
    }
    if (entry == nullptr) {
        size_t length = strlen(name) + 1;
        entry = process_malloc(sizeof(*entry) + length);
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

// MARK: - Shells

struct shells_file {
    FILE *file;
    size_t index;
    bool opened;
    char line[PATH_MAX];
};
DARWIN_THREAD_STATE(struct shells_file, shells)
#define shells (*shells_state())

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
        shells.file = darwin_fdopen(fd, "r");
        if (!shells.file) {
            shim_close(fd);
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
