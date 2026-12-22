#ifndef DARWIN_VFS_H
#define DARWIN_VFS_H

typedef struct darwin_mounts darwin_mounts;
typedef struct darwin_mount darwin_mount;
typedef struct darwin_manifest darwin_manifest;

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

typedef struct {
    pthread_mutex_t lock;
    _Atomic uint32_t readers;
    _Atomic(darwin_mounts *) mounts;
    _Atomic uint64_t generation;
    uint32_t next_device;
    const darwin_manifest *manifest;
    size_t manifest_size;
} darwin_vfs;

typedef enum {
    DARWIN_METADATA_XATTR,
    DARWIN_METADATA_NONE,
    DARWIN_METADATA_MANIFEST,
} darwin_metadata;

typedef enum {
    DARWIN_FD_DIR_NONE,
    DARWIN_FD_DIR_PROCESS,
} darwin_fd_directory;

typedef struct {
    uint32_t flags;
    uint32_t file_flags;
    darwin_metadata metadata;
    darwin_fd_directory fd_directory;
    uid_t owner;
    gid_t group;
    const char *manifest_prefix;
    bool mount_points;
    bool root_volume;
    bool removable;
    dev_t device;
} darwin_mount_options;

struct darwin_mount {
    _Atomic uint32_t refs;
    const char *guest;
    size_t guest_length;
    const char *host;
    size_t host_length;
    int fd;
    const char *leaf;
    bool directory;
    dev_t device;
    fsid_t host_fsid;
    darwin_mount_options options;
    darwin_mount *volume;
    char **made;
    size_t made_count;
    struct darwin_meta_cache *metadata_cache;
    const darwin_manifest *manifest;
};

struct darwin_node {
    darwin_mounts *mounts;
    darwin_mount *mount;
    struct directory_entry *directory;
    char rel[DARWIN_PATH_MAX];
    bool exists;
    struct stat host;
    bool has_parent;
    darwin_attr parent;
    char guest[DARWIN_PATH_MAX];
};

typedef enum {
    DARWIN_ACCESS_READ,
    DARWIN_ACCESS_WRITE,
    DARWIN_ACCESS_OWNER,
    DARWIN_ACCESS_CREATE,
    DARWIN_ACCESS_REMOVE,
} darwin_access;

typedef struct {
    int fd;
    const char *name;
} darwin_at;

#define DARWIN_NODE(name) darwin_node name __attribute__((cleanup(darwin_node_release))) = {}

int darwin_map_file(const char *path, void **data, size_t *size);
int darwin_mounts_init(darwin_container *container);
int darwin_mounts_publish(darwin_container *container);
void darwin_node_release(darwin_node *node);
bool darwin_node_resolve_at(int dirfd, const char *path, bool follow, darwin_node *node);
bool darwin_node_resolve_at_flags(int dirfd, const char *path, int flags, darwin_node *node);
dev_t darwin_mount_device(const char *path, int flags);
bool darwin_node_resolve_pair(int fromfd, const char *from, int tofd, const char *to, bool follow,
                              darwin_node *source, darwin_node *target);
bool darwin_node_resolve_open_at(int dirfd, const char *path, int flags, darwin_node *node);
bool darwin_namespace_resolve(darwin_container *container, const char *path, bool follow, darwin_node *node);
int darwin_namespace_open(darwin_container *container, const char *path, int flags);
int darwin_node_open_host(const darwin_node *node, int flags);
bool darwin_node_at(const darwin_node *node, darwin_access access, darwin_at *at);
int darwin_node_host_path(const darwin_node *node, char host[PATH_MAX]);
void darwin_node_attr(const darwin_node *node, darwin_attr *attr);
bool darwin_guest_path_from_host(darwin_container *container, const char *host, char guest[DARWIN_PATH_MAX]);
dev_t darwin_mount_allocate_device(darwin_container *container);
int darwin_mount_add(darwin_container *container, const char *host_path, const char *guest_path,
                     const darwin_mount_options *options);
int darwin_node_stat(const darwin_node *node, struct stat *info);
int darwin_node_access(const darwin_node *node, int mode, bool effective);
int darwin_open_at(int dirfd, const char *path, int flags, mode_t mode);
int darwin_node_statfs(const darwin_node *node, struct statfs *info);
void darwin_mounts_free(darwin_container *container);
int darwin_file_provide(int directory, const char *rel, const void *content, size_t size, mode_t mode);
int darwin_namespace_provide(darwin_container *container, const char *guest, const void *content, size_t size,
                             mode_t mode);

struct darwin_meta_cache *darwin_meta_cache_create(void);
void darwin_meta_cache_free(struct darwin_meta_cache *cache);
void darwin_meta_cache_locks(const darwin_mounts *mounts, bool lock);
bool darwin_manifest_attr(const darwin_mount *mount, const char *rel, darwin_attr *attr);

void darwin_meta_get(const darwin_mount *mount, int fd, const char *rel, const struct stat *info, darwin_attr *attr);
int darwin_meta_set(const darwin_mount *mount, int fd, const char *rel, const struct stat *info,
                    const darwin_attr *attr);
void darwin_meta_stat(const darwin_mount *mount, int fd, const char *rel, struct stat *info);
mode_t darwin_meta_host_mode(mode_t mode);
bool darwin_meta_hidden(const char *name);
uint32_t darwin_meta_hidden_flags(void);
const darwin_manifest *darwin_manifest_load(const void *data, size_t size);

typedef struct {
    int32_t fd;
    uint32_t type;
} darwin_fd_info;

#if DARWIN_RUNNER
int darwin_fd_list(darwin_fd_info **out);
int darwin_fd_init(void);
int darwin_fd_enter(void);
bool darwin_fd_public(int fd);
int darwin_fd_created(int fd);
int shim_getdtablesize(void);
int darwin_fd_private(int fd);
#else
static inline int darwin_fd_private(int fd) {
    return fd;
}
#endif
bool darwin_fd_visible(int fd);
bool darwin_fd_resolve(int fd, darwin_node *node);
int darwin_fd_statfs(int fd, struct statfs *info);
bool darwin_path_to_guest(const char *host, char guest[DARWIN_PATH_MAX]);
int darwin_sandbox_load(const char *profile);
const char *darwin_sandbox_profile(void);
bool darwin_sandbox_permits(const char *operation, const char *guest);

int shim_openat(int dirfd, const char *path, int flags, ...);
int shim_open(const char *path, int flags, ...);
int shim_fstat(int fd, struct stat *info);
int shim_chdir(const char *path);
char *shim_getcwd(char *buffer, size_t size);

#endif
