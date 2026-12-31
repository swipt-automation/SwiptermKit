#pragma once

#include "shared/fs_protocol.h"

#include <fcntl.h>
#include <mach/mach.h>

// The connection of this program to the server of an image. It is made when it is used for the first time, and then
// stays. The functions below return a negative error code on failure.
typedef struct fs_client fs_client;

typedef struct {
    fs_shm_header *shm;
    size_t shm_size;
    fs_ring_header *ring;
    size_t ring_size;
    int doorbell_fd;
    int vnode_fd;
    int image_fd;
} fs_link;

typedef int (*fs_client_connect_fn)(dev_t device, fs_link *link);

// `connect` is NULL for connections through the sockets below `run_path`, which has to stay valid.
void fs_clients_init(const char *run_path, fs_client_connect_fn connect);
// Returns NULL only without memory.
fs_client *fs_client_of(dev_t device);
dev_t fs_client_device(const fs_client *client);
// Returns the first one for NULL.
fs_client *fs_client_next(const fs_client *client);

typedef void (^fs_client_inherit_block)(fs_client *client, const fs_session_header *header, const fs_inherited_fd *fds);
// Starts the program with the identifier `pid`, which takes over what another one handed to it.
int fs_clients_begin(pid_t pid, fs_transfer_ref transfer, fs_client_inherit_block inherit);
// Ends the program, but keeps the connections.
void fs_clients_end(void);
// Keep others from using the clients while the process forks. The child has to call fs_clients_begin.
void fs_clients_fork_prepare(void);
void fs_clients_fork_parent(void);
void fs_clients_fork_child(void);

// Adds what the program hands over on this volume to `transfer`.
int fs_client_transfer_prepare(fs_client *client, fs_transfer_kind kind, uint32_t cwd_ofd,
                               const fs_transfer_item *items, uint32_t count, fs_transfer_ref *transfer);
void fs_transfer_abort(fs_transfer_ref transfer);

bool fs_client_ready(const fs_client *client);
bool fs_client_case_insensitive(fs_client *client);
bool fs_client_read_only(fs_client *client);
uint64_t fs_client_path_gen(fs_client *client);
uint64_t fs_client_dir_path_gen(fs_client *client);
int fs_client_image_ro_fd(fs_client *client);
bool fs_client_single_extent(fs_client *client, apfs_ino_t ino, uint64_t size, int *image_fd_out, off_t *offset_out);
// Becomes readable when there are events for what the program watches, or is -1 before the first watch.
int fs_client_vnode_fd(const fs_client *client);
// Returns NULL for another descriptor.
fs_client *fs_client_of_vnode_fd(int fd);
// Takes the events of all watches.
int fs_client_vnode_events(fs_client *client, void (^event)(const fs_vnode_event *event));
int fs_client_endpoint_path(const fs_client *client, apfs_ino_t ino, char out[PATH_MAX]);
bool fs_client_ofd_info(fs_client *client, uint32_t ofd_id, apfs_ino_t *ino_out, uint32_t *status_flags_out,
                        bool *shared_out);
bool fs_client_get_dir_cookie(fs_client *client, uint32_t ofd_id, uint64_t *cookie_out);
int fs_client_set_dir_cookie(fs_client *client, uint32_t ofd_id, uint64_t cookie);
bool fs_client_materialized(fs_client *client, apfs_ino_t ino);

int fs_client_lookup(fs_client *client, apfs_ino_t dir_ino, const char *name, size_t len, apfs_ino_t *out_ino,
                     uint8_t *out_dtype, apfs_stat *out_stat);
int fs_client_getattr(fs_client *client, apfs_ino_t ino, apfs_stat *out);
int fs_client_setattr(fs_client *client, apfs_ino_t ino, uint32_t mask, const apfs_stat *attr, apfs_stat *out);
// See darwin_fs_get_path.
int fs_client_get_path(fs_client *client, apfs_ino_t ino, char *buf, size_t size, bool *removed);

int fs_client_open(fs_client *client, apfs_ino_t ino, uint32_t open_flags, uint32_t *out_ofd_id, apfs_stat *out_stat);
int fs_client_create(fs_client *client, apfs_ino_t dir_ino, const char *name, size_t len, uint16_t mode,
                     uint32_t open_flags, uint32_t uid, uint32_t gid, uint32_t *out_ofd_id, apfs_stat *out_stat);
int fs_client_close(fs_client *client, uint32_t ofd_id);
void fs_client_close_async(fs_client *client, uint32_t ofd_id);
void fs_client_drain_async(fs_client *client);
int fs_client_dup_ofd(fs_client *client, uint32_t ofd_id);
int fs_client_promote_ofd(fs_client *client, uint32_t ofd_id, int64_t local_offset);
int fs_client_setfl(fs_client *client, uint32_t ofd_id, uint32_t status_flags);

ssize_t fs_client_pread(fs_client *client, apfs_ino_t ino, uint32_t ofd_id, void *buf, size_t count, uint64_t offset);
ssize_t fs_client_pwrite(fs_client *client, apfs_ino_t ino, uint32_t ofd_id, const void *buf, size_t count,
                         uint64_t offset, uint64_t *out_new_size);
