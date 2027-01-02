#include "runner/filesystem/filesystem.h"

#include "runner/filesystem/vfd.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "shared/allocation.h"
#include "shared/descriptors.h"
#include "shared/gate.h"
#include "shared/volume.h"

#include <copyfile.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <removefile.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/acl.h>
#include <sys/clonefile.h>
#include <sys/kauth.h>
#include <sys/xattr.h>
#include <unistd.h>

// One side of a copy, which is a path or a descriptor. A side that the caller left to `copyfile` has neither.
typedef struct {
    const char *path;
    bool follow;
    int fd;
    darwin_node node;
} copy_end;

#define COPY_END(name, path_, follow_)                                                                                 \
    copy_end name __attribute__((cleanup(copy_end_release))) = {.path = path_, .follow = follow_, .fd = -1}

static void copy_end_release(copy_end *end) {
    darwin_node_release(&end->node);
}

// Looks at the file again after it was made.
static bool copy_end_refresh(copy_end *end) {
    darwin_node_release(&end->node);
    end->node = (darwin_node){};
    return end->fd >= 0 ? darwin_fd_find(end->fd, &end->node, true)
                        : darwin_node_resolve_at(AT_FDCWD, end->path, end->follow, &end->node);
}

static int copy_end_stat(const copy_end *end, struct stat *info) {
    if (end->fd < 0 && !end->node.exists) {
        errno = ENOENT;
        return -1;
    }
    return darwin_node_fstat(&end->node, end->fd, info);
}

// MARK: - Progress

// What copyfile_state_get tells about a copy that this file made instead of the system.
typedef struct copy_record {
    struct copy_record *next;
    copyfile_state_t state;
    off_t copied;
    bool cloned;
    char *attribute;
} copy_record;

static copy_record *records;

static copy_record *record_find(copyfile_state_t state) {
    pthread_mutex_lock(&darwin_locks.copies);
    copy_record *record = records;
    while (record != nullptr && record->state != state) {
        record = record->next;
    }
    pthread_mutex_unlock(&darwin_locks.copies);
    return record;
}

static void record_remove(copyfile_state_t state) {
    copy_record *removed = nullptr;
    pthread_mutex_lock(&darwin_locks.copies);
    for (copy_record **link = &records; *link != nullptr; link = &(*link)->next) {
        if ((*link)->state == state) {
            removed = *link;
            *link = removed->next;
            break;
        }
    }
    pthread_mutex_unlock(&darwin_locks.copies);
    if (removed != nullptr) {
        runtime_free(removed->attribute);
        runtime_free(removed);
    }
}

static copy_record *record_add(copyfile_state_t state) {
    record_remove(state);
    copy_record *record = runtime_calloc(1, sizeof(*record));
    record->state = state;
    pthread_mutex_lock(&darwin_locks.copies);
    record->next = records;
    records = record;
    pthread_mutex_unlock(&darwin_locks.copies);
    return record;
}

int shim_copyfile_state_get(copyfile_state_t state, uint32_t flag, void *value) {
    const copy_record *record = record_find(state);
    if (record == nullptr || value == nullptr) {
        return copyfile_state_get(state, flag, value);
    }
    switch (flag) {
    case COPYFILE_STATE_COPIED:
        *(off_t *)value = record->copied;
        return 0;
    case COPYFILE_STATE_XATTRNAME:
        *(char **)value = record->attribute;
        return 0;
    case COPYFILE_STATE_WAS_CLONED:
        *(bool *)value = record->cloned;
        return 0;
    default:
        return copyfile_state_get(state, flag, value);
    }
}
DARWIN_SHIM(copyfile_state_get)

int shim_copyfile_state_free(copyfile_state_t state) {
    record_remove(state);
    DARWIN_HOST_BYPASS;
    return copyfile_state_free(state);
}
DARWIN_SHIM(copyfile_state_free)

typedef struct {
    copyfile_flags_t flags;
    copyfile_state_t state;
    // Without a state there is none.
    copy_record *record;
    copyfile_callback_t callback;
    void *context;
} copy_job;

static copy_job copy_job_start(copyfile_state_t state, copyfile_flags_t flags) {
    copy_job job = {.flags = flags, .state = state};
    if (state != nullptr) {
        job.record = record_add(state);
        HOST_CALL(copyfile_state_get(state, COPYFILE_STATE_STATUS_CB, &job.callback));
        HOST_CALL(copyfile_state_get(state, COPYFILE_STATE_STATUS_CTX, &job.context));
    }
    return job;
}

// Returns what the program wants, with errno when that is to quit.
static int copy_report(const copy_job *job, int what, int stage, const copy_end *from, const copy_end *to) {
    int answer = COPYFILE_CONTINUE;
    if (job->callback) {
        answer = HOST_CALL(job->callback(what, stage, job->state, from->path, to->path, job->context));
        if (answer == COPYFILE_QUIT) {
            errno = ECANCELED;
        }
    }
    return answer;
}

