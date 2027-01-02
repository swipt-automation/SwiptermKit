// SQLite of the host serves the programs of the container and the frameworks of the host. A database can be open in a
// program that has its own SQLite at the same time, so that the files next to it and the locks have to be those of the
// container. SQLite reaches files through functions that an application can replace, and here they are those of a
// program for the names below `root`.
#include "runner/filesystem/sqlite.h"

#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/resolve.h"
#include "runner/filesystem/root.h"
#include "runner/filesystem/vfd.h"
#include "runner/loader/host.h"
#include "runner/loader/symbols.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "runner/state.h"
#include "shared/allocation.h"
#include "shared/gate.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sqlite3.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <unistd.h>

#define SQLITE "/usr/lib/libsqlite3.dylib"

int shim_fchmod(int fd, mode_t mode);
int shim_fchown(int fd, uid_t owner, gid_t group);
int shim_mkdir(const char *path, mode_t mode);
ssize_t shim_readlink(const char *path, char *buffer, size_t size);

static struct {
    typeof(&sqlite3_open_v2) open_v2;
    typeof(&sqlite3_exec) exec;
    typeof(&sqlite3_vfs_find) vfs_find;
    typeof(&sqlite3_vfs_register) vfs_register;
    typeof(&sqlite3_uri_key) uri_key;
    typeof(&sqlite3_uri_parameter) uri_parameter;
    typeof(&sqlite3_create_filename) create_filename;
    typeof(&sqlite3_free_filename) free_filename;
} host;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

// MARK: - Names

// SQLite asks the kernel about the directory of a database, so that the path in the container is a single component.
enum : char { SEPARATOR = '\x1f' };

static char root[PATH_MAX];
static size_t root_length;

static bool name_of_guest(const char *guest, char *name, size_t size) {
    if (root_length + strlen(guest) >= MIN(size, PATH_MAX)) {
        errno = ENAMETOOLONG;
        return false;
    }
    memcpy(name, root, root_length);
    char *target = name + root_length;
    for (; *guest != '\0'; ++guest) {
        *target++ = *guest == '/' ? SEPARATOR : *guest;
    }
    *target = '\0';
    return true;
}

bool darwin_sqlite_path_to_guest(const char *name, char guest[DARWIN_PATH_MAX]) {
    if (root_length == 0 || strncmp(name, root, root_length) != 0) {
        return false;
    }
    if (strlcpy(guest, name + root_length, DARWIN_PATH_MAX) >= DARWIN_PATH_MAX) {
        return false;
    }
    for (char *separator = guest; (separator = strchr(separator, SEPARATOR)) != nullptr;) {
        *separator = '/';
    }
    return true;
}

// MARK: - System calls

// The descriptors that belong to files of the container.
static _Atomic uint8_t opened[DARWIN_MAX_FILES];

static bool is_opened(int fd) {
    return (unsigned)fd < DARWIN_MAX_FILES && opened[fd];
}

static int note_opened(int fd, bool guest) {
    if ((unsigned)fd < DARWIN_MAX_FILES) {
        opened[fd] = guest;
    }
    return fd;
}

typedef enum : uint8_t {
    CALL_OPEN,
    CALL_CLOSE,
    CALL_ACCESS,
    CALL_STAT,
    CALL_LSTAT,
    CALL_FSTAT,
    CALL_FTRUNCATE,
    CALL_FCNTL,
    CALL_READ,
    CALL_PREAD,
    CALL_WRITE,
    CALL_PWRITE,
    CALL_FCHMOD,
    CALL_FCHOWN,
    CALL_UNLINK,
    CALL_OPEN_DIRECTORY,
    CALL_MKDIR,
    CALL_RMDIR,
    CALL_READLINK,
    CALL_MMAP,
    CALL_MUNMAP,
    CALL_COUNT,
} call;

static sqlite3_syscall_ptr originals[CALL_COUNT];
DARWIN_THREAD_STATE(int, last_opened)
#define ORIGINAL(call_, type, ...)                                                                                     \
    ({                                                                                                                 \
        DARWIN_HOST_BYPASS;                                                                                            \
        ((type)originals[call_])(__VA_ARGS__);                                                                         \
    })

