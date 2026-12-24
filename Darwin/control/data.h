#pragma once

#include "shared/mounts.h"

int darwin_data_lock(const char *path);
int darwin_data_prepare(darwin_container *container, char **error_message);
// A mount of the data volume for working on it outside a running container.
int darwin_data_mount_open(const char *data_path, darwin_mount *mount, char **error_message);
void darwin_data_mount_close(darwin_mount *mount);
int darwin_users_add(darwin_container *container, const char *name, const char *real_name, uid_t uid, gid_t primary_gid,
                     const char *home, const char *shell, const char *password, bool administrator);