// MARK: - Copies

static bool uses_host_files(const copy_end *end) {
    return (end->path == nullptr && end->fd < 0) || darwin_node_ops(&end->node)->host_files;
}

// Gives the file that was written to the user, and with COPYFILE_STAT the mode of the source.
static int copy_claim(const copy_end *to, const darwin_attr *source, copyfile_flags_t flags) {
    const darwin_cred *cred = darwin_cred_current();
    bool copy_mode =
        source != nullptr && (flags & COPYFILE_STAT) != 0 && (flags & (COPYFILE_PACK | COPYFILE_UNPACK)) == 0;
    struct stat info;
    if (copy_end_stat(to, &info) != 0) {
        return copy_mode ? -1 : 0;
    }
    darwin_attr attr = darwin_attr_from(&info);
    if (copy_mode) {
        attr.mode = (attr.mode & ~ACCESSPERMS) | (source->mode & ACCESSPERMS);
    }
    if (cred->uid == 0) {
        if (source == nullptr) {
            return 0;
        }
        attr.uid = source->uid;
        attr.gid = source->gid;
    } else {
        attr.uid = cred->uid;
        if (!darwin_cred_member(cred, attr.gid)) {
            attr.gid = cred->groups[0];
        }
        attr.mode &= ~(S_ISUID | S_ISGID);
    }
    int result = darwin_node_set_attr(&to->node, to->fd, &attr);
    return copy_mode ? result : 0;
}

static int copy_xattrs(const copy_end *from, const copy_end *to, const copy_job *job) {
    ssize_t length = darwin_node_listxattr(&from->node, from->fd, nullptr, 0);
    if (length <= 0) {
        return (int)length;
    }
    char *names = runtime_malloc((size_t)length);
    length = darwin_node_listxattr(&from->node, from->fd, names, (size_t)length);
    int result = length < 0 ? -1 : 0;
    for (const char *name = names; result == 0 && name < names + length; name += strlen(name) + 1) {
        if (job->record != nullptr) {
            runtime_free(job->record->attribute);
            job->record->attribute = runtime_strdup(name);
        }
        int answer = copy_report(job, COPYFILE_COPY_XATTR, COPYFILE_START, from, to);
        if (answer != COPYFILE_CONTINUE) {
            result = answer == COPYFILE_QUIT ? -1 : 0;
            continue;
        }
        ssize_t size = darwin_node_getxattr(&from->node, from->fd, name, nullptr, 0);
        void *value = runtime_malloc((size_t)MAX(size, 1));
        size = size < 0 ? size : darwin_node_getxattr(&from->node, from->fd, name, value, (size_t)size);
        // Somebody can have removed it since, and the system keeps some for itself.
        if (size < 0 ? errno != ENOATTR && errno != EPERM
                     : darwin_node_setxattr(&to->node, to->fd, name, value, (size_t)size) != 0 && errno != EPERM) {
            result = -1;
        }
        runtime_free(value);
        if (job->callback != nullptr) {
            answer = copy_report(job, COPYFILE_COPY_XATTR, result == 0 ? COPYFILE_FINISH : COPYFILE_ERR, from, to);
            result = answer == COPYFILE_QUIT ? -1 : 0;
        }
    }
    runtime_free(names);
    return result;
}

static int copy_stat(const struct stat *source, const copy_end *to, copyfile_flags_t flags) {
    darwin_attr attr = darwin_attr_from(source);
    if (copy_claim(to, &attr, flags) != 0 ||
        darwin_node_set_times(&to->node, to->fd, (struct timespec[]){source->st_atimespec, source->st_mtimespec}) !=
            0) {
        return -1;
    }
    uint32_t kept = UF_COMPRESSED | UF_TRACKED | SF_RESTRICTED;
    if (darwin_node_ops(&to->node)->host_files || darwin_cred_current()->uid != 0) {
        kept |= SF_SETTABLE;
    }
    return darwin_node_set_flags(&to->node, to->fd, source->st_flags & ~kept);
}

// Moves both files on to the next data, and returns where that ends, or 0 when only a hole is left.
static off_t copy_skip_hole(int input, int output, off_t position) {
    off_t data = darwin_fd_seek(input, position, SEEK_DATA);
    if (data < 0 && errno == ENXIO) {
        off_t end = darwin_fd_seek(input, 0, SEEK_END);
        return end < 0 || darwin_fd_seek(output, end, SEEK_SET) < 0 ? -1 : 0;
    }
    off_t hole = data < 0 ? -1 : darwin_fd_seek(input, data, SEEK_HOLE);
    return hole < 0 || darwin_fd_seek(input, data, SEEK_SET) < 0 || darwin_fd_seek(output, data, SEEK_SET) < 0 ? -1
                                                                                                               : hole;
}

