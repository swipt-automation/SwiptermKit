#ifndef DARWIN_INTERNAL_H
#define DARWIN_INTERNAL_H

#include "include/LibSwiptermDarwin.h"

#include <limits.h>
#include <mach-o/loader.h>
#include <mach/mach_types.h>
#include <os/lock.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <spawn.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>

enum {
    DARWIN_PAGE_SIZE = 16384,
    DARWIN_PATH_MAX = 1024,
    DARWIN_SLOT_COUNT = 2048,
    DARWIN_RESERVED_FDS = 256,
};

#define DARWIN_PAGE_ROUND(x) (((x) + DARWIN_PAGE_SIZE - 1) & ~(uintptr_t)(DARWIN_PAGE_SIZE - 1))

typedef struct swipterm_darwin_container darwin_container;
typedef struct darwin_image darwin_image;
typedef struct darwin_node darwin_node;

typedef struct {
    const char *name;
    const void *address;
} darwin_shim;

#define DARWIN_SHIM_AS(symbol, function) \
    __attribute__((used, visibility("hidden"), section("__DATA_CONST,__darwin_shims"))) const darwin_shim \
        darwin_shim_##symbol = {#symbol, (const void *)function};
#define DARWIN_SHIM(symbol) DARWIN_SHIM_AS(symbol, shim_##symbol)

typedef struct {
    const char *library;
    const char *name;
    const void *address;
    const void *(*resolve)(void);
} darwin_override;

#define DARWIN_CORE_FOUNDATION "/System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation"
#define DARWIN_LIBOBJC "/usr/lib/libobjc.A.dylib"
#define DARWIN_OVERRIDE_ID(index) __CONCAT(darwin_override_, index)
#define DARWIN_OVERRIDE(library, name, ...) \
    __attribute__((used, section("__DATA_CONST,__darwin_ovrd"))) static const darwin_override \
        DARWIN_OVERRIDE_ID(__COUNTER__) = {library, name, __VA_ARGS__};

enum : uint32_t {
    DARWIN_NGROUPS = 16,
    // Files that the data layer records no owner for belong to the first user and the staff group, as on a Mac.
    DARWIN_DATA_OWNER = 501,
    DARWIN_DATA_GROUP = 20,
};

typedef struct darwin_cred {
    // Effective, real and saved user IDs.
    uid_t uid;
    uid_t ruid;
    uid_t svuid;
    gid_t rgid;
    gid_t svgid;
    // groups[0] is the effective group ID.
    uint32_t ngroups;
    gid_t groups[DARWIN_NGROUPS];
    // Audit user ID and login name: the user that logged in.
    uid_t auid;
    char login[256];
    // The IDs changed since the last exec, as issetugid(2) reports.
    bool sugid;
} darwin_cred;

typedef struct {
    uid_t uid;
    gid_t gid;
    // Including the file type.
    mode_t mode;
} darwin_attr;

typedef struct {
    char product_name[64];
    // The reported release, which is at least the oldest release with the prebuilt packages Homebrew installs.
    char product_version[32];
    char build_version[32];
    char ios_support_version[32];
    // product_version packed as major << 16 | minor << 8 | patch.
    uint32_t version;
    // The release whose interfaces the host libraries provide, which availability checks compare against.
    uint32_t abi_version;
    char kernel_release[32];
    char kernel_version[256];
    char machine[32];
    char model[32];
    char target_type[16];
    char target[32];
    char cpu_brand[64];
    uint32_t cryptex_chip;
    uint32_t cryptex_type;
    uint32_t cryptex_product_class;
} darwin_identity;

typedef struct {
    _Atomic pid_t pid;
    int max_files;
    _Atomic uint64_t unique_id;
    _Atomic uintptr_t dyld_info;
    _Atomic uint32_t sequence;
    _Atomic pid_t responsible;
    _Atomic uint32_t quarantine;
    _Atomic uint32_t credentials[sizeof(darwin_cred) / sizeof(uint32_t)];
} darwin_slot;

typedef struct {
    uint32_t magic;
    uint32_t version;
    char hostname[256];
    struct timespec boot_time;
    _Atomic uint64_t mount_generation;
    _Atomic uint64_t command_generation;
    int jetsam_band;
    char socket_dir[80];
    char broker_name[80];
    char system_path[PATH_MAX];
    char data_path[PATH_MAX];
    char runner_path[PATH_MAX];
    int max_files;
    darwin_slot slots[DARWIN_SLOT_COUNT];
} darwin_registry;

typedef struct {
    char *path;
    char **argv;
    char **envp;
    char *sandbox;
    bool session;
    bool proxy;
    bool prepared;
} darwin_program;

#include "darwin_vfs.h"

struct swipterm_darwin_container {
    const char *run_path;
    const char *system_path;
    const char *data_path;
    const char *runner_path;
    darwin_registry *registry;
    darwin_vfs vfs;
    struct darwin_directory *directory;
    pthread_mutex_t directory_lock;
    struct darwin_services *services;
    swipterm_darwin_callbacks callbacks;
    int data_lock;
    int run_lock;
};

int darwin_registry_map(darwin_container *container, bool create);
darwin_slot *darwin_member(darwin_registry *registry, pid_t pid);
bool darwin_member_next(const darwin_registry *registry, const darwin_slot **slot, pid_t *pid);
void darwin_slot_load(const darwin_slot *slot, darwin_cred *cred);
bool darwin_slot_read(const darwin_slot *slot, pid_t pid, darwin_cred *cred);
void darwin_slot_write(darwin_slot *slot, const darwin_cred *cred);
darwin_slot *darwin_slot_claim(darwin_container *container, const darwin_cred *cred);
int darwin_slot_publish(darwin_slot *slot, pid_t pid);
void darwin_slot_release(darwin_slot *slot);
int darwin_slot_index(darwin_container *container, const darwin_slot *slot);
int darwin_program_read(darwin_container *container, const darwin_slot *slot, darwin_program *program);
int darwin_program_write(darwin_container *container, const darwin_slot *slot, const darwin_program *program);
void darwin_program_free(darwin_program *program);
int darwin_program_link(darwin_container *container, const darwin_slot *from, const darwin_slot *to);
int darwin_write_all(int fd, const void *bytes, size_t length);
void darwin_set_error(char **error_message, const char *format, ...) __attribute__((format(printf, 2, 3)));
void darwin_log(const char *format, ...) __attribute__((format(printf, 1, 2)));

#include "darwin_identity.h"
#include "darwin_services.h"

#if DARWIN_RUNNER
extern struct darwin_runtime_locks {
    pthread_mutex_t host_library;
    pthread_mutex_t route;
    pthread_mutex_t images;
    pthread_mutex_t missing;
    pthread_mutex_t xpc;
    pthread_mutex_t bundles;
    pthread_mutex_t command;
    pthread_mutex_t exec;
    pthread_mutex_t fd;
} darwin_locks;
void darwin_mounts_lock(void);
void darwin_mounts_unlock(bool child);
extern darwin_container darwin_runtime;
extern darwin_slot *darwin_self;
void darwin_quarantine_created(int fd);
extern darwin_program darwin_guest;
extern char **darwin_host_env;
int darwin_process_init(void);
int darwin_process_prepare(darwin_program *program);
int darwin_signal_init(void);
#include "darwin_loader.h"
#else
int darwin_system_mount(darwin_container *container, char **error_message);
int darwin_data_lock(const char *path);
int darwin_remove_tree(const char *path);
#endif

#endif
