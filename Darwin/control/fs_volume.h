#pragma once

#include "control/fs_locks.h"
#include "shared/common.h"
#include "shared/fs_protocol.h"

#include <limits.h>
#include <sys/queue.h>
#include <sys/types.h>

// The only writer of an APFS image. Every change to the files of the image is one of the operations here, whether a
// program of the container, the app or a tool without a running container asks for it.
typedef struct darwin_fs_volume darwin_fs_volume;

// They are called without the lock, except for `wake`.
typedef struct {
    // There is something to do in the background.
    void (*wake)(void *context);
    // Called at most once, with an error code, when the volume can no longer store changes.
    void (*failed)(void *context, int error);
    void *context;
} darwin_fs_volume_events;

typedef struct {
    bool read_only;
    // Where the volume makes its directory for what host code has to see as host files. Without it there are no
    // materialized files and no host endpoints.
    const char *run_path;
    // The caches that clients read, whose layout is filled in already.
    fs_shm_header *shm;
    // `wake` can only be NULL without a server.
    darwin_fs_volume_events events;
} darwin_fs_volume_options;

typedef void (*darwin_fs_watch_fn)(void *context, apfs_ino_t ino, uint32_t events);

// Of an image that is not open.
int darwin_fs_volume_count_files(int fd, uint64_t *count);
// Takes over `fd` on success.
int darwin_fs_volume_open(int fd, const darwin_fs_volume_options *options, darwin_fs_volume **out);
// Stores what is left to store, unless the volume is suspended. Returns a negative error code when that fails.
int darwin_fs_volume_close(darwin_fs_volume *volume);

dev_t darwin_fs_volume_device(const darwin_fs_volume *volume);
void darwin_fs_volume_uuid(const darwin_fs_volume *volume, uint8_t uuid[16]);

// Waits while the volume is suspended. Fails once the volume is about to close.
bool darwin_fs_volume_lock(darwin_fs_volume *volume);
void darwin_fs_volume_lock_suspended(darwin_fs_volume *volume);
void darwin_fs_volume_unlock(darwin_fs_volume *volume);
// Why changes to files cannot be stored at the moment, as a negative error code, or 0.
int darwin_fs_volume_error(const darwin_fs_volume *volume);

// Stores all changes, after which another process can use the image. The volume is suspended even if this fails. With a
// `deadline` other than UINT64_MAX, as of CLOCK_UPTIME_RAW, this also makes sure that they are on the disk and gives up
// memory. Changes that host code made and that are not stored by then follow once the volume resumes.
int darwin_fs_volume_suspend(darwin_fs_volume *volume, uint64_t deadline);
// Fails with -ESTALE once another process has changed the image. The volume stays suspended then.
int darwin_fs_volume_resume(darwin_fs_volume *volume);
void darwin_fs_volume_memory_pressure(darwin_fs_volume *volume, bool critical);

uint64_t darwin_fs_volume_add_watch(darwin_fs_volume *volume, apfs_ino_t ino, uint32_t events,
                                    darwin_fs_watch_fn callback, void *context);
void darwin_fs_volume_remove_watch(darwin_fs_volume *volume, uint64_t watch_id);

// The volume fails their waits when it stops.
fs_locks *darwin_fs_volume_locks(const darwin_fs_volume *volume);
// Calls `locked` without the lock of the volume, but with an exclusive one on the file from `start` on, which programs
// respect.
int darwin_fs_lock_file(darwin_fs_volume *volume, apfs_ino_t ino, int64_t start, void (^locked)(void));

// MARK: - Operations

// They need the lock, and return a negative error code on failure. A `stat` can be NULL unless stated otherwise. Those
// that copy the content of a file between the image and the host let others use the volume meanwhile.

int darwin_fs_lookup(darwin_fs_volume *volume, apfs_ino_t dir, const char *name, size_t length, apfs_ino_t *ino,
                     uint8_t *type, apfs_stat *stat);
int darwin_fs_getattr(darwin_fs_volume *volume, apfs_ino_t ino, apfs_stat *stat);
// Updates `stat`, which is required.
int darwin_fs_setattr(darwin_fs_volume *volume, apfs_ino_t ino, uint32_t mask, apfs_stat *stat);
// The path has no leading slash.
// A directory that was removed while it is open keeps its name below the directory that it was in, as with F_GETPATH.
int darwin_fs_get_path(darwin_fs_volume *volume, apfs_ino_t ino, char *path, size_t size, bool *removed);
int darwin_fs_readdir(darwin_fs_volume *volume, apfs_ino_t dir, uint64_t *cookie, apfs_dirent *entries, size_t capacity,
                      size_t *count);
ssize_t darwin_fs_readlink(darwin_fs_volume *volume, apfs_ino_t ino, char *target, size_t size);

int darwin_fs_create(darwin_fs_volume *volume, apfs_ino_t dir, const char *name, size_t length, mode_t mode, uid_t uid,
                     gid_t gid, apfs_stat *stat);