static bool copy_can_skip(int input, int output, const copy_job *job) {
    struct stat info;
    return (job->flags & COPYFILE_DATA_SPARSE) != 0 && shim_fstat(output, &info) == 0 && S_ISREG(info.st_mode) &&
           info.st_size == 0 && shim_fstat(input, &info) == 0 && S_ISREG(info.st_mode) &&
           darwin_fd_seek(input, 0, SEEK_CUR) == 0;
}

static int copy_bytes(int input, int output, const copy_end *from, const copy_end *to, const copy_job *job) {
    enum { SIZE = 1 << 20 };

    uint8_t *buffer = runtime_malloc(SIZE);
    int result = 0;
    bool sparse = copy_can_skip(input, output, job);
    for (off_t position = 0, end = 0;;) {
        if (sparse && position >= end) {
            end = copy_skip_hole(input, output, position);
            if (end <= 0) {
                result = end < 0 ? -1 : 0;
                break;
            }
            position = darwin_fd_seek(input, 0, SEEK_CUR);
        }
        ssize_t length = darwin_fd_read(input, buffer, sparse ? (size_t)MIN((off_t)SIZE, end - position) : SIZE);
        if (length == 0) {
            break;
        }
        for (ssize_t written = 0; result == 0 && written < length;) {
            ssize_t count = darwin_fd_write(output, buffer + written, (size_t)(length - written));
            if (count >= 0) {
                written += count;
            } else if (errno != EINTR) {
                result = -1;
            }
        }
        if (result != 0 || (length < 0 && errno != EINTR)) {
            result = -1;
            break;
        }
        position += length > 0 ? length : 0;
        if (length > 0 && job->record != nullptr) {
            job->record->copied += length;
        }
        if (length > 0 && copy_report(job, COPYFILE_COPY_DATA, COPYFILE_PROGRESS, from, to) == COPYFILE_QUIT) {
            result = -1;
            break;
        }
    }
    runtime_free(buffer);
    if (result == 0) {
        off_t end = darwin_fd_seek(output, 0, SEEK_CUR);
        result = end < 0 ? 0 : darwin_fd_truncate(output, end);
    }
    return result;
}

static int copy_regular(const copy_end *from, const copy_end *to, mode_t mode, const copy_job *job) {
    int input = from->fd >= 0 ? from->fd : darwin_open_at(AT_FDCWD, from->path, O_RDONLY | O_CLOEXEC, 0);
    if (input < 0) {
        return -1;
    }
    int output = to->fd;
    if (output < 0) {
        output =
            darwin_open_at(AT_FDCWD, to->path,
                           O_WRONLY | O_CREAT | O_CLOEXEC | ((job->flags & COPYFILE_EXCL) != 0 ? O_EXCL : O_TRUNC) |
                               (to->follow ? 0 : O_NOFOLLOW),
                           mode & ACCESSPERMS);
    }
    int result = output < 0 ? -1 : copy_bytes(input, output, from, to, job);
    if (output >= 0 && output != to->fd) {
        HOST_CALL(shim_close(output));
    }
    if (input != from->fd) {
        HOST_CALL(shim_close(input));
    }
    return result;
}

static int copy_link(const copy_end *from, copy_end *to) {
    char target[DARWIN_PATH_MAX];
    ssize_t length = darwin_node_readlink(&from->node, target, sizeof(target) - 1);
    if (length < 0) {
        return -1;
    }
    target[length] = '\0';
    to->follow = false;
    return shim_symlinkat(target, AT_FDCWD, to->path);
}

static int copy_content(const copy_end *from, copy_end *to, const struct stat *info, const copy_job *job) {
    if (from->path == nullptr || to->path == nullptr) {
        return copy_regular(from, to, info->st_mode, job);
    }
    if ((job->flags & COPYFILE_UNLINK) != 0 && to->node.exists && !S_ISDIR(to->node.host.st_mode) &&
        shim_unlink(to->path) != 0) {
        return -1;
    }
    if (S_ISLNK(info->st_mode)) {
        return copy_link(from, to);
    }
    if (!S_ISDIR(info->st_mode)) {
        return copy_regular(from, to, info->st_mode, job);
    }
    return to->node.exists ? 0 : shim_mkdirat(AT_FDCWD, to->path, info->st_mode | S_IRWXU);
}

// Copies everything but what the file contains and its attributes, if `flags` ask for it.
static int copy_attributes(const copy_end *from, const copy_end *to, const struct stat *info, const copy_job *job,
                           copyfile_flags_t flags) {
    return (flags & COPYFILE_XATTR) != 0 && copy_xattrs(from, to, job) != 0                                         ? -1
           : (flags & COPYFILE_ACL) != 0 && darwin_node_copy_filesec(&from->node, from->fd, &to->node, to->fd) != 0 ? -1
           : (flags & COPYFILE_STAT) != 0 && copy_stat(info, to, flags) != 0                                        ? -1
                                                                                                                    : 0;
}