static bool denies_write(const char *path) {
    if (!darwin_host_path_is_system_resource(path)) {
        return false;
    }
    errno = EROFS;
    return true;
}

static int call_open(const char *path, int flags, int mode) {
    char guest[DARWIN_PATH_MAX];
    int fd;
    if (darwin_sqlite_path_to_guest(path, guest)) {
        fd = note_opened(shim_open(guest, flags, mode), true);
    } else if ((flags & (O_ACCMODE | O_CREAT | O_TRUNC)) != O_RDONLY && denies_write(path)) {
        return -1;
    } else {
        fd = note_opened(ORIGINAL(CALL_OPEN, int (*)(const char *, int, int), path, flags, mode), false);
    }
    if (fd >= 0) {
        *last_opened_state() = fd;
    }
    return fd;
}

static int call_close(int fd) {
    if (is_opened(fd)) {
        note_opened(fd, false);
        return shim_close(fd);
    }
    return ORIGINAL(CALL_CLOSE, int (*)(int), fd);
}

static int call_access(const char *path, int mode) {
    char guest[DARWIN_PATH_MAX];
    return darwin_sqlite_path_to_guest(path, guest) ? shim_access(guest, mode)
                                                    : ORIGINAL(CALL_ACCESS, int (*)(const char *, int), path, mode);
}

static int call_stat(const char *path, struct stat *info) {
    char guest[DARWIN_PATH_MAX];
    return darwin_sqlite_path_to_guest(path, guest)
               ? shim_stat(guest, info)
               : ORIGINAL(CALL_STAT, int (*)(const char *, struct stat *), path, info);
}

static int call_lstat(const char *path, struct stat *info) {
    char guest[DARWIN_PATH_MAX];
    return darwin_sqlite_path_to_guest(path, guest)
               ? shim_lstat(guest, info)
               : ORIGINAL(CALL_LSTAT, int (*)(const char *, struct stat *), path, info);
}

static int call_fstat(int fd, struct stat *info) {
    return is_opened(fd) ? shim_fstat(fd, info) : ORIGINAL(CALL_FSTAT, int (*)(int, struct stat *), fd, info);
}

static int call_ftruncate(int fd, off_t size) {
    return is_opened(fd) ? darwin_fd_truncate(fd, size) : ORIGINAL(CALL_FTRUNCATE, int (*)(int, off_t), fd, size);
}

static int call_fcntl(int fd, int command, ...) {
    va_list arguments;
    va_start(arguments, command);
    intptr_t argument = va_arg(arguments, intptr_t);
    va_end(arguments);
    return is_opened(fd) ? shim_fcntl(fd, command, argument)
                         : ORIGINAL(CALL_FCNTL, int (*)(int, int, ...), fd, command, argument);
}

static ssize_t call_read(int fd, void *buffer, size_t size) {
    return is_opened(fd) ? darwin_fd_read(fd, buffer, size)
                         : ORIGINAL(CALL_READ, ssize_t (*)(int, void *, size_t), fd, buffer, size);
}

static ssize_t call_pread(int fd, void *buffer, size_t size, off_t offset) {
    return is_opened(fd) ? darwin_fd_pread(fd, buffer, size, offset)
                         : ORIGINAL(CALL_PREAD, ssize_t (*)(int, void *, size_t, off_t), fd, buffer, size, offset);
}

static ssize_t call_write(int fd, const void *buffer, size_t size) {
    return is_opened(fd) ? darwin_fd_write(fd, buffer, size)
                         : ORIGINAL(CALL_WRITE, ssize_t (*)(int, const void *, size_t), fd, buffer, size);
}

static ssize_t call_pwrite(int fd, const void *buffer, size_t size, off_t offset) {
    if (!is_opened(fd)) {
        return ORIGINAL(CALL_PWRITE, ssize_t (*)(int, const void *, size_t, off_t), fd, buffer, size, offset);
    }
    return darwin_vfd_is_virtual(fd) ? shim_result(darwin_vfd_pwrite(fd, buffer, size, offset))
                                     : pwrite(fd, buffer, size, offset);
}

static int call_fchmod(int fd, mode_t mode) {
    return is_opened(fd) ? shim_fchmod(fd, mode) : ORIGINAL(CALL_FCHMOD, int (*)(int, mode_t), fd, mode);
}

