#pragma once

#include "runner/filesystem/nodes.h"
#include "shared/host_call.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/time.h>

int darwin_open_at(int dirfd, const char *path, int flags, mode_t mode);
int darwin_node_statfs(const darwin_node *node, struct statfs *info);
int darwin_fd_statfs(int fd, struct statfs *info);
// The volumes without host files, of which it returns the number.
int darwin_images_statfs(struct statfs *out, size_t capacity);
bool darwin_image_mount_point(dev_t device, char path[MNAMELEN]);
bool darwin_attrlist_needs_identities(const void *list);
// The system calls, for which darwin_identities_set has to tell the UUIDs of users and groups.
int darwin_fgetattrlist(int fd, void *list, void *buffer, size_t size, unsigned int options);
int darwin_getattrlistat(int dirfd, const char *path, void *list, void *buffer, size_t size, unsigned long options);
int darwin_getattrlistbulk(int fd, void *list, void *buffer, size_t size, uint64_t options);
// Replaces the paths that getattrlist found by what host code can use.
void darwin_attributes_to_host(const void *list, uint32_t options, void *buffer, size_t size);
void darwin_quarantine_created(int fd);
// Opens the file of a stream and returns the descriptor.
int darwin_stream_open(const char *path, const char *mode);
FILE *darwin_fdopen(int fd, const char *mode);
int darwin_fileno(FILE *stream);
DIR *darwin_fdopendir(int fd);
#ifndef DARWIN_WORKER
// Lets the standard streams use descriptors that only this process knows.
void darwin_streams_init(void);
void darwin_streams_fork_prepare(void);
void darwin_streams_fork_done(bool child);
void darwin_directories_fork_prepare(void);
void darwin_directories_fork_done(bool child);
#endif
int darwin_closedir(DIR *dir);
// Returns 1 for an entry, 0 at the end of the directory or a negative error code.
int darwin_readdir(DIR *dir, struct dirent **out);
mode_t darwin_current_umask(void);
mode_t shim_umask(mode_t mask);

FILE *shim_freopen(const char *path, const char *mode, FILE *stream);
int shim_open(const char *path, int flags, ...);
int shim_close(int fd);
int shim_dup2(int fd, int target);
int shim_pipe(int fds[2]);
// Takes memory of the runtime.
int darwin_pipe(int fds[2]);
int shim_socketpair(int domain, int type, int protocol, int fds[2]);
int shim_fcntl(int fd, int command, ...);
int shim_fstat(int fd, struct stat *info);
int shim_fstatat(int dirfd, const char *path, struct stat *info, int flags);
int shim_stat(const char *path, struct stat *info);
int shim_lstat(const char *path, struct stat *info);
int shim_statfs(const char *path, struct statfs *info);
int shim_utimes(const char *path, const struct timeval times[2]);
// The times are of the runtime, or null for the current one.
int darwin_set_times(int fd, const struct timespec times[2]);
int darwin_set_times_at(int dirfd, const char *path, const struct timespec times[2], int flags);
int shim_getfsstat(struct statfs *buffer, int size, int mode);
int shim_clonefileat(int fromfd, const char *from, int tofd, const char *to, uint32_t flags);
int shim_access(const char *path, int mode);
int shim_faccessat(int dirfd, const char *path, int mode, int flags);
int shim_unlink(const char *path);
int shim_symlinkat(const char *target, int dirfd, const char *path);
int shim_rmdir(const char *path);
int shim_mkdirat(int dirfd, const char *path, mode_t mode);
int shim_fchmodat(int dirfd, const char *path, mode_t mode, int flags);
int shim_chdir(const char *path);
// The host has no directory for one of an image. Host code that uses a relative path fails there instead of using files
// of another directory.
void darwin_leave_host_directory(bool thread);
// Whether fchdir(2) may enter what the descriptor stands for. Returns false with errno.
bool darwin_directory_permitted(int fd);
// fchdir(2) without this check.
int darwin_directory_enter(int fd, bool thread);
// Gives the program that replaces the calling one the directory of the calling thread, which has none of its own
// afterwards.
void darwin_directory_hand_over(void);
int shim_fchdir(int fd);
char *shim_getcwd(char *buffer, size_t size);
DIR *shim_opendir(const char *path);
struct dirent *shim_readdir(DIR *dir);
int shim_setxattr(const char *path, const char *name, const void *value, size_t size, uint32_t position, int options);
int shim_removexattr(const char *path, const char *name, int options);
int shim_fsetxattr(int fd, const char *name, const void *value, size_t size, uint32_t position, int options);
int shim_fremovexattr(int fd, const char *name, int options);
int shim_mkpath_np(const char *path, mode_t mode);
int shim_renamex_np(const char *from, const char *to, unsigned flags);
ssize_t shim_fsgetpath(char *buffer, size_t size, fsid_t *fsid, uint64_t object);
int shim_kqueue(void);
int darwin_getcwd(char guest[DARWIN_PATH_MAX]);
// Whether the descriptor is one for /dev/fd, and what this directory contains, as getdirentries(2) returns it.
bool darwin_process_fd_directory(int fd);
char *darwin_descriptor_entries(int directory, size_t *length);
// Has the entry of the directory describe what is mounted there.
void darwin_directory_mount_entry(int fd, struct dirent *entry);
bool darwin_resource_directory(int fd);
int darwin_resource_opened(int fd, const char *path, int flags);
bool darwin_resource_path(int dirfd, char path[DARWIN_PATH_MAX]);
void darwin_resource_copy(int source, int target);
void darwin_resource_forget(int fd);
void darwin_resource_restore(int fd, int (^install)(void));
void darwin_resource_fork_child(void);
int darwin_resource_enumerate(int fd, off_t *base, int (^emit)(const struct dirent *entry, const char *host));
ssize_t darwin_image_get_filesec(const darwin_node *node, uint64_t ino, void *buffer, size_t size);
int darwin_image_set_filesec(const darwin_node *node, const void *security, size_t size);
int darwin_node_copy_filesec(const darwin_node *from, int from_fd, const darwin_node *to, int to_fd);
