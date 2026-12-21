#pragma once

#include "darwin_internal.h"

#define DARWIN_DIRECTORY_PATH "/private/var/db/dslocal/nodes/Default"
#define PBKDF2_PREFIX "$pbkdf2-sha512$"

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
    char *password;
    uid_t uid;
    gid_t gid;
} user_entry;

typedef struct {
    char *name;
    char *uuid;
    gid_t gid;
    char *members;
    char *member_uuids;
} group_entry;

typedef struct {
    dev_t device;
    ino_t inode;
} directory_file_id;

typedef struct {
    directory_file_id id;
    struct timespec modified;
} record_stamp;

struct darwin_directory {
    int base;
    dev_t device;
    directory_file_id base_id;
    record_stamp users_stamp;
    record_stamp groups_stamp;
    user_entry *users;
    size_t user_count;
    group_entry *groups;
    size_t group_count;
};

struct darwin_directory *darwin_directory_lock(darwin_container *container);
void darwin_directory_unlock(darwin_container *container);
const user_entry *darwin_user_by_name(const struct darwin_directory *directory, const char *name);
const user_entry *darwin_user_by_uid(const struct darwin_directory *directory, uid_t uid);
const group_entry *darwin_group_by_name(const struct darwin_directory *directory, const char *name);
const group_entry *darwin_group_by_gid(const struct darwin_directory *directory, gid_t gid);
bool darwin_group_has_user(const group_entry *group, const char *name, const char *uuid);
int darwin_memberships_locked(const struct darwin_directory *directory, const char *name, gid_t base,
                              gid_t *groups, int capacity);
void darwin_hex_append(char *out, const uint8_t *bytes, size_t size);
