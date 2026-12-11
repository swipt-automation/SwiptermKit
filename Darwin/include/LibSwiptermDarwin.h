#ifndef LIBSWIPTERMDARWIN_H
#define LIBSWIPTERMDARWIN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

typedef struct swipterm_darwin_container swipterm_darwin_container;
typedef struct swipterm_darwin_terminal swipterm_darwin_terminal;
typedef struct swipterm_darwin_invocation swipterm_darwin_invocation;

typedef struct {
    void *context;
    // Receives the `context` passed to swipterm_darwin_spawn once the process exits, with its wait status.
    void (*process_exit)(void *context, void *process_context, int status);
    // Starts the host command registered with `command_context` as a guest process; returns a context for the other
    // command callbacks. `argv` holds the arguments after the command name. The callee owns the three descriptors and closes them when done; the process ends with
    // swipterm_darwin_invocation_finish once their output has been delivered.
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

typedef enum {
    // JIT when this process can make executable memory, the interpreter otherwise.
    SWIPTERM_DARWIN_EXECUTION_AUTOMATIC = 0,
    // Guest code runs natively from executable memory.
    SWIPTERM_DARWIN_EXECUTION_JIT = 1,
    // Guest code runs in an interpreter and needs no executable memory.
    SWIPTERM_DARWIN_EXECUTION_INTERPRETER = 2,
} swipterm_darwin_execution_mode;

typedef struct {
    // The embedded system that swipterm_darwin_system_install installed, which the container shows read-only.
    const char *system_path;
    // The container's own writable data layer, which holds the directories behind the system's firmlinks (/private,
    // /Users, /usr/local, ...) and the container's root directory. It is brought up to the template of the embedded
    // system as the container starts.
    const char *data_path;
    const char *hostname;
    swipterm_darwin_callbacks callbacks;
    // How guest code runs. The first container of the process decides it for every later one; a later container that
    // asks for the other mode fails with EINVAL.
    swipterm_darwin_execution_mode execution_mode;
    // Refuses TCP connections of guests to lockdownd and remotepairingd on hosts of the network, so that guests cannot
    // pair with or control devices.
    bool blocks_device_pairing;
} swipterm_darwin_options;

typedef enum {
    SWIPTERM_DARWIN_STDIO_NULL = 0,
    SWIPTERM_DARWIN_STDIO_TERMINAL = 1,
    // The container takes a duplicate of `fd`.
    SWIPTERM_DARWIN_STDIO_FD = 2,
} swipterm_darwin_stdio_kind;

typedef struct {
    swipterm_darwin_stdio_kind kind;
    swipterm_darwin_terminal *terminal;
    int fd;
} swipterm_darwin_stdio;

typedef struct {
    // A user of the container's directory that the process runs as, with the groups the directory lists it in.
    const char *user;
    const char *path;
    const char *const *argv;
    const char *const *envp;
    const char *working_directory;
    swipterm_darwin_stdio stdio[3];
    // Starts a new session whose controlling terminal is the first terminal in `stdio`, as a login shell expects.
    bool session;
    void *context;
} swipterm_darwin_spawn_options;

typedef struct {
    uint32_t processes;
    uint32_t threads;
    uint32_t domains;
    uint32_t zombies;
    size_t code_bytes;
} swipterm_darwin_stats;

// The digest of the embedded system, which every container shares: a lowercase hexadecimal SHA-256.
const char *swipterm_darwin_system_digest(void);
// Installs the embedded system as `parent_path`/<digest> unless it is already there, then removes everything else in
// `parent_path`, such as the systems of earlier versions. Returns 0 with the system directory in `*path_out`, which the
// caller frees, or an errno value and a message.
int swipterm_darwin_system_install(const char *parent_path, char **path_out, char **error_message);

// Asks swipterm_jit_prepare to also prepare the executable memory guest code needs on systems where only the debugger
// can make it (iOS 26 and later). Call it before swipterm_jit_prepare; later calls do nothing. Returns 0 or the
// negative error of swipterm_jit_request_region (-EBUSY once JIT memory is prepared).
int swipterm_darwin_request_jit_memory(void);
// Runs darwin/arm64 Mach-O programs of the system and data layers of `options` in this process.
int swipterm_darwin_create(const swipterm_darwin_options *options, swipterm_darwin_container **container_out,
                           char **error_message);
// Whether guest code of the container runs natively from executable memory rather than in the interpreter.
bool swipterm_darwin_is_using_jit(swipterm_darwin_container *container);
// Terminates every process of the container and releases it.
void swipterm_darwin_destroy(swipterm_darwin_container *container);

int swipterm_darwin_spawn(swipterm_darwin_container *container, const swipterm_darwin_spawn_options *options,
                          pid_t *pid_out, char **error_message);
// Waits for a process spawned without a `context`.
int swipterm_darwin_wait(swipterm_darwin_container *container, pid_t pid, int *status);
int swipterm_darwin_signal(swipterm_darwin_container *container, pid_t pid, int signal);

swipterm_darwin_terminal *swipterm_darwin_terminal_create(swipterm_darwin_container *container,
                                                          unsigned short columns, unsigned short rows,
                                                          int *error_out);
// Readable when swipterm_darwin_terminal_read may return output.
int swipterm_darwin_terminal_notify_fd(swipterm_darwin_terminal *terminal);
// Returns the output length, 0 once the terminal ended, or -EAGAIN.
ssize_t swipterm_darwin_terminal_read(swipterm_darwin_terminal *terminal, void *buffer, size_t length);
int swipterm_darwin_terminal_write(swipterm_darwin_terminal *terminal, const void *data, size_t length);
void swipterm_darwin_terminal_resize(swipterm_darwin_terminal *terminal, unsigned short columns,
                                     unsigned short rows);
// Hangs up the terminal: its session receives SIGHUP and further reads end.
void swipterm_darwin_terminal_close(swipterm_darwin_terminal *terminal);
void swipterm_darwin_terminal_release(swipterm_darwin_terminal *terminal);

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
// already registered there, EROFS when the path is missing where the container cannot make files, or EINVAL for an
// invalid path.
int swipterm_darwin_register_command(swipterm_darwin_container *container, const char *path, void *context);
// Puts the terminal of the invocation's input into raw mode until the process ends and reports its size. Returns 0,
// -ENOTTY when the input is not a terminal, or -ESRCH once the process ended.
int swipterm_darwin_invocation_raw_tty(swipterm_darwin_invocation *invocation, unsigned short *columns_out,
                                       unsigned short *rows_out);
void swipterm_darwin_invocation_finish(swipterm_darwin_invocation *invocation, int status);
void swipterm_darwin_invocation_release(swipterm_darwin_invocation *invocation);

void swipterm_darwin_get_stats(swipterm_darwin_container *container, swipterm_darwin_stats *stats);

// The data layer at `data_path` outside a running container, which needs no executable memory. Paths are relative to
// the data layer, whose directories are the targets of the firmlinks (/private/etc is "private/etc"), and a final
// symbolic link is not followed. Files that record no owner belong to user 501 and group 20 (staff). Functions without
// a message return 0 or an errno value; the others also set a message on failure, which the caller frees.

// Brings the data layer up to the template of the embedded system installed at `system_path`, creating `data_path`
// if needed: installs what is missing, replaces files that still hold an earlier template version, and keeps files
// that were changed or removed. Creating a container runtime does the same.
int swipterm_darwin_data_prepare(const char *system_path, const char *data_path, char **error_message);
int swipterm_darwin_data_set_attributes(const char *data_path, const char *path, uid_t uid, gid_t gid, mode_t mode);
int swipterm_darwin_data_get_attributes(const char *data_path, const char *path, uid_t *uid, gid_t *gid,
                                        mode_t *mode);
// Creates the empty home directory `path`, owned by `uid` and `gid`.
int swipterm_darwin_data_create_home(const char *data_path, const char *path, uid_t uid, gid_t gid,
                                     char **error_message);
// Adds the user `name` to the directory of a prepared data layer. The user logs in with `password`; without one (NULL)
// it cannot authenticate, and as an administrator then runs sudo without a password. An administrator is a member of
// the admin group, which sudo lets run any command.
int swipterm_darwin_data_create_user(const char *data_path, const char *name, const char *real_name, uid_t uid,
                                     gid_t primary_gid, const char *home, const char *shell, const char *password,
                                     bool administrator, char **error_message);

#endif