static int call_fchown(int fd, uid_t owner, gid_t group) {
    return is_opened(fd) ? shim_fchown(fd, owner, group)
                         : ORIGINAL(CALL_FCHOWN, int (*)(int, uid_t, gid_t), fd, owner, group);
}

static int call_unlink(const char *path) {
    char guest[DARWIN_PATH_MAX];
    if (darwin_sqlite_path_to_guest(path, guest)) {
        return shim_unlink(guest);
    }
    return denies_write(path) ? -1 : ORIGINAL(CALL_UNLINK, int (*)(const char *), path);
}

// The directory gets a descriptor for the sake of fsync, which SQLite calls directly.
static int call_open_directory(const char *path, int *fd) {
    char guest[DARWIN_PATH_MAX];
    if (!darwin_sqlite_path_to_guest(path, guest)) {
        int result = ORIGINAL(CALL_OPEN_DIRECTORY, int (*)(const char *, int *), path, fd);
        if (result == SQLITE_OK) {
            note_opened(*fd, false);
        }
        return result;
    }
    char *slash = strrchr(guest, '/');
    slash[slash == guest] = '\0';
    *fd = note_opened(shim_open(guest, O_RDONLY | O_CLOEXEC), true);
    if (*fd < 0) {
        return SQLITE_CANTOPEN;
    }
    // With a descriptor that is not open, the fsync of SQLite fails as well.
    if (darwin_vfd_is_virtual(*fd) && darwin_vfd_fsync(*fd, false) != 0) {
        call_close(*fd);
        *fd = -1;
    }
    return SQLITE_OK;
}

static int call_mkdir(const char *path, mode_t mode) {
    char guest[DARWIN_PATH_MAX];
    return darwin_sqlite_path_to_guest(path, guest) ? shim_mkdir(guest, mode)
                                                    : ORIGINAL(CALL_MKDIR, int (*)(const char *, mode_t), path, mode);
}

static int call_rmdir(const char *path) {
    char guest[DARWIN_PATH_MAX];
    return darwin_sqlite_path_to_guest(path, guest) ? shim_rmdir(guest)
                                                    : ORIGINAL(CALL_RMDIR, int (*)(const char *), path);
}

static ssize_t call_readlink(const char *path, char *buffer, size_t size) {
    char guest[DARWIN_PATH_MAX];
    return darwin_sqlite_path_to_guest(path, guest)
               ? shim_readlink(guest, buffer, size)
               : ORIGINAL(CALL_READLINK, ssize_t (*)(const char *, char *, size_t), path, buffer, size);
}

static void *call_mmap(void *address, size_t size, int protection, int flags, int fd, off_t offset) {
    return is_opened(fd) && darwin_vfd_is_virtual(fd)
               ? darwin_vfd_mmap(address, size, protection, flags, fd, offset)
               : ORIGINAL(CALL_MMAP, void *(*)(void *, size_t, int, int, int, off_t), address, size, protection, flags,
                          fd, offset);
}

static int call_munmap(void *address, size_t size) {
    darwin_fd_unmap(address, size);
    return 0;
}

static const struct {
    const char *name;
    void *function;
} calls[CALL_COUNT] = {
    [CALL_OPEN] = {"open", call_open},
    [CALL_CLOSE] = {"close", call_close},
    [CALL_ACCESS] = {"access", call_access},
    [CALL_STAT] = {"stat", call_stat},
    [CALL_LSTAT] = {"lstat", call_lstat},
    [CALL_FSTAT] = {"fstat", call_fstat},
    [CALL_FTRUNCATE] = {"ftruncate", call_ftruncate},
    [CALL_FCNTL] = {"fcntl", call_fcntl},
    [CALL_READ] = {"read", call_read},
    [CALL_PREAD] = {"pread", call_pread},
    [CALL_WRITE] = {"write", call_write},
    [CALL_PWRITE] = {"pwrite", call_pwrite},
    [CALL_FCHMOD] = {"fchmod", call_fchmod},
    [CALL_FCHOWN] = {"fchown", call_fchown},
    [CALL_UNLINK] = {"unlink", call_unlink},
    [CALL_OPEN_DIRECTORY] = {"openDirectory", call_open_directory},
    [CALL_MKDIR] = {"mkdir", call_mkdir},
    [CALL_RMDIR] = {"rmdir", call_rmdir},
    [CALL_READLINK] = {"readlink", call_readlink},
    [CALL_MMAP] = {"mmap", call_mmap},
    [CALL_MUNMAP] = {"munmap", call_munmap},
};