static int copy_finish_move(const copy_end *from, const struct stat *info, copyfile_flags_t flags) {
    if ((flags & COPYFILE_MOVE) == 0 || from->path == nullptr) {
        return 0;
    }
    return S_ISDIR(info->st_mode) ? shim_rmdir(from->path) : shim_unlink(from->path);
}

static int copy_file(copy_end *from, copy_end *to, const struct stat *info, const copy_job *job) {
    copyfile_flags_t flags = job->flags;
    if ((flags & (COPYFILE_CLONE | COPYFILE_CLONE_FORCE)) != 0 && from->path != nullptr && to->path != nullptr &&
        !S_ISDIR(info->st_mode)) {
        bool cloned = shim_clonefileat(AT_FDCWD, from->path, AT_FDCWD, to->path,
                                       CLONE_NOOWNERCOPY | (from->follow ? 0 : CLONE_NOFOLLOW) |
                                           ((flags & COPYFILE_ACL) != 0 ? CLONE_ACL : 0)) == 0;
        if (cloned) {
            if (job->record != nullptr) {
                job->record->cloned = true;
            }
            return copy_finish_move(from, info, flags);
        }
        if (errno == EEXIST || (flags & COPYFILE_CLONE_FORCE) != 0) {
            return -1;
        }
    }
    return ((flags & COPYFILE_DATA) != 0 && copy_content(from, to, info, job) != 0) || !copy_end_refresh(to) ||
                   copy_attributes(from, to, info, job, flags) != 0
               ? -1
               : copy_finish_move(from, info, flags);
}

static int copy_tree(copy_end *from, copy_end *to, const copy_job *job);

static int copy_children(const copy_end *from, const copy_end *to, const copy_job *job) {
    char **names;
    size_t count;
    int error = darwin_node_names(&from->node, &names, &count);
    if (error) {
        errno = error;
        return -1;
    }
    int result = 0;
    for (size_t index = 0; index < count && result == 0; ++index) {
        const char *name = names[index];
        char source_path[DARWIN_PATH_MAX];
        char target_path[DARWIN_PATH_MAX];
        if (snprintf(source_path, sizeof(source_path), "%s/%s", from->path, name) >= (int)sizeof(source_path) ||
            snprintf(target_path, sizeof(target_path), "%s/%s", to->path, name) >= (int)sizeof(target_path)) {
            errno = ENAMETOOLONG;
            result = -1;
            break;
        }
        COPY_END(source, source_path, false);
        COPY_END(target, target_path, to->follow);
        if (!copy_end_refresh(&source) || !copy_end_refresh(&target) || copy_tree(&source, &target, job) != 0) {
            result = -1;
        }
    }
    darwin_names_free(names, count);
    return result;
}

// Runs one step of the copy of a tree between the calls of the program. Returns whether the copy goes on, and sets
// `skipped` when the program does not want this step.
static bool copy_step(const copy_job *job, int what, const copy_end *from, const copy_end *to, bool *skipped,
                      int (^step)(void)) {
    int answer = copy_report(job, what, COPYFILE_START, from, to);
    if (answer != COPYFILE_CONTINUE) {
        *skipped = true;
        return answer != COPYFILE_QUIT;
    }
    if (step() == 0) {
        return copy_report(job, what, COPYFILE_FINISH, from, to) != COPYFILE_QUIT;
    }
    *skipped = true;
    return job->callback != nullptr && copy_report(job, what, COPYFILE_ERR, from, to) != COPYFILE_QUIT;
}

static int copy_tree(copy_end *from, copy_end *to, const copy_job *job) {
    struct stat information;
    if (copy_end_stat(from, &information) != 0) {
        return -1;
    }
    const struct stat *info = &information;
    bool skipped = false;
    if (!S_ISDIR(info->st_mode)) {
        return copy_step(job, COPYFILE_RECURSE_FILE, from, to, &skipped, ^{ return copy_file(from, to, info, job); })
                   ? 0
                   : -1;
    }
    // Adding the files changes the times of the directory, which its mode may not even allow.
    bool made = copy_step(job, COPYFILE_RECURSE_DIR, from, to, &skipped, ^{
        return ((job->flags & COPYFILE_DATA) != 0 && copy_content(from, to, info, job) != 0) || !copy_end_refresh(to)
                   ? -1
                   : copy_attributes(from, to, info, job, job->flags & COPYFILE_XATTR);
    });
    if (!made || skipped) {
        return made ? 0 : -1;
    }
    if (copy_children(from, to, job) != 0) {
        return -1;
    }
    return copy_step(job, COPYFILE_RECURSE_DIR_CLEANUP, from, to, &skipped,
                     ^{
                         return copy_attributes(from, to, info, job, job->flags & ~COPYFILE_XATTR) != 0
                                    ? -1
                                    : copy_finish_move(from, info, job->flags);
                     })
               ? 0
               : -1;
}

// Copies files that host code has no paths for.
static int copy_between(copy_end *from, copy_end *to, const copy_job *job) {
    struct stat info;
    if (from->path != nullptr && to->path != nullptr && (job->flags & COPYFILE_RECURSIVE) != 0) {
        return copy_tree(from, to, job);
    }
    return copy_end_stat(from, &info) != 0 ? -1 : copy_file(from, to, &info, job);
}

