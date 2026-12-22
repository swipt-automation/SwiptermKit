#pragma once

#include <grp.h>
#include <pwd.h>
#include <uuid/uuid.h>

struct passwd *shim_getpwnam(const char *name);
struct group *shim_getgrnam(const char *name);
int shim_getgrouplist(const char *name, int base, int *groups, int *count);
int shim_mbr_uid_to_uuid(uid_t uid, uuid_t uuid);
