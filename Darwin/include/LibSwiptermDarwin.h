#ifndef LIBSWIPTERMDARWIN_H
#define LIBSWIPTERMDARWIN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

typedef struct swipterm_darwin_container swipterm_darwin_container;
typedef struct swipterm_darwin_invocation swipterm_darwin_invocation;

typedef struct {
    // Starts the host command and returns the context for subsequent callbacks. The command name is omitted from
    // argv. The callee owns the three descriptors, closes them when done and calls swipterm_darwin_invocation_finish
    // once the output has been delivered.
    void *(*command_start)(void *command_context, swipterm_darwin_invocation *invocation, size_t argc,
                           const char *const *argv, const char *const *envp, const char *working_directory,
                           int input_fd, int output_fd, int error_fd);
    // A terminating signal ended the process; a later swipterm_darwin_invocation_finish no longer sets its status.
    void (*command_abort)(void *invocation_context);
    // The terminal size changed or the process received SIGWINCH.
    void (*command_resize)(void *invocation_context, unsigned short columns, unsigned short rows);
    // Called once after the process ended and swipterm_darwin_invocation_release, possibly from within the latter.
    // No command callback runs with runtime locks held, and abort and resize never run from within finish or release.
    void (*command_release)(void *invocation_context);
} swipterm_darwin_callbacks;

typedef struct {
    const char *runner_path;
    const char *system_path;
    const char *data_path;
    const char *run_path;
    const char *hostname;
    swipterm_darwin_callbacks callbacks;
} swipterm_darwin_options;

typedef struct {
    const char *user;
    const char *path;
    const char *const *argv;
    const char *const *envp;
    const char *working_directory;
    int stdio[3];
    bool session;
} swipterm_darwin_spawn_options;

const char *swipterm_darwin_system_digest(void);
int swipterm_darwin_system_install(const char *archive_path, const char *parent_path, char **path_out,
                                  char **error_message);
bool swipterm_darwin_supported(const char *runner_path);
int swipterm_darwin_cleanup(const char *run_path, char **error_message);
int swipterm_darwin_create(const swipterm_darwin_options *options, swipterm_darwin_container **container_out,
                          char **error_message);
void swipterm_darwin_destroy(swipterm_darwin_container *container);
int swipterm_darwin_spawn(swipterm_darwin_container *container, const swipterm_darwin_spawn_options *options,
                         pid_t *pid_out, char **error_message);

// Makes `host_path` visible at `guest_path`. Its files belong to `owner` and `group`, ownership changes are ignored and
// set-ID bits have no effect, as on external storage. The mount point and its missing ancestors are made where the
// container keeps its own files (its root directory, the data layer and writable mounts) and go away on unmount;
// elsewhere, as inside the system or a read-only mount, the mount point must exist (ENOENT).
int swipterm_darwin_mount(swipterm_darwin_container *container, const char *host_path, const char *guest_path,
                          bool read_only, uid_t owner, gid_t group);
int swipterm_darwin_unmount(swipterm_darwin_container *container, const char *guest_path);

// Registers a host command at `path`, or at /usr/local/bin/`path` when it has no slash. The command behaves as an
// executable file there: when nothing is at that path, a script that reports the command as provided by the host is
// made there, which stays after the container ends, and exec or posix_spawn of the path calls `command_start` with
// `context`. It takes the place of a built-in command such as /bin/ps. Returns 0, EEXIST when a host command is
// already registered there, EROFS when the path is missing where the container cannot make files, or EINVAL for
// an invalid path.
int swipterm_darwin_register_command(swipterm_darwin_container *container, const char *path, void *context);
// Puts the terminal of the invocation's input into raw mode until the process ends and reports its size. Returns 0,
// -ENOTTY when the input is not a terminal, or -ESRCH once the process ended.
int swipterm_darwin_invocation_raw_tty(swipterm_darwin_invocation *invocation, unsigned short *columns_out,
                                       unsigned short *rows_out);
void swipterm_darwin_invocation_finish(swipterm_darwin_invocation *invocation, int status);
void swipterm_darwin_invocation_release(swipterm_darwin_invocation *invocation);

int swipterm_darwin_data_set_attributes(const char *data_path, const char *path, uid_t uid, gid_t gid, mode_t mode);
int swipterm_darwin_data_get_attributes(const char *data_path, const char *path, uid_t *uid, gid_t *gid,
                                        mode_t *mode);
// Creates the empty home directory `path`, owned by `uid` and `gid`.
int swipterm_darwin_data_create_home(const char *data_path, const char *path, uid_t uid, gid_t gid,
                                     char **error_message);
// Prepares the data layer and adds a local user under the volume lock. A NULL password disables password login
// and grants passwordless sudo to administrators.
int swipterm_darwin_data_create_user(const char *system_path, const char *data_path, const char *name,
                                     const char *real_name, uid_t uid,
                                     gid_t primary_gid, const char *home, const char *shell, const char *password,
                                     bool administrator, char **error_message);

#endif
