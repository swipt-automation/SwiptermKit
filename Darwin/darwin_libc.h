#ifndef DARWIN_LIBC_H
#define DARWIN_LIBC_H

#include "darwin_internal.h"

#include <bsm/audit.h>
#include <grp.h>
#include <os/lock.h>
#include <pwd.h>

typedef struct {
    void (*function)(void *);
    void *argument;
    void *dso;
    bool cxa;
} darwin_atexit;

typedef struct {
    void (*prepare)(void);
    void (*parent)(void);
    void (*child)(void);
} darwin_atfork;

#define DARWIN_KEYS_MAX 512

typedef struct darwin_file_extra {
    FILE *next;
    bool owns_buffer;
    bool append;
    bool is_std;
    int orientation;
    void *line;
    size_t line_capacity;
    void *cookie;
    int (*cookie_read)(void *, char *, int);
    int (*cookie_write)(void *, const char *, int);
    fpos_t (*cookie_seek)(void *, fpos_t, int);
    int (*cookie_close)(void *);
} darwin_file_extra;

typedef struct {
    const struct mach_header *mh;
    int *argc;
    char ***argv;
    char ***environ;
    const char **progname;
} darwin_program_vars;

struct darwin_libc {
    char **environ;
    FILE *stdin_file;
    FILE *stdout_file;
    FILE *stderr_file;
    char *optarg;
    int optind;
    int opterr;
    int optopt;
    int optreset;
    char *suboptarg;
    const char *getopt_place;
    int getopt_nonopt_start;
    int getopt_nonopt_end;
    int argc;
    char **argv;
    const char *progname;
    char *executable_path;
    int exec_argc;
    char **exec_argv;
    char **exec_envp;
    uint64_t exec_serial;
    darwin_program_vars vars;
    FILE std_files[3];
    darwin_file_extra std_extra[3];
    darwin_atexit *atexits;
    size_t atexit_count;
    size_t atexit_capacity;
    darwin_atfork *atforks;
    size_t atfork_count;
    size_t atfork_capacity;
    _Atomic uint32_t key_lock;
    bool key_used[DARWIN_KEYS_MAX];
    void (*key_destructors[DARWIN_KEYS_MAX])(void *);
    FILE *open_files;
    char *strtok_last;
    unsigned int rand_state;
    char *environ_storage_owner;
    struct passwd passwd;
    char passwd_buffer[2048];
    struct group group;
    char group_buffer[2048];
    char *group_members[64];
    char locale[64];
    char error_buffer[256];
    // The list getmntinfo returned last.
    struct statfs *mount_info;
    size_t passwd_cursor;
    size_t group_cursor;
    char login[256];
    char crypt_result[512];
    char *tmpnam_buffer;
    unsigned long tmpnam_count;
    char *opendev_path;
    struct darwin_name_cache *user_names;
    struct darwin_name_cache *group_names;
    bool exiting;
    FILE *err_file;
    void (*err_exit)(int);
    void (^err_exit_block)(int);
    void (*quick_exits[32])(void);
    size_t quick_exit_count;
    int iopolicies[16];
    os_unfair_lock log_lock;
    // The identity that openlog(3) set, or empty for the program's name.
    char log_identity[256];
    int log_options;
    int log_mask;
    // The handlers of the C++ runtime that std::set_terminate, std::set_unexpected and std::set_new_handler set, null
    // for the default ones.
    void (*terminate_handler)(void);
    void (*unexpected_handler)(void);
    void (*new_handler)(void);
    // Whether the default terminate handler runs for an exception that broke a dynamic exception specification.
    bool unexpected_exception;
};

static inline darwin_libc *darwin_libc_current(void) {
    return darwin_domain_current()->libc;
}

void *darwin_malloc(size_t size);
void darwin_free(void *pointer);
char *darwin_strdup(const char *string);
const char *darwin_getenv(const char *name);
const void *darwin_libc_program_vars(darwin_domain *domain);
int darwin_stdio_fclose_all(void);
FILE *darwin_stdio_shared_file(int index);

void *shim_realloc(void *pointer, size_t size);
int shim_fflush(FILE *file);
int shim_fprintf(FILE *file, const char *format, ...);
int shim_vfprintf(FILE *file, const char *format, va_list arguments);
size_t shim_fwrite(const void *buffer, size_t size, size_t count, FILE *file);
int shim_fputs(const char *string, FILE *file);
int shim_fputc(int character, FILE *file);
FILE *shim_fdopen(int fd, const char *mode);
int shim_pipe(int fds[2]);
int shim_close(int fd);
pid_t shim_waitpid(pid_t pid, int *status, int options);
int shim_nanosleep(const struct timespec *duration, struct timespec *remaining);
int shim_posix_spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *actions,
                     const posix_spawnattr_t *attributes, char *const argv[], char *const envp[]);
int shim_posix_spawn_file_actions_init(posix_spawn_file_actions_t *actions);
int shim_posix_spawn_file_actions_destroy(posix_spawn_file_actions_t *actions);
int shim_posix_spawn_file_actions_adddup2(posix_spawn_file_actions_t *actions, int fd, int other);
int shim_posix_spawn_file_actions_addclose(posix_spawn_file_actions_t *actions, int fd);
int shim_posix_spawn_file_actions_addopen(posix_spawn_file_actions_t *actions, int fd, const char *path, int flags,
                                         mode_t mode);
int32_t shim___isPlatformVersionAtLeast(uint32_t platform, uint32_t major, uint32_t minor, uint32_t subminor);
char *shim_getenv(const char *name);
uid_t shim_getuid(void);
gid_t shim_getgid(void);
struct passwd *shim_getpwuid(uid_t uid);
int shim_sysctlbyname(const char *name, void *old, size_t *old_size, void *new_value, size_t new_size);
int shim_getaudit_addr(auditinfo_addr_t *info, int length);
[[noreturn]] void shim_exit(int status);
[[noreturn]] void shim__exit(int status);
[[noreturn]] void shim_abort(void);

// The C++ runtime (libc++abi) is the host's, whose handlers pass guest threads to the handlers of their process
// (darwin_cxxabi.cc). Installs them once.
void darwin_cxxabi_init(void);
// The default terminate and unexpected handlers of guest processes, which macOS's libc++abi and libobjc provide.
[[noreturn]] void darwin_cxxabi_default_terminate(void);
[[noreturn]] void darwin_cxxabi_default_unexpected(void);
// Passes the current exception to the handler of uncaught exceptions that libobjc had when darwin_cxxabi_init ran,
// when it is an Objective-C object, as libobjc's terminate handler does; otherwise rethrows it (darwin_objc.m).
void darwin_objc_report_uncaught(void);
void darwin_objc_exceptions_init(void);

#endif
