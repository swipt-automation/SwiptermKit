#ifndef LIBSWIPTERMDARWIN_H
#define LIBSWIPTERMDARWIN_H

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/types.h>

typedef struct swipterm_darwin_container swipterm_darwin_container;
typedef struct swipterm_darwin_invocation swipterm_darwin_invocation;

typedef struct {
    bool udp;
    bool v6only;
    char address[46];
    uint16_t port;
    // The port of the loopback interface, or of `address` when that is specific, that reaches the listener.
    uint16_t device_port;
    // 0 when launchd listens until a program takes over.
    pid_t process;
    // NULL when the process ended in the meantime.
    const char *name;
    // Whether the process belongs to a session instead of a service of launchd.
    bool session;
} swipterm_darwin_listener;

typedef struct {
    bool udp;
    uint16_t guest_port;
    uint16_t host_port;
} swipterm_darwin_binding;

// The file whose code gets signed.
typedef struct {
    // A host file, or -1 for one that only the functions reach.
    int fd;
    // Returns 0 or an errno value. The device, the inode, the size and the times identify the content.
    int (*stat)(void *context, struct stat *status);
    // Returns the number of bytes, or a negative errno value.
    ssize_t (*read)(void *context, off_t offset, void *buffer, size_t size);
    void *context;
    uint8_t volume_uuid[16];
} darwin_code_source;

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
    // Reports all sockets of the container that receive connections or datagrams, on one thread at a time. `listeners`
    // is only valid until it returns.
    void (*listeners_changed)(void *context, const swipterm_darwin_listener *listeners, size_t count);
    // Called once when a device of swipterm_darwin_usb_attach is detached, for whatever reason.
    void (*usb_released)(void *device_context);
    // Called at most once, from any thread, when the data volume can no longer store changes. It keeps what it stored
    // before. The container has to be destroyed, though not from within the callback.
    void (*data_failed)(void *context, int error, const char *message);
    // Returns a descriptor for a copy of the Mach-O slice at offset 0 whose signature the kernel accepts and 32 bytes
    // that identify the content of the slice, or an errno value and a description that the caller frees. The copy of an
    // executable is a bundle. Called on any thread. Programs run nothing but such copies.
    int (*sign)(void *context, const darwin_code_source *source, off_t slice_offset, size_t slice_size, int *fd_out,
                uint8_t digest_out[32], char **error_message);
    void *context;
} swipterm_darwin_callbacks;