// MARK: - AppleDouble

// An empty file of the host.
static bool open_temporary(char path[PATH_MAX], bool link, copy_end *end) {
    DARWIN_HOST_BYPASS;
    if (!darwin_temporary_path("copy", path) || (link && (symlink)("copy", path) != 0)) {
        return false;
    }
    int fd = HOST_CALL((open)(path, link ? O_RDONLY | O_SYMLINK : O_RDWR | O_CREAT | O_EXCL, 0600));
    end->fd = shim_result(darwin_fd_private(fd));
    return end->fd >= 0;
}

static int convert_packed(const char *from, const char *to, copyfile_flags_t flags) {
    DARWIN_HOST_BYPASS;
    return copyfile(from, to, nullptr, flags);
}

// Lets host code turn extended attributes into an AppleDouble file or back.
static int copy_packed(copy_end *from, copy_end *to, const copy_job *job) {
    copyfile_flags_t flags = job->flags;
    bool pack = (flags & COPYFILE_PACK) != 0;
    const copy_end *described = pack ? from : to;
    struct stat info;
    if (copy_end_stat(described, &info) != 0) {
        return -1;
    }
    char stub_path[PATH_MAX] = "";
    char packed_path[PATH_MAX] = "";
    copy_end stub = {.fd = -1};
    copy_end packed = {.fd = -1};
    int result = -1;
    if (open_temporary(stub_path, S_ISLNK(info.st_mode), &stub) && open_temporary(packed_path, false, &packed)) {
        if (pack) {
            result = copy_xattrs(from, &stub, job) ?: convert_packed(stub_path, packed_path, flags)
                ?: copy_regular(&packed, to, 0644, job);
        } else {
            result = copy_regular(from, &packed, 0600, job) ?: convert_packed(packed_path, stub_path, flags)
                ?: copy_xattrs(&stub, to, job);
        }
    }
    DARWIN_HOST_BYPASS;
    if (stub.fd >= 0) {
        HOST_CALL((close)(stub.fd));
    }
    if (packed.fd >= 0) {
        HOST_CALL((close)(packed.fd));
    }
    HOST_CALL((unlink)(stub_path));
    HOST_CALL((unlink)(packed_path));
    return result;
}

// MARK: - Host files

// A copy that the system makes, whose paths the program does not know.
typedef struct {
    copyfile_callback_t callback;
    void *context;
    const char *from;
    const char *to;
    size_t host_from_length;
    size_t host_to_length;
} host_copy;

// Turns the path of a file below the one that is copied into what the program would have got.
static const char *given_path(const char *host, const char *given, size_t host_length, char path[DARWIN_PATH_MAX]) {
    if (host == nullptr || given == nullptr || strlen(host) < host_length) {
        return host;
    }
    return snprintf(path, DARWIN_PATH_MAX, "%s%s", given, host + host_length) < DARWIN_PATH_MAX ? path : host;
}

static int host_copy_report(int what, int stage, copyfile_state_t state, const char *from, const char *to,
                            void *context) {
    const host_copy *copy = context;
    char source[DARWIN_PATH_MAX];
    char target[DARWIN_PATH_MAX];
    darwin_host_bypass_leave(0);
    int answer = copy->callback(what, stage, state, given_path(from, copy->from, copy->host_from_length, source),
                                given_path(to, copy->to, copy->host_to_length, target), copy->context);
    darwin_host_bypass_enter();
    return answer;
}

static int run_on_host(host_copy copy, copyfile_state_t state, int (^run)(void)) {
    DARWIN_HOST_BYPASS;
    if (state != nullptr) {
        record_remove(state);
        HOST_CALL(copyfile_state_get(state, COPYFILE_STATE_STATUS_CB, &copy.callback));
        HOST_CALL(copyfile_state_get(state, COPYFILE_STATE_STATUS_CTX, &copy.context));
    }
    if (copy.callback != nullptr) {
        HOST_CALL(copyfile_state_set(state, COPYFILE_STATE_STATUS_CB, &host_copy_report));
        HOST_CALL(copyfile_state_set(state, COPYFILE_STATE_STATUS_CTX, &copy));
    }
    int result = run();
    if (copy.callback != nullptr) {
        HOST_CALL(copyfile_state_set(state, COPYFILE_STATE_STATUS_CB, copy.callback));
        HOST_CALL(copyfile_state_set(state, COPYFILE_STATE_STATUS_CTX, copy.context));
    }
    return result;
}

static int copy_on_host(const char *from, const char *host_from, const char *to, const char *host_to,
                        copyfile_state_t state, copyfile_flags_t flags) {
    host_copy copy = {
        .from = from,
        .to = to,
        .host_from_length = from == nullptr ? 0 : strlen(host_from),
        .host_to_length = to == nullptr ? 0 : strlen(host_to),
    };
    return run_on_host(copy, state, ^{
        return copyfile(from == nullptr ? nullptr : host_from, to == nullptr ? nullptr : host_to, state, flags);
    });
}