ssize_t fs_client_read_shared(fs_client *client, uint32_t ofd_id, void *buf, size_t count);
ssize_t fs_client_write_shared(fs_client *client, uint32_t ofd_id, const void *buf, size_t count);
int fs_client_lseek_shared(fs_client *client, uint32_t ofd_id, int64_t offset, int whence, int64_t *out_pos);
int fs_client_truncate(fs_client *client, apfs_ino_t ino, uint64_t new_size);
// Both ends have to be multiples of the block size.
int fs_client_punch_hole(fs_client *client, apfs_ino_t ino, uint64_t start, uint64_t end);
// Stores all files of the volume.
int fs_client_sync(fs_client *client, bool full_sync);
int fs_client_fsync(fs_client *client, apfs_ino_t ino, bool full_sync);
int fs_client_seek_data_hole(fs_client *client, apfs_ino_t ino, uint64_t offset, bool find_hole, uint64_t *out_offset);

typedef bool (*fs_dirent_emit_fn)(void *ctx, apfs_ino_t ino, uint64_t next_cookie, uint8_t dtype, const char *name,
                                  uint16_t name_len);
int fs_client_readdir_iter(fs_client *client, apfs_ino_t dir_ino, uint32_t ofd_id, uint64_t *io_cookie,
                           size_t max_entries, fs_dirent_emit_fn emit, void *ctx, bool *eof_out);
int fs_client_readdir(fs_client *client, apfs_ino_t dir_ino, uint32_t ofd_id, uint64_t *io_cookie, apfs_dirent *out,
                      size_t max_entries, size_t *out_count);
int fs_client_mkdir(fs_client *client, apfs_ino_t dir_ino, const char *name, size_t len, uint16_t mode, uint32_t uid,
                    uint32_t gid, apfs_stat *out);
int fs_client_mknod(fs_client *client, apfs_ino_t dir_ino, const char *name, size_t len, uint16_t mode, uint32_t uid,
                    uint32_t gid, uint32_t rdev, apfs_stat *out);
int fs_client_symlink(fs_client *client, apfs_ino_t dir_ino, const char *name, size_t len, const char *target,
                      size_t target_len, uint16_t mode, uint32_t uid, uint32_t gid, apfs_stat *out);
ssize_t fs_client_readlink(fs_client *client, apfs_ino_t ino, char *buf, size_t size);
int fs_client_link(fs_client *client, apfs_ino_t ino, apfs_ino_t new_dir, const char *new_name, size_t new_len);
int fs_client_unlink(fs_client *client, apfs_ino_t dir_ino, const char *name, size_t len);
int fs_client_rmdir(fs_client *client, apfs_ino_t dir_ino, const char *name, size_t len);
int fs_client_rename(fs_client *client, apfs_ino_t old_dir, const char *old_name, size_t old_len, apfs_ino_t new_dir,
                     const char *new_name, size_t new_len, uint32_t flags);
int fs_client_clonefile(fs_client *client, apfs_ino_t src_ino, apfs_ino_t dst_dir, const char *dst_name, size_t dst_len,
                        const apfs_clone_options *options, bool directory, apfs_stat *out);
int fs_client_statfs(fs_client *client, apfs_statfs_info *out);

// Names have at most APFS_XATTR_NAME_MAX characters.
ssize_t fs_client_getxattr(fs_client *client, apfs_ino_t ino, const char *name, void *value, size_t size,
                           uint64_t position);
int fs_client_setxattr(fs_client *client, apfs_ino_t ino, const char *name, const void *value, size_t size,
                       uint64_t position, uint32_t flags);
int fs_client_removexattr(fs_client *client, apfs_ino_t ino, const char *name);
ssize_t fs_client_listxattr(fs_client *client, apfs_ino_t ino, char *names, size_t size);

// Both ends are part of the range. The timeout is in nanoseconds, and none makes it fail with -EAGAIN instead of
// waiting. Waiting fails with -EINTR after a signal that interrupts system calls.
int fs_client_lock(fs_client *client, uint32_t ofd_id, fs_lock_kind kind, bool exclusive, int64_t start, int64_t end,
                   uint64_t timeout);
int fs_client_unlock(fs_client *client, uint32_t ofd_id, fs_lock_kind kind, int64_t start, int64_t end);
// The conflict has no inode if there is none.
int fs_client_lock_query(fs_client *client, uint32_t ofd_id, fs_lock_kind kind, bool exclusive, int64_t start,
                         int64_t end, fs_lock *conflict);

// Returns the parts of a file that can be mapped from the image, which stay as they are until they are unmapped.
int fs_client_map_extents(fs_client *client, apfs_ino_t ino, uint64_t start, uint64_t end, apfs_extent *out,
                          size_t capacity, size_t *count);
int fs_client_unmap_extent(fs_client *client, const apfs_extent *extent);

// Leases the host copy of the file.
int fs_client_materialize(fs_client *client, apfs_ino_t ino, bool writable, char host_path_out[PATH_MAX],
                          uint64_t *size_out);
int fs_client_materialized_sync(fs_client *client, apfs_ino_t ino);
int fs_client_lease_release(fs_client *client, apfs_ino_t ino, bool writable);

// Returns a descriptor for host code that has the same offset as the open file. That of a directory, or of a file that
// is opened with O_EVTONLY, only has its events.
int fs_client_open_host(fs_client *client, uint32_t ofd_id, int *fd_out);

// `token_fd` stands for the open file in a message to another process.
int fs_client_scm_export(fs_client *client, uint32_t ofd_id, int *token_fd_out);
// Returns -EFTYPE for another descriptor.
int fs_scm_redeem(int token_fd, fs_client **client_out, uint32_t *ofd_id_out, apfs_ino_t *ino_out,
                  uint32_t *status_flags_out);
void fs_scm_abort(int token_fd);

int fs_client_vnode_watch(fs_client *client, apfs_ino_t ino, uint32_t fflags, uint64_t watch_id);
int fs_client_vnode_unwatch(fs_client *client, apfs_ino_t ino, uint64_t watch_id);