// MARK: - Files

typedef struct {
    sqlite3_vfs vfs;
    sqlite3_vfs *base;
    // Its names are paths of the container, for the connections of programs. Otherwise they are those of the host.
    bool guest;
    char name[64];
} volume_vfs;

// Follows the file of the VFS that does the work.
typedef struct {
    sqlite3_io_methods methods;
    const sqlite3_io_methods *base;
    sqlite3_filename name;
    int fd;
} file_state;

static size_t base_file_offset;

static file_state *state_of(sqlite3_file *file) {
    return (file_state *)((char *)file + base_file_offset);
}

static int file_close(sqlite3_file *file) {
    file_state *state = state_of(file);
    sqlite3_filename name = state->name;
    int result = state->base->xClose(file);
    host.free_filename(name);
    return result;
}

static int file_sync(sqlite3_file *file, int flags) {
    const file_state *state = state_of(file);
    if (!is_opened(state->fd) || !darwin_vfd_is_virtual(state->fd)) {
        return state->base->xSync(file, flags);
    }
    return darwin_vfd_fsync(state->fd, (flags & 0xf) == SQLITE_SYNC_FULL) == 0 ? SQLITE_OK : SQLITE_IOERR_FSYNC;
}

static int inner_filename(const char *name, int flags, sqlite3_filename *filename) {
    char inner[PATH_MAX];
    if (!name_of_guest(name, inner, sizeof(inner))) {
        return SQLITE_CANTOPEN;
    }
    const char *parameters[64];
    int count = 0;
    if ((flags & SQLITE_OPEN_URI) != 0) {
        for (const char *key; count < 32 && (key = host.uri_key(name, count)) != nullptr; ++count) {
            parameters[count * 2] = key;
            parameters[count * 2 + 1] = host.uri_parameter(name, key);
        }
    }
    *filename = host.create_filename(inner, "", "", count, parameters);
    return *filename == nullptr ? SQLITE_NOMEM : SQLITE_OK;
}

static int vfs_open(sqlite3_vfs *vfs, const char *name, sqlite3_file *file, int flags, int *flags_out) {
    const volume_vfs *volume = (volume_vfs *)vfs;
    sqlite3_filename made = nullptr;
    if (volume->guest && name != nullptr) {
        int result = inner_filename(name, flags, &made);
        if (result != SQLITE_OK) {
            file->pMethods = nullptr;
            return result;
        }
    } else if (name != nullptr && (flags & (SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE)) != 0 &&
               darwin_host_path_is_system_resource(name)) {
        file->pMethods = nullptr;
        return SQLITE_READONLY;
    }
    int *last_opened = last_opened_state();
    *last_opened = -1;
    int result = volume->base->xOpen(volume->base, made != nullptr ? made : name, file, flags, flags_out);
    int opened_fd = *last_opened;
    if (result != SQLITE_OK || file->pMethods == nullptr) {
        host.free_filename(made);
        return result;
    }
    file_state *state = state_of(file);
    *state = (file_state){.methods = *file->pMethods, .base = file->pMethods, .name = made, .fd = opened_fd};
    state->methods.xClose = file_close;
    state->methods.xSync = file_sync;
    file->pMethods = &state->methods;
    return SQLITE_OK;
}

static int vfs_delete(sqlite3_vfs *vfs, const char *name, int sync) {
    const volume_vfs *volume = (volume_vfs *)vfs;
    char inner[PATH_MAX];
    if (volume->guest) {
        if (!name_of_guest(name, inner, sizeof(inner))) {
            return SQLITE_IOERR_DELETE;
        }
        name = inner;
    }
    return volume->base->xDelete(volume->base, name, sync);
}

static int vfs_access(sqlite3_vfs *vfs, const char *name, int flags, int *result) {
    const volume_vfs *volume = (volume_vfs *)vfs;
    char inner[PATH_MAX];
    if (volume->guest) {
        if (!name_of_guest(name, inner, sizeof(inner))) {
            return SQLITE_IOERR_ACCESS;
        }
        name = inner;
    }
    return volume->base->xAccess(volume->base, name, flags, result);
}