int darwin_fs_mkdir(darwin_fs_volume *volume, apfs_ino_t dir, const char *name, size_t length, mode_t mode, uid_t uid,
                    gid_t gid, apfs_stat *stat);
// Gives sockets and pipes an endpoint on the host.
int darwin_fs_mknod(darwin_fs_volume *volume, apfs_ino_t dir, const char *name, size_t length, mode_t mode, uid_t uid,
                    gid_t gid, dev_t device, apfs_stat *stat);
int darwin_fs_symlink(darwin_fs_volume *volume, apfs_ino_t dir, const char *name, size_t length, const char *target,
                      size_t target_length, mode_t mode, uid_t uid, gid_t gid, apfs_stat *stat);
int darwin_fs_link(darwin_fs_volume *volume, apfs_ino_t ino, apfs_ino_t dir, const char *name, size_t length);
// Clones a directory with all that is below it. The options are for `ino`, below which the files keep their modes.
int darwin_fs_clone(darwin_fs_volume *volume, apfs_ino_t ino, apfs_ino_t dir, const char *name, size_t length,
                    const apfs_clone_options *options, apfs_stat *stat);
int darwin_fs_unlink(darwin_fs_volume *volume, apfs_ino_t dir, const char *name, size_t length);
int darwin_fs_rmdir(darwin_fs_volume *volume, apfs_ino_t dir, const char *name, size_t length);
int darwin_fs_rename(darwin_fs_volume *volume, apfs_ino_t from_dir, const char *from, size_t from_length,
                     apfs_ino_t to_dir, const char *to, size_t to_length, uint32_t flags);

ssize_t darwin_fs_read(darwin_fs_volume *volume, apfs_ino_t ino, void *buffer, size_t size, uint64_t offset);
ssize_t darwin_fs_write(darwin_fs_volume *volume, apfs_ino_t ino, const void *buffer, size_t size, uint64_t offset,
                        uint64_t *file_size);
int darwin_fs_truncate(darwin_fs_volume *volume, apfs_ino_t ino, uint64_t size);

// Whoever writes to a file in several parts, during which nobody else may change it.
typedef struct darwin_fs_writer {
    apfs_ino_t ino;
    LIST_ENTRY(darwin_fs_writer) link;
} darwin_fs_writer;

// Both can be called again.
void darwin_fs_writer_begin(darwin_fs_volume *volume, darwin_fs_writer *writer, apfs_ino_t ino);
void darwin_fs_writer_end(darwin_fs_volume *volume, darwin_fs_writer *writer);
// Whether another one than `writer`, which can be NULL, writes to the file.
bool darwin_fs_writer_waits(const darwin_fs_volume *volume, const darwin_fs_writer *writer, apfs_ino_t ino);
// Returns an error if the volume stops before nobody writes to the file.
int darwin_fs_wait_writable(darwin_fs_volume *volume, apfs_ino_t ino);

// Both ends have to be multiples of the block size.
int darwin_fs_punch_hole(darwin_fs_volume *volume, apfs_ino_t ino, uint64_t start, uint64_t end);
int darwin_fs_seek(darwin_fs_volume *volume, apfs_ino_t ino, uint64_t offset, bool hole, uint64_t *found);

ssize_t darwin_fs_getxattr(darwin_fs_volume *volume, apfs_ino_t ino, const char *name, void *value, size_t size,
                           uint64_t position);
int darwin_fs_setxattr(darwin_fs_volume *volume, apfs_ino_t ino, const char *name, const void *value, size_t size,
                       uint64_t position, uint32_t flags);
int darwin_fs_removexattr(darwin_fs_volume *volume, apfs_ino_t ino, const char *name);
ssize_t darwin_fs_listxattr(darwin_fs_volume *volume, apfs_ino_t ino, char *names, size_t size);

int darwin_fs_statfs(darwin_fs_volume *volume, apfs_statfs_info *info);
int darwin_fs_sync(darwin_fs_volume *volume, apfs_ino_t ino, bool full_sync);
int darwin_fs_endpoint_path(const darwin_fs_volume *volume, apfs_ino_t ino, char path[PATH_MAX]);

// MARK: - Materialized files

// Host code that needs a host file gets a copy of the file, of which the volume has at most one per inode, and which
// holders lease. While one of them can write to it, it is what the file contains. Its changes reach the image at the
// latest when the last of these is gone, and it stays until that succeeds.
typedef struct {
    apfs_ino_t ino;
    uint32_t readers;
    uint32_t writers;
    // Of the file that darwin_fs_open_host opens in place of the copy. A lease has either these or the ones above.
    uint32_t stand_ins;
} darwin_fs_lease;

