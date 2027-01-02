#pragma once

#include "shared/common.h"
#include "shared/fs_protocol.h"
#include "shared/mounts.h"

#include <mach/mach.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/uio.h>

typedef struct darwin_spawn_files darwin_spawn_files;

// An open file that only this process knows.
typedef struct darwin_vfd_file {
    struct fs_client *client;
    apfs_ino_t ino;
    uint32_t ofd_id;
    dev_t device;
} darwin_vfd_file;

// Lets paths start from what only this process knows.
void darwin_vfd_attach(darwin_mounts *mounts);
void darwin_vfd_reset(void);
void darwin_vfd_post_fork_reset(void);
#ifndef DARWIN_WORKER
int darwin_vfd_fork_prepare(fs_transfer_ref *transfer);
void darwin_vfd_fork_child(void);
#endif

// Internal descriptor operations return negative error codes on failure.

// Whether only this process knows the descriptor.
bool darwin_vfd_is_virtual(int fd);
bool darwin_vfd_get_file(int fd, darwin_vfd_file *file);
int darwin_vfd_get_fd_flags(int fd);
int darwin_vfd_set_fd_flags(int fd, int flags);
int darwin_vfd_get_status_flags(int fd);

int darwin_vfd_install(const darwin_vfd_file *file, bool cloexec, bool clofork);
int darwin_vfd_install_at(int target, const darwin_vfd_file *file, bool cloexec, bool clofork);
// For a descriptor that the kernel just gave out.
void darwin_vfd_replaced(int fd);
// Returns a private descriptor of the host for what the file has now, or a negative error code.
int darwin_vfd_open_copy(int fd);
// Returns a private O_EVTONLY descriptor of the host stand-in for `fd`, or a negative error code.
int darwin_vfd_open_stand_in(int fd, dev_t *device_out, apfs_ino_t *ino_out);
void darwin_vfd_close_stand_in(int stand_in_fd, dev_t device, apfs_ino_t ino);
// Returns a descriptor of the host that stands for `fd` in a message, until darwin_vfd_sent.
int darwin_vfd_send(int fd);
void darwin_vfd_sent(int token, bool delivered);
// Returns the descriptor for one that a message contained, and -EFTYPE if that does not stand for another.
int darwin_vfd_receive(int token);

// Lets go of the open file, but not of the number, and returns whether the descriptor was virtual.
bool darwin_vfd_release(int fd, int *error_out);
// Makes `target`, for which the kernel has the same as for `fd` already, the same open file.
int darwin_vfd_share(int fd, int target, uint8_t flags);
void darwin_vfd_close_all(bool only_close_on_exec);

ssize_t darwin_vfd_read(int fd, void *buffer, size_t size);
ssize_t darwin_vfd_write(int fd, const void *buffer, size_t size);
ssize_t darwin_vfd_pread(int fd, void *buffer, size_t size, off_t offset);
ssize_t darwin_vfd_pwrite(int fd, const void *buffer, size_t size, off_t offset);
ssize_t darwin_vfd_readv(int fd, const struct iovec *vectors, int count);
ssize_t darwin_vfd_writev(int fd, const struct iovec *vectors, int count);
ssize_t darwin_vfd_preadv(int fd, const struct iovec *vectors, int count, off_t offset);
ssize_t darwin_vfd_pwritev(int fd, const struct iovec *vectors, int count, off_t offset);
off_t darwin_vfd_lseek(int fd, off_t offset, int whence);
int darwin_vfd_ftruncate(int fd, off_t length);
int darwin_vfd_fsync(int fd, bool full_sync);
// For the whole volume that the file is on.
int darwin_vfd_sync_volume(int fd, bool full_sync);
// How far the offset is from the end, which is negative behind it.
int darwin_vfd_remaining(int fd, int64_t *count_out);
int darwin_vfd_flock(int fd, int operation);
int darwin_vfd_fcntl(int fd, int command, intptr_t argument);
int darwin_vfd_control(int fd, unsigned long request, void *argument);
int darwin_vfd_fstat(int fd, struct stat *info);
ssize_t darwin_vfd_getdirentries(int fd, char *buffer, size_t size, off_t *base);

