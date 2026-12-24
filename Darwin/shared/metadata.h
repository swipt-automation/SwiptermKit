#pragma once

#include "shared/credentials.h"
#include "shared/mounts.h"

typedef struct {
    uint32_t path;
    uint32_t uid;
    uint32_t gid;
    uint32_t mode;
} darwin_manifest_entry;

struct darwin_manifest {
    char magic[4];
    uint32_t version;
    uint32_t count;
    uint32_t strings_size;
    darwin_manifest_entry entries[];
};

const darwin_manifest *darwin_manifest_load(const void *data, size_t size);
bool darwin_manifest_attr(const darwin_mount *mount, const char *rel, darwin_attr *attr);

struct darwin_meta_cache *darwin_meta_cache_create(void);
void darwin_meta_cache_free(struct darwin_meta_cache *cache);
void darwin_meta_cache_lock(struct darwin_meta_cache *cache);
void darwin_meta_cache_unlock(struct darwin_meta_cache *cache);
// Empties the cache if a thread that no longer runs held its lock.
void darwin_meta_cache_reset(struct darwin_meta_cache *cache);

void darwin_meta_get(const darwin_mount *mount, int fd, const char *rel, const struct stat *info, darwin_attr *attr);
int darwin_meta_set(const darwin_mount *mount, int fd, const char *rel, const struct stat *info,
                    const darwin_attr *attr);
void darwin_meta_stat(const darwin_mount *mount, int fd, const char *rel, struct stat *info);
mode_t darwin_meta_host_mode(mode_t mode);
bool darwin_meta_hidden(const char *name);
uint32_t darwin_meta_hidden_flags(void);