// MARK: - copyfile

static int copy_check(const copy_end *from, copyfile_state_t state, copyfile_flags_t flags) {
    bool attributed = (flags & COPYFILE_XATTR) != 0 && darwin_node_listxattr(&from->node, from->fd, nullptr, 0) > 0;
    if (!darwin_node_ops(&from->node)->host_files) {
        int result = attributed ? COPYFILE_XATTR : 0;
        if ((flags & COPYFILE_ACL) != 0) {
            uint8_t raw[KAUTH_FILESEC_SIZE(KAUTH_ACL_MAX_ENTRIES)];
            ssize_t length = darwin_image_get_filesec(&from->node, 0, raw, sizeof(raw));
            if (length < 0) {
                return -1;
            }
            const struct kauth_filesec *fsec = (const struct kauth_filesec *)raw;
            if (length > 0 && fsec->fsec_entrycount != 0 && fsec->fsec_entrycount != KAUTH_FILESEC_NOACL) {
                result |= COPYFILE_ACL;
            }
        }
        return result;
    }
    DARWIN_HOST_BYPASS;
    char host[PATH_MAX];
    if (from->fd >= 0 ? fcntl(from->fd, F_GETPATH, host) != 0 : darwin_node_host_path(&from->node, host) != 0) {
        return -1;
    }
    int found = copyfile(host, nullptr, state, flags);
    return found > 0 && !attributed ? found & ~COPYFILE_XATTR : found;
}

// Copies a directory into a directory that exists, unless the path of the source ends with a slash.
static bool enter_target(const char *from, copy_end *to, char path[DARWIN_PATH_MAX]) {
    const char *name = strrchr(from, '/');
    name = name == nullptr ? from : name + 1;
    if (!to->node.exists || *name == '\0') {
        return true;
    }
    if (snprintf(path, DARWIN_PATH_MAX, "%s/%s", to->path, name) >= DARWIN_PATH_MAX) {
        errno = ENAMETOOLONG;
        return false;
    }
    to->path = path;
    return copy_end_refresh(to);
}

int shim_copyfile(const char *from, const char *to, copyfile_state_t state, copyfile_flags_t flags) {
    COPY_END(source, from, (flags & COPYFILE_NOFOLLOW_SRC) == 0);
    COPY_END(target, to, (flags & COPYFILE_NOFOLLOW_DST) == 0);
    bool check = (flags & COPYFILE_CHECK) != 0;
    if ((from == nullptr && state != nullptr && copyfile_state_get(state, COPYFILE_STATE_SRC_FD, &source.fd) != 0) ||
        (to == nullptr && state != nullptr && copyfile_state_get(state, COPYFILE_STATE_DST_FD, &target.fd) != 0)) {
        return -1;
    }
    darwin_attr attr = {};
    if (from != nullptr || source.fd >= 0) {
        if (!copy_end_refresh(&source)) {
            return -1;
        }
        struct stat info;
        if (copy_end_stat(&source, &info) == 0) {
            attr = darwin_attr_from(&info);
            if (from != nullptr && !darwin_cred_permits(darwin_cred_current(), &attr, R_OK, true)) {
                errno = EACCES;
                return check ? 0 : -1;
            }
        }
        if (check) {
            return copy_check(&source, state, flags);
        }
    }
    if (to != nullptr && !check) {
        if (!copy_end_refresh(&target) ||
            !(target.node.exists
                  ? darwin_node_permits(&target.node, DARWIN_ACCESS_WRITE)
                  : darwin_node_permits_create(&target.node, (flags & COPYFILE_PACK) != 0 ? S_IFREG : attr.mode))) {
            return -1;
        }
    } else if (target.fd >= 0 && !darwin_fd_writable(target.fd, "file-write-data", &target.node)) {
        return -1;
    }
    if (!uses_host_files(&source) || !uses_host_files(&target)) {
        if ((from == nullptr && source.fd < 0) || (to == nullptr && target.fd < 0)) {
            errno = EINVAL;
            return -1;
        }
        copy_job job = copy_job_start(state, flags);
        if ((flags & (COPYFILE_PACK | COPYFILE_UNPACK)) != 0) {
            return copy_packed(&source, &target, &job);
        }
        char entered[DARWIN_PATH_MAX];
        if ((flags & COPYFILE_RECURSIVE) != 0 && from != nullptr && to != nullptr && S_ISDIR(attr.mode) &&
            !enter_target(from, &target, entered)) {
            return -1;
        }
        return copy_between(&source, &target, &job);
    }
    char host_from[PATH_MAX];
    char host_to[PATH_MAX];
    if ((from != nullptr && darwin_node_host_path(&source.node, host_from) != 0) ||
        (to != nullptr && !check && darwin_node_host_path(&target.node, host_to) != 0)) {
        return -1;
    }
    int result = copy_on_host(from, host_from, to, host_to, state, flags);
    if (result != 0 || check || target.node.mount == nullptr || (to != nullptr && !copy_end_refresh(&target))) {
        return result;
    }
    return copy_claim(&target, from != nullptr || source.fd >= 0 ? &attr : nullptr, flags);
}
DARWIN_SHIM(copyfile)