static int vfs_full_path(sqlite3_vfs *vfs, const char *name, int size, char *path) {
    const volume_vfs *volume = (volume_vfs *)vfs;
    char guest[DARWIN_PATH_MAX];
    bool host_name = !darwin_path_to_guest(name, guest) && !volume->guest;
    if (host_name && darwin_host_path_is_private(name)) {
        return volume->base->xFullPathname(volume->base, name, size, path);
    }
    if (strnlen(name, sizeof(guest)) == sizeof(guest)) {
        errno = ENAMETOOLONG;
        return SQLITE_CANTOPEN;
    }
    struct stat info;
    bool link = shim_lstat(guest, &info) == 0 && S_ISLNK(info.st_mode);
    DARWIN_NODE(node);
    bool resolved = darwin_node_resolve_at(AT_FDCWD, guest, true, &node);
    if (host_name && (resolved ? !node.exists : errno == ENOENT || errno == ENOTDIR) &&
        darwin_host_path_is_system_resource(name)) {
        int result = volume->base->xFullPathname(volume->base, name, size, path);
        // vfs_open knows by the name that the file is not to be written.
        return (result & 0xff) != SQLITE_OK || darwin_host_path_is_system_resource(path) ? result : SQLITE_CANTOPEN;
    }
    if (resolved) {
        strlcpy(guest, node.guest, sizeof(guest));
        darwin_root_strip(guest);
    }
    if (volume->guest ? strlcpy(path, guest, (size_t)size) >= (size_t)size
                      : !name_of_guest(guest, path, (size_t)size)) {
        return SQLITE_CANTOPEN;
    }
    return link ? SQLITE_OK_SYMLINK : SQLITE_OK;
}

// MARK: - Registration

static volume_vfs *default_vfs;

static volume_vfs *make_vfs(sqlite3_vfs *base, bool guest) {
    volume_vfs *made = process_calloc(1, sizeof(*made));
    *made = (volume_vfs){.vfs = *base, .base = base, .guest = guest};
    snprintf(made->name, sizeof(made->name), "%s%s", guest ? "container-" : "", base->zName);
    made->vfs.zName = made->name;
    made->vfs.pNext = nullptr;
    if (guest) {
        made->vfs.mxPathname = MIN(base->mxPathname, PATH_MAX - 1) - (int)root_length;
    }
    made->vfs.szOsFile = (int)(base_file_offset + sizeof(file_state));
    made->vfs.xOpen = vfs_open;
    made->vfs.xDelete = vfs_delete;
    made->vfs.xAccess = vfs_access;
    made->vfs.xFullPathname = vfs_full_path;
    return made;
}

static void prepare(sqlite3_vfs *unix) {
    DARWIN_HOST_BYPASS;
    root_length = (size_t)snprintf(root, sizeof(root), "%s/sqlite", darwin_runtime.run_path);
    (mkdir)(root, 0700);
    strlcat(root, "/", sizeof(root));
    ++root_length;
    for (size_t i = 0; i < CALL_COUNT; ++i) {
        originals[i] = unix->xGetSystemCall(unix, calls[i].name);
        unix->xSetSystemCall(unix, calls[i].name, (sqlite3_syscall_ptr)calls[i].function);
    }
    size_t max_os_file = (size_t)unix->szOsFile;
    for (sqlite3_vfs *vfs = unix; vfs != nullptr; vfs = vfs->pNext) {
        if (strncmp(vfs->zName, "unix", 4) == 0 && (size_t)vfs->szOsFile > max_os_file) {
            max_os_file = (size_t)vfs->szOsFile;
        }
    }
    base_file_offset = roundup(max_os_file, 16);
    volume_vfs *made[16];
    size_t count = 0;
    for (sqlite3_vfs *vfs = unix; vfs != nullptr && count < 16; vfs = vfs->pNext) {
        if (strncmp(vfs->zName, "unix", 4) == 0) {
            made[count++] = make_vfs(vfs, true);
        }
    }
    for (size_t i = 0; i < count; ++i) {
        host.vfs_register(&made[i]->vfs, false);
    }
    default_vfs = make_vfs(unix, false);
}