// Guest-facing operations report errors through errno.
int darwin_vfd_ioctl(int fd, unsigned long request, void *argument);
// For descriptors of any kind.
ssize_t darwin_fd_read(int fd, void *buffer, size_t size);
ssize_t darwin_fd_write(int fd, const void *buffer, size_t size);
ssize_t darwin_fd_pread(int fd, void *buffer, size_t size, off_t offset);
off_t darwin_fd_seek(int fd, off_t offset, int whence);
int darwin_fd_truncate(int fd, off_t size);
// Maps the content for reading.
void *darwin_fd_map(int fd, size_t size);
void darwin_fd_unmap(void *address, size_t size);

// Returns false when the kernel knows the working directory.
bool darwin_vfd_get_cwd(darwin_vfd_file *file);
bool darwin_vfd_resource_cwd(char path[DARWIN_PATH_MAX]);
int darwin_vfd_set_cwd(const darwin_vfd_file *file, bool thread, int fd);
void darwin_vfd_clear_cwd(bool thread);
// Makes the directory of the calling thread that of the process. Returns false if the thread has none of its own.
bool darwin_vfd_hand_over_cwd(void);
int darwin_vfd_getcwd(char *buffer, size_t size);
// The path as this process sees it. A directory keeps its name after it is removed.
int darwin_vfd_get_path(const darwin_vfd_file *file, char guest[DARWIN_PATH_MAX]);
// The path in the container of a file that still has one.
int darwin_vfd_inode_path(const darwin_mounts *mounts, struct fs_client *client, apfs_ino_t ino,
                          char guest[DARWIN_PATH_MAX]);
// Completes the node with the file of a virtual descriptor, or the working directory for AT_FDCWD. A file that has no
// path any more is at the root of its volume.
int darwin_vfd_locate(const darwin_mounts *mounts, int fd, bool need_path, darwin_node *node);
int darwin_vfd_locate_file(const darwin_mounts *mounts, const darwin_vfd_file *file, bool need_path, darwin_node *node);

// The virtual descriptors in ascending order, on the heap of the host. Returns -ENOMEM without memory.
int darwin_vfd_snapshot(int **fds_out);

short darwin_vfd_poll_events(int fd, short events);

void *darwin_vfd_mmap(void *address, size_t size, int protection, int flags, int fd, off_t offset);
void *darwin_vfd_map_host(void *address, size_t size, int protection, int flags, int fd, off_t offset);
// Forgets the mappings of files in the range, which something else took the place of.
void darwin_vfd_munmap(void *address, size_t size);
// The same after `unmap`, unless that fails.
bool darwin_vfd_unmap(uintptr_t address, size_t size, bool (^unmap)(void));

bool darwin_vfd_resolve(uintptr_t address, int access);
#ifdef DARWIN_WORKER
int darwin_vfd_mappings_forked(void);
bool darwin_vfd_shared_range(uintptr_t start, uintptr_t *end);
#endif
bool darwin_vfd_protect(uintptr_t address, size_t size, bool set_maximum, vm_prot_t protection, kern_return_t *result);
int darwin_vfd_map(void *address, size_t size, int protection, int flags, int fd, off_t offset, void **out);
int darwin_map_host(void *address, size_t size, int protection, int flags, int fd, off_t offset, void **out);
int darwin_reserve_file(void *address, size_t size, int protection, int flags, void **out);
#ifndef DARWIN_WORKER
int darwin_unmap_host(void *address, size_t size);
#endif
int darwin_vfd_msync(void *address, size_t size, int flags);
void darwin_vfd_reset_mmaps(void);

// Return an error code. The program that receives `transfer` gets the files with darwin_vfd_import. Without that the
// caller has to abort it.
int darwin_vfd_export_transfer(bool for_fork, fs_transfer_ref *transfer);
int darwin_vfd_export_spawn(const darwin_spawn_files *files, short flags, fs_transfer_ref *transfer);
int darwin_vfd_import(pid_t pid, fs_transfer_ref transfer);

typedef struct darwin_vfd_saved darwin_vfd_saved;
darwin_vfd_saved *darwin_vfd_save_for_replace(void);
void darwin_vfd_restore_after_replace(darwin_vfd_saved *saved);
