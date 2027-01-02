#pragma once

#include "darwin_pty.h"
#include "shared/common.h"

#include <sys/stat.h>

enum { TERMINAL_NAME_SIZE = 32 };

// Finds the terminal behind a descriptor. The handle stays valid until terminal_leave.
bool terminal_enter(int fd, darwin_pty_handle *handle);
void terminal_leave(void);
bool terminal_is_non_terminal(int fd);
void terminal_mark_non_terminal(int fd);
void terminal_inherit(int source, int target);
// Forgets what was known about a descriptor that is about to be closed.
void terminal_forget(int fd);
void terminals_reset(void);

// Opens a terminal device of the container. Returns false when the path is not one.
bool terminal_open(const char *path, int flags, int *fd_out);
bool terminal_stat_path(const char *path, struct stat *info);
// Returns false when the path is not a slave device.
bool terminal_set_mode(const char *path, mode_t mode, int *error);
void terminal_stat(int fd, struct stat *info);
// Finds the path of the slave device behind a descriptor.
bool terminal_slave_path(int fd, char *buffer, size_t size);
// Finds the path of the device behind a descriptor.
bool terminal_path(int fd, char path[TERMINAL_NAME_SIZE]);
// Finds the path of the slave device that belongs to a master.
int terminal_slave_name(int fd, char name[TERMINAL_NAME_SIZE]);
// Returns false for what is not a slave device.
bool terminal_device_name(dev_t device, char name[TERMINAL_NAME_SIZE]);

ssize_t guest_read(int fd, void *buffer, size_t size);
ssize_t guest_write(int fd, const void *buffer, size_t size);
int guest_isatty(int fd);
int guest_ioctl(int fd, unsigned long request, ...);
int guest_tcgetattr(int fd, struct termios *termios);
int guest_tcsetattr(int fd, int action, const struct termios *termios);
pid_t guest_tcgetpgrp(int fd);
int guest_tcsetpgrp(int fd, pid_t group);
// Only the attributes and the size are pointers of the program.
int guest_openpty(int *master, int *slave, const struct termios *termios, const struct winsize *size);
int guest_login_tty(int fd);
int shim_ptsname_r(int fd, char *buffer, size_t size);