int shim_fcopyfile(int from, int to, copyfile_state_t state, copyfile_flags_t flags) {
    COPY_END(source, nullptr, false);
    COPY_END(target, nullptr, false);
    source.fd = from;
    target.fd = to;
    struct stat info;
    if (!copy_end_refresh(&source) || copy_end_stat(&source, &info) != 0) {
        return -1;
    }
    if ((flags & COPYFILE_CHECK) != 0) {
        return copy_check(&source, nullptr, flags & (COPYFILE_CHECK | COPYFILE_METADATA | COPYFILE_NOFOLLOW_SRC));
    }
    if (!darwin_fd_writable(to, "file-write-data", &target.node)) {
        return -1;
    }
    if (!uses_host_files(&source) || !uses_host_files(&target)) {
        copy_job job = copy_job_start(state, flags);
        return (flags & (COPYFILE_PACK | COPYFILE_UNPACK)) != 0 ? copy_packed(&source, &target, &job)
                                                                : copy_between(&source, &target, &job);
    }
    if (run_on_host((host_copy){}, state, ^{ return fcopyfile(from, to, state, flags); }) != 0) {
        return -1;
    }
    darwin_attr attr = darwin_attr_from(&info);
    return target.node.mount != nullptr ? copy_claim(&target, &attr, flags) : 0;
}
DARWIN_SHIM(fcopyfile)

// MARK: - removefile

// What the state of a removal cannot be given, as only the host's own removefile fills it in.
typedef struct remove_record {
    struct remove_record *next;
    removefile_state_t state;
    int error;
    bool active;
    bool cancelled;
} remove_record;

static remove_record *removals;

static remove_record *removal_find_locked(removefile_state_t state) {
    remove_record *record = removals;
    while (record != nullptr && record->state != state) {
        record = record->next;
    }
    return record;
}

static int shim_removefile_state_get(removefile_state_t state, uint32_t key, void *value) {
    pthread_mutex_lock(&darwin_locks.removals);
    const remove_record *record = removal_find_locked(state);
    bool known = record != nullptr && value != nullptr;
    if (known && key == REMOVEFILE_STATE_ERRNO) {
        *(int *)value = record->error;
    } else if (known && key == REMOVEFILE_STATE_FTSENT) {
        *(void **)value = nullptr;
    } else {
        known = false;
    }
    pthread_mutex_unlock(&darwin_locks.removals);
    return known ? 0 : removefile_state_get(state, key, value);
}
DARWIN_SHIM(removefile_state_get)

static int shim_removefile_state_free(removefile_state_t state) {
    pthread_mutex_lock(&darwin_locks.removals);
    for (remove_record **link = &removals; *link != nullptr; link = &(*link)->next) {
        if ((*link)->state == state) {
            remove_record *removed = *link;
            *link = removed->next;
            runtime_free(removed);
            break;
        }
    }
    pthread_mutex_unlock(&darwin_locks.removals);
    return removefile_state_free(state);
}
DARWIN_SHIM(removefile_state_free)

static int shim_removefile_cancel(removefile_state_t state) {
    pthread_mutex_lock(&darwin_locks.removals);
    remove_record *record = removal_find_locked(state);
    bool active = record != nullptr && record->active;
    if (active) {
        record->cancelled = true;
    }
    pthread_mutex_unlock(&darwin_locks.removals);
    return active ? 0 : removefile_cancel(state);
}
DARWIN_SHIM(removefile_cancel)

typedef struct {
    removefile_flags_t flags;
    dev_t device;
    // Without a state there is none.
    remove_record *record;
    removefile_callback_t confirm, failed, removed;
    void *confirm_context, *failed_context, *removed_context;
    int error;
    bool stopped;
} remove_job;

static bool removal_stopped(remove_job *job) {
    if (job->record != nullptr && !job->stopped) {
        pthread_mutex_lock(&darwin_locks.removals);
        job->stopped = job->record->cancelled;
        pthread_mutex_unlock(&darwin_locks.removals);
        job->error = job->stopped ? ECANCELED : job->error;
    }
    return job->stopped;
}

static void removal_failed(remove_job *job, const char *path, int error) {
    if (job->record != nullptr) {
        pthread_mutex_lock(&darwin_locks.removals);
        job->record->error = error;
        pthread_mutex_unlock(&darwin_locks.removals);
    }
    if (job->failed == nullptr) {
        job->error = job->error ?: error;
        return;
    }
    if (job->failed(job->record->state, path, job->failed_context) == REMOVEFILE_STOP) {
        job->error = job->error ?: error;
        job->stopped = true;
    }
}

