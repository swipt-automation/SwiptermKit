#pragma once

#include "shared/credentials.h"
#include "shared/mounts.h"

struct darwin_meta_cache *darwin_meta_cache_create(void);
void darwin_meta_cache_free(struct darwin_meta_cache *cache);

void darwin_meta_get(const darwin_mount *mount, int fd, const char *rel, const struct stat *info, darwin_attr *attr);
void darwin_meta_read(int fd, const char *path, uid_t owner, gid_t group, const struct stat *info, darwin_attr *attr);
int darwin_meta_set(const darwin_mount *mount, int fd, const char *rel, const struct stat *info,
                    const darwin_attr *attr);
void darwin_meta_stat(const darwin_mount *mount, int fd, const char *rel, struct stat *info);
mode_t darwin_meta_host_mode(mode_t mode);
bool darwin_meta_hidden(const char *name);
uint32_t darwin_meta_hidden_flags(void);
