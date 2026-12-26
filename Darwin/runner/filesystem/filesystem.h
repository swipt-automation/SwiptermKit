#pragma once

#include "runner/filesystem/nodes.h"

#include <dirent.h>
#include <stdio.h>
#include <sys/mount.h>

int darwin_open_at(int dirfd, const char *path, int flags, mode_t mode);
int darwin_node_statfs(const darwin_node *node, struct statfs *info);
int darwin_fd_statfs(int fd, struct statfs *info);
ssize_t darwin_xattr_list(const char *path, int fd, char *names, size_t size, int options);
void darwin_quarantine_created(int fd);

FILE *shim_freopen(const char *path, const char *mode, FILE *stream);
int shim_open(const char *path, int flags, ...);
int shim_fstat(int fd, struct stat *info);
int shim_fstatat(int dirfd, const char *path, struct stat *info, int flags);
int shim_stat(const char *path, struct stat *info);
int shim_lstat(const char *path, struct stat *info);
int shim_access(const char *path, int mode);
int shim_faccessat(int dirfd, const char *path, int mode, int flags);
int shim_unlink(const char *path);
int shim_mkdirat(int dirfd, const char *path, mode_t mode);
int shim_fchmodat(int dirfd, const char *path, mode_t mode, int flags);
int shim_chdir(const char *path);
int shim_fchdir(int fd);
char *shim_getcwd(char *buffer, size_t size);
DIR *shim_opendir(const char *path);
struct dirent *shim_readdir(DIR *dir);
int shim_setxattr(const char *path, const char *name, const void *value, size_t size, uint32_t position, int options);
int shim_removexattr(const char *path, const char *name, int options);
int shim_fsetxattr(int fd, const char *name, const void *value, size_t size, uint32_t position, int options);
int shim_fremovexattr(int fd, const char *name, int options);