bool darwin_sqlite_install(void) {
    pthread_mutex_lock(&lock);
    if (host.open_v2 == nullptr) {
        void *library = darwin_host_dlopen(SQLITE, RTLD_LAZY | RTLD_LOCAL);
        if (library == nullptr) {
            pthread_mutex_unlock(&lock);
            return false;
        }
        host.open_v2 = dlsym(library, "sqlite3_open_v2");
        host.exec = dlsym(library, "sqlite3_exec");
        host.vfs_find = dlsym(library, "sqlite3_vfs_find");
        host.vfs_register = dlsym(library, "sqlite3_vfs_register");
        host.uri_key = dlsym(library, "sqlite3_uri_key");
        host.uri_parameter = dlsym(library, "sqlite3_uri_parameter");
        host.create_filename = dlsym(library, "sqlite3_create_filename");
        host.free_filename = dlsym(library, "sqlite3_free_filename");
    }
    sqlite3_vfs *current = host.vfs_find(nullptr);
    if (current != nullptr && strcmp(current->zName, "unix") == 0 &&
        (default_vfs == nullptr || current != &default_vfs->vfs)) {
        if (default_vfs == nullptr) {
            prepare(current);
        }
        host.vfs_register(&default_vfs->vfs, true);
    }
    pthread_mutex_unlock(&lock);
    return true;
}

// MARK: - Connections of programs

static int guest_open_v2(const char *filename, sqlite3 **database, int flags, const char *name) {
    if (!darwin_sqlite_install()) {
        *database = nullptr;
        return SQLITE_CANTOPEN;
    }
    char volume[64];
    if (name == nullptr ? host.vfs_find(nullptr) == &default_vfs->vfs : strncmp(name, "unix", 4) == 0) {
        snprintf(volume, sizeof(volume), "container-%s", name != nullptr ? name : default_vfs->name);
        name = host.vfs_find(volume) != nullptr ? volume : name;
    }
    return host.open_v2(filename, database, flags, name);
}

static int guest_open(const char *filename, sqlite3 **database) {
    return guest_open_v2(filename, database, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
}

static int guest_open16(const void *filename, sqlite3 **database) {
    const uint16_t *source = filename;
    size_t units = 0;
    while (source[units] != 0) {
        ++units;
    }
    char *name = runtime_malloc(3 * units + 1);
    if (name == nullptr) {
        *database = nullptr;
        return SQLITE_NOMEM;
    }
    size_t length = 0;
    for (; *source != 0; ++source) {
        uint32_t character = *source;
        if (character >= 0xd800 && character < 0xdc00 && source[1] >= 0xdc00 && source[1] < 0xe000) {
            character = 0x10000 + ((character - 0xd800) << 10) + (*++source - 0xdc00);
        }
        if (character < 0x80) {
            name[length++] = (char)character;
        } else if (character < 0x800) {
            name[length++] = (char)(0xc0 | character >> 6);
            name[length++] = (char)(0x80 | (character & 0x3f));
        } else {
            if (character < 0x10000) {
                name[length++] = (char)(0xe0 | character >> 12);
            } else {
                name[length++] = (char)(0xf0 | character >> 18);
                name[length++] = (char)(0x80 | (character >> 12 & 0x3f));
            }
            name[length++] = (char)(0x80 | (character >> 6 & 0x3f));
            name[length++] = (char)(0x80 | (character & 0x3f));
        }
    }
    name[length] = '\0';
    int result = guest_open(name, database);
    runtime_free(name);
    if (result == SQLITE_OK) {
        // Applies to a new database only, as the function does.
        host.exec(*database, "PRAGMA encoding = 'UTF-16'", nullptr, nullptr, nullptr);
    }
    return result;
}

static const void *resolve_open(void) {
    return guest_open;
}
DARWIN_OVERRIDE(SQLITE, "_sqlite3_open", .resolve = resolve_open)

static const void *resolve_open_v2(void) {
    return guest_open_v2;
}
DARWIN_OVERRIDE(SQLITE, "_sqlite3_open_v2", .resolve = resolve_open_v2)

static const void *resolve_open16(void) {
    return guest_open16;
}
DARWIN_OVERRIDE(SQLITE, "_sqlite3_open16", .resolve = resolve_open16)