typedef struct {
    const char *runner_path;
    const char *system_path;
    const char *data_path;
    const char *run_path;
    // Keeps what is the same for all containers. The system may remove it while none runs.
    const char *cache_path;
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

bool swipterm_darwin_supported(const char *runner_path);
int swipterm_darwin_cleanup(const char *run_path, char **error_message);
// Requires swipterm_darwin_data_prepare.
int swipterm_darwin_create(const swipterm_darwin_options *options, swipterm_darwin_container **container_out,
                           char **error_message);
// Stores all changes, and calls data_failed before it returns when that fails. Leaves the data volume alone when the
// container is suspended.
void swipterm_darwin_destroy(swipterm_darwin_container *container);
// Stores the changes and releases the locks of the container, which iOS terminates suspended apps for. Uses of the data
// volume wait until swipterm_darwin_resume. The container is suspended even if this fails.
// Changes that functions of the host made to files for programs, unless fsync(2) stored them already, are only stored
// for about a second. The rest follows after swipterm_darwin_resume, and is lost when that fails or the app ends
// before.
int swipterm_darwin_suspend(swipterm_darwin_container *container, char **error_message);
// Fails with EWOULDBLOCK while another process uses the data volume and with ESTALE once one has changed it. The
// container stays suspended then, and all uses of the data volume fail, including those that wait.
int swipterm_darwin_resume(swipterm_darwin_container *container, char **error_message);
void swipterm_darwin_memory_pressure(swipterm_darwin_container *container, bool critical);
int swipterm_darwin_spawn(swipterm_darwin_container *container, const swipterm_darwin_spawn_options *options,
                          pid_t *pid_out, char **error_message);
// Must precede waitpid(2) for a process that swipterm_darwin_spawn started, for swipterm_darwin_collect_usage to report
// all that it used.
void swipterm_darwin_process_ended(swipterm_darwin_container *container, pid_t process);

// `name` is valid during the call.
typedef void (*swipterm_darwin_usage_handler)(void *context, const char *name, uint64_t cpu_nanoseconds,
                                              uint64_t energy_nanojoules);
// Reports what the processes of the container used since the last report, including those that ended. A name may come
// up several times. Reports nothing yet when all of them together used less than `minimum_cpu_nanoseconds`.
void swipterm_darwin_collect_usage(swipterm_darwin_container *container, uint64_t minimum_cpu_nanoseconds,
                                   void *context, swipterm_darwin_usage_handler handler);

// Starts what the property lists of launchd in the container ask for: the daemons, and the agents of `user` if the
// container has that user. Until then a daemon only starts once a process looks up a service that it provides.
void swipterm_darwin_start_services(swipterm_darwin_container *container, const char *user);

// The complete set of ports that the host is forwarding to the container.
void swipterm_darwin_set_bindings(swipterm_darwin_container *container, const swipterm_darwin_binding *bindings,
                                  size_t count);
int swipterm_darwin_handoff_tcp(swipterm_darwin_container *container, uint16_t device_port, int fd);
uint32_t swipterm_darwin_udp_route_add(swipterm_darwin_container *container, uint16_t device_port, uint16_t guest_port,
                                       const char *relay_addr, uint16_t relay_port, const char *peer_addr,
                                       uint16_t peer_port, const char *local_addr, bool avoid_collision);
void swipterm_darwin_udp_route_remove(swipterm_darwin_container *container, uint32_t handle, bool release);

// Makes `host_path` visible at `guest_path`. Its files belong to `owner` and `group`, ownership changes are ignored and
// set-ID bits have no effect, as on external storage. The mount point and its missing ancestors are made where the
// container keeps its own files (its root directory, the data layer and writable mounts) and go away on unmount;
// elsewhere, as inside the system or a read-only mount, the mount point must exist (ENOENT).
int swipterm_darwin_mount(swipterm_darwin_container *container, const char *host_path, const char *guest_path,
                          bool read_only, uid_t owner, gid_t group, char **error_message);
int swipterm_darwin_unmount(swipterm_darwin_container *container, const char *guest_path);

typedef bool (*swipterm_darwin_dirent_handler)(void *context, const char *name, uint8_t type);

// Finds the host file that `path` names in the container, which need not exist as long as its directory does. A final
// symbolic link is followed on `follow`. Returns EROFS on `writable` when the container cannot write there, and ENOTSUP
// when the host has no such file because the path is on an APFS data volume.
int swipterm_darwin_host_path(swipterm_darwin_container *container, const char *path, bool follow, bool writable,
                              char host_out[PATH_MAX]);
int swipterm_darwin_stat(swipterm_darwin_container *container, const char *path, bool follow, struct stat *stat_out);
int swipterm_darwin_read_file(swipterm_darwin_container *container, const char *path, void **content_out,
                              size_t *size_out);
int swipterm_darwin_read_range(swipterm_darwin_container *container, const char *path, uint64_t offset, void *buffer,
                               size_t size, size_t *read_out);
// Replaces the content of the file at `path`, which belongs to the owner of its directory afterwards, following
// symbolic links.
int swipterm_darwin_write_file(swipterm_darwin_container *container, const char *path, const void *content, size_t size,
                               mode_t mode);
// Makes the directory `path`, which belongs to the owner of the directory that contains it. With `ancestors` its
// missing ancestors are made as well, and an existing directory is not an error.
int swipterm_darwin_make_directory(swipterm_darwin_container *container, const char *path, mode_t mode, bool ancestors);
int swipterm_darwin_rename(swipterm_darwin_container *container, const char *from_path, const char *to_path,
                           unsigned int flags);
int swipterm_darwin_unlink(swipterm_darwin_container *container, const char *path, bool recursive);
int swipterm_darwin_list_directory(swipterm_darwin_container *container, const char *path, void *context,
                                   swipterm_darwin_dirent_handler handler);
int swipterm_darwin_resolve_path(swipterm_darwin_container *container, const char *path, bool follow,
                                 char guest_out[PATH_MAX]);
int swipterm_darwin_copy_to_host(swipterm_darwin_container *container, const char *guest_path, const char *host_path);
int swipterm_darwin_copy_from_host(swipterm_darwin_container *container, const char *host_path, const char *guest_path,
                                   mode_t mode);
// Looks up the local user `name`. Returns ENOENT when there is none.
int swipterm_darwin_find_user(swipterm_darwin_container *container, const char *name, char home_out[PATH_MAX],
                              char shell_out[PATH_MAX]);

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

// Attaches the device that a USB/IP server exports over the connected socket `fd`, which belongs to the container from
// then on. `device` and `speed` are the values that the server gave for it. The configurations of the device are read
// first. Returns 0 or an error number, in which case `context` is not released.
int swipterm_darwin_usb_attach(swipterm_darwin_container *container, int fd, uint32_t device, uint32_t speed,
                               void *context, uint32_t *attachment_out);
// Returns ENOENT when the device is gone already.
int swipterm_darwin_usb_detach(swipterm_darwin_container *container, uint32_t attachment);

int swipterm_darwin_device_listen(swipterm_darwin_container *container);
int swipterm_darwin_usbmux_connect(swipterm_darwin_container *container);

// Returns false to stop the operation, which then fails with ECANCELED. The operation holds no lock during the call,
// which may last as long as the app is suspended, and calls it several times a second so that a suspension doesn't have
// to wait.
typedef bool (*swipterm_darwin_progress_handler)(void *context, double fraction);

typedef struct {
    const char *path;
    const void *content;
    size_t size;
} swipterm_darwin_export_file;

typedef enum {
    // A directory of the host with a file for each file of the volume.
    SWIPTERM_DARWIN_DATA_FAKEFS,
    // A disk image that takes up the space its files need.
    SWIPTERM_DARWIN_DATA_APFS,
} swipterm_darwin_data_format;

// Creates an empty data volume.
int swipterm_darwin_data_create(const char *data_path, swipterm_darwin_data_format format, char **error_message);
int swipterm_darwin_data_size(const char *data_path, int64_t *size_out, char **error_message);
// Writes a data volume that no container uses to a gzip-compressed tar archive, after `files`.
int swipterm_darwin_data_export(const char *data_path, const char *archive_path,
                                const swipterm_darwin_export_file *files, size_t count,
                                swipterm_darwin_progress_handler progress, void *context, char **error_message);
// Creates a data volume from an archive without the files at `excluded`, a list of paths of swipterm_darwin_export_file
// that ends with NULL. Nothing remains at `data_path` when it fails.
int swipterm_darwin_data_import(const char *archive_path, const char *data_path, swipterm_darwin_data_format format,
                                const char *const *excluded, swipterm_darwin_progress_handler progress, void *context,
                                char **error_message);
// Converts a fakefs data volume directory into a new APFS disk image at `destination_path`. Nothing remains at
// `destination_path` when it fails.
int swipterm_darwin_data_convert_to_apfs(const char *source_path, const char *destination_path,
                                         swipterm_darwin_progress_handler progress, void *context,
                                         char **error_message);
// Installs what the data volume needs from the system at `system_path`, unless it has it already. What the container
// changed remains. After a failure, another call continues.
int swipterm_darwin_data_prepare(const char *system_path, const char *data_path,
                                 swipterm_darwin_progress_handler progress, void *context, char **error_message);
// Creates the empty home directory `path`, owned by `uid` and `gid`.
int swipterm_darwin_data_create_home(const char *data_path, const char *path, uid_t uid, gid_t gid,
                                     char **error_message);
// Adds a local user to a volume after swipterm_darwin_data_prepare, unless it already exists. A NULL password disables
// password login and grants passwordless sudo to administrators.
int swipterm_darwin_data_create_user(const char *data_path, const char *name, const char *real_name, uid_t uid,
                                     gid_t primary_gid, const char *home, const char *shell, const char *password,
                                     bool administrator, char **error_message);

#endif