static void remove_entry(remove_job *job, const char *path, bool top) {
    if (removal_stopped(job)) {
        return;
    }
    struct stat info;
    if (shim_lstat(path, &info) != 0) {
        removal_failed(job, path, errno);
        return;
    }
    bool directory = S_ISDIR(info.st_mode);
    if (job->confirm != nullptr) {
        int answer = job->confirm(job->record->state, path, job->confirm_context);
        if (answer != REMOVEFILE_PROCEED) {
            job->stopped |= answer == REMOVEFILE_STOP;
            return;
        }
    }
    if (top) {
        job->device = info.st_dev;
    }
    if (directory && (job->flags & REMOVEFILE_RECURSIVE) != 0 &&
        (info.st_dev == job->device || (job->flags & REMOVEFILE_CROSS_MOUNT) != 0)) {
        DIR *listing = shim_opendir(path);
        if (listing == nullptr) {
            removal_failed(job, path, errno);
            return;
        }
        for (struct dirent *entry; !job->stopped && (entry = shim_readdir(listing)) != nullptr;) {
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
                continue;
            }
            char *child;
            size_t length = strlen(path);
            if (runtime_asprintf(&child, "%s%s%s", path, length > 0 && path[length - 1] == '/' ? "" : "/",
                                 entry->d_name) < 0) {
                removal_failed(job, path, ENOMEM);
                break;
            }
            remove_entry(job, child, false);
            runtime_free(child);
        }
        darwin_closedir(listing);
        if (removal_stopped(job)) {
            return;
        }
    }
    if (top && directory && (job->flags & REMOVEFILE_KEEP_PARENT) != 0) {
        return;
    }
    if ((directory ? shim_rmdir(path) : shim_unlink(path)) != 0) {
        removal_failed(job, path, errno);
    } else if (job->removed != nullptr &&
               job->removed(job->record->state, path, job->removed_context) == REMOVEFILE_STOP) {
        job->stopped = true;
    }
}

int shim_removefile(const char *path, removefile_state_t state, removefile_flags_t flags) {
    DARWIN_NODE(node);
    if (!darwin_node_resolve_at(AT_FDCWD, path, false, &node) || !darwin_node_permits(&node, DARWIN_ACCESS_REMOVE)) {
        return -1;
    }
    if (darwin_node_ops(&node)->host_files && state == nullptr) {
        DARWIN_HOST_BYPASS;
        char host[PATH_MAX];
        return darwin_node_host_path(&node, host) == 0 ? removefile(host, state, flags) : -1;
    }
    remove_job job = {.flags = flags};
    if (state != nullptr) {
        removefile_state_get(state, REMOVEFILE_STATE_CONFIRM_CALLBACK, &job.confirm);
        removefile_state_get(state, REMOVEFILE_STATE_CONFIRM_CONTEXT, &job.confirm_context);
        removefile_state_get(state, REMOVEFILE_STATE_ERROR_CALLBACK, &job.failed);
        removefile_state_get(state, REMOVEFILE_STATE_ERROR_CONTEXT, &job.failed_context);
        removefile_state_get(state, REMOVEFILE_STATE_STATUS_CALLBACK, &job.removed);
        removefile_state_get(state, REMOVEFILE_STATE_STATUS_CONTEXT, &job.removed_context);
        pthread_mutex_lock(&darwin_locks.removals);
        job.record = removal_find_locked(state);
        if (job.record == nullptr && (job.record = runtime_calloc(1, sizeof(*job.record))) != nullptr) {
            job.record->state = state;
            job.record->next = removals;
            removals = job.record;
        }
        if (job.record != nullptr) {
            job.record->error = 0;
            job.record->cancelled = false;
            job.record->active = true;
        }
        pthread_mutex_unlock(&darwin_locks.removals);
        if (job.record == nullptr) {
            return -1;
        }
    }
    HOST_CALL((remove_entry(&job, path, true), 0));
    if (job.record != nullptr) {
        pthread_mutex_lock(&darwin_locks.removals);
        job.record->active = false;
        pthread_mutex_unlock(&darwin_locks.removals);
    }
    return job.error == 0 ? 0 : shim_fail(job.error);
}
DARWIN_SHIM(removefile)

static int shim_removefileat(int dirfd, const char *path, removefile_state_t state, removefile_flags_t flags) {
    if (dirfd == AT_FDCWD || path[0] == '/') {
        return shim_removefile(path, state, flags);
    }
    DARWIN_NODE(directory);
    if (!darwin_fd_find(dirfd, &directory, true)) {
        return -1;
    }
    char *full;
    if (runtime_asprintf(&full, "%s/%s", directory.guest, path) < 0) {
        return -1;
    }
    int result = shim_removefile(full, state, flags);
    HOST_CALL((runtime_free(full), 0));
    return result;
}
DARWIN_SHIM(removefileat)