int darwin_fs_materialize(darwin_fs_volume *volume, apfs_ino_t ino, bool writable, char path[PATH_MAX], uint64_t *size);
// Opens the file for host code, and leases what that needs. A directory, or a file that is opened with O_EVTONLY, gets
// a host file without the content, but with the same events. Returns the descriptor.
int darwin_fs_open_host(darwin_fs_volume *volume, apfs_ino_t ino, uint32_t flags, darwin_fs_lease *lease);
// Writes at the offset of a descriptor that darwin_fs_open_host opened for writing.
ssize_t darwin_fs_write_host(darwin_fs_volume *volume, apfs_ino_t ino, int descriptor, const void *buffer, size_t size,
                             uint64_t *file_size);
void darwin_fs_lease_retain(darwin_fs_volume *volume, const darwin_fs_lease *lease);
void darwin_fs_lease_release(darwin_fs_volume *volume, const darwin_fs_lease *lease);
int darwin_fs_materialized_sync(darwin_fs_volume *volume, apfs_ino_t ino);
// Whether the file has a copy already, and for `writable` one that is what the file contains.
bool darwin_fs_materialized(const darwin_fs_volume *volume, apfs_ino_t ino, bool writable);

// MARK: - For the server

// Keeps the file while it has no name.
int darwin_fs_hold(darwin_fs_volume *volume, apfs_ino_t ino);
void darwin_fs_unhold(darwin_fs_volume *volume, apfs_ino_t ino);
// Lets clients read the extents of `ino` from the image.
void darwin_fs_publish_extents(darwin_fs_volume *volume, apfs_ino_t ino);
// Pins the parts between `start` and `end` that programs can map from the image. Leaves out what is not aligned to
// pages in the image, or not committed, and returns how much data that is up to where it got.
int darwin_fs_map_extents(darwin_fs_volume *volume, apfs_ino_t ino, uint64_t start, uint64_t end, apfs_extent *extents,
                          size_t capacity, size_t *count, uint64_t *unmapped);
// Moves what darwin_fs_map_extents would leave out in the image, and commits.
int darwin_fs_align(darwin_fs_volume *volume, apfs_ino_t ino, uint64_t start, uint64_t end);
int darwin_fs_pin_extent(darwin_fs_volume *volume, uint64_t block, uint64_t count);
int darwin_fs_unpin_extent(darwin_fs_volume *volume, uint64_t block, uint64_t count);
// Someone who watches files. Its socket `fd` gets a byte when there are events after there were none.
typedef struct darwin_fs_watch darwin_fs_watch;

typedef struct {
    int fd;
    LIST_HEAD(, darwin_fs_watch) watches;
    TAILQ_HEAD(, darwin_fs_watch) with_events;
} darwin_fs_watcher;

void darwin_fs_watcher_init(darwin_fs_watcher *watcher, int fd);
void darwin_fs_watcher_clear(darwin_fs_watcher *watcher);
size_t darwin_fs_watcher_take(darwin_fs_watcher *watcher, fs_vnode_event *events, size_t capacity);
// The watcher chooses `id`. Adding a watch again changes its events.
int darwin_fs_watch_add(darwin_fs_volume *volume, darwin_fs_watcher *watcher, apfs_ino_t ino, uint32_t events,
                        uint64_t id);
void darwin_fs_watch_remove(darwin_fs_volume *volume, darwin_fs_watcher *watcher, apfs_ino_t ino, uint64_t id);
// Becomes readable when host code wrote to a copy, which darwin_fs_volume_take_host_events tells the watchers, or is
// -1.
int darwin_fs_volume_host_events(const darwin_fs_volume *volume);
void darwin_fs_volume_take_host_events(darwin_fs_volume *volume);
// Tells watchers that a lock of an open file is gone.
void darwin_fs_unlocked(darwin_fs_volume *volume, apfs_ino_t ino);
const char *darwin_fs_volume_directory(const darwin_fs_volume *volume);
bool darwin_fs_volume_suspended(const darwin_fs_volume *volume);
// Lets others that wait for the lock go first.
bool darwin_fs_volume_yield(darwin_fs_volume *volume);
void darwin_fs_volume_wait_resumed(darwin_fs_volume *volume);
// Makes operations fail, including those that wait for the end of a suspension, until the volume resumes.
void darwin_fs_volume_stop(darwin_fs_volume *volume);
bool darwin_fs_volume_stopped(const darwin_fs_volume *volume);
bool darwin_fs_volume_copies_due(const darwin_fs_volume *volume);
void darwin_fs_volume_store_copies(darwin_fs_volume *volume);
bool darwin_fs_volume_commit_due(darwin_fs_volume *volume);
void darwin_fs_volume_commit(darwin_fs_volume *volume);
// Whether there is nothing to do in the background until the `wake` of the volume, which happens then.
bool darwin_fs_volume_idle(darwin_fs_volume *volume);
// Deletes some of what is left of large files without a name. Returns whether to continue right away.
bool darwin_fs_volume_reap(darwin_fs_volume *volume);
