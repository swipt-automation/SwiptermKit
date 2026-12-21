#include "darwin_internal.h"

#include <CommonCrypto/CommonDigest.h>
#include <copyfile.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <removefile.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zstd.h>

static const char template_root[] = "System/Library/Templates/Data/";
static const char template_state_name[] = ".swipterm-template";

static int path_error(char **error_message, const char *path, int error) {
    darwin_set_error(error_message, "%s: %s", path, strerror(error));
    return error;
}

const char *swipterm_darwin_system_digest(void) {
    return DARWIN_SYSTEM_DIGEST;
}

// MARK: - System archive

enum { BLOCK_SIZE = 512 };

typedef struct {
    ZSTD_DCtx *context;
    ZSTD_inBuffer input;
    uint8_t *buffer;
    size_t capacity;
    size_t length;
    size_t offset;
    bool done;
} archive_reader;

static int archive_fill(archive_reader *reader) {
    ZSTD_outBuffer output = {.dst = reader->buffer, .size = reader->capacity};
    size_t remaining = ZSTD_decompressStream(reader->context, &output, &reader->input);
    if (ZSTD_isError(remaining) || (remaining != 0 && output.pos == 0)) {
        return EIO;
    }
    reader->done = remaining == 0 && reader->input.pos == reader->input.size;
    reader->length = output.pos;
    reader->offset = 0;
    return 0;
}

typedef char sha256_digest[2 * CC_SHA256_DIGEST_LENGTH + 1];

static void hash_finish(CC_SHA256_CTX *hash, sha256_digest digest) {
    uint8_t bytes[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(bytes, hash);
    for (size_t index = 0; index < sizeof(bytes); ++index) {
        snprintf(digest + 2 * index, 3, "%02x", bytes[index]);
    }
}

// The builder hashes the entire uncompressed tar stream, including its two final zero blocks.
// Check it before interpreting any archive path.
static int archive_verify(archive_reader *reader) {
    CC_SHA256_CTX hash;
    CC_SHA256_Init(&hash);
    while (!reader->done) {
        int code = archive_fill(reader);
        if (code != 0) {
            return code;
        }
        CC_SHA256_Update(&hash, reader->buffer, (CC_LONG)reader->length);
    }
    sha256_digest digest;
    hash_finish(&hash, digest);
    if (strcmp(digest, DARWIN_SYSTEM_DIGEST) != 0) {
        return EBADMSG;
    }
    ZSTD_DCtx_reset(reader->context, ZSTD_reset_session_only);
    reader->input.pos = reader->length = reader->offset = 0;
    reader->done = false;
    return 0;
}

static int archive_read(archive_reader *reader, void *destination, int fd, size_t size) {
    uint8_t *output = destination;
    while (size > 0) {
        if (reader->offset == reader->length && (archive_fill(reader) != 0 || reader->length == 0)) {
            return EIO;
        }
        size_t count = reader->length - reader->offset;
        count = count < size ? count : size;
        if (output != nullptr) {
            memcpy(output, reader->buffer + reader->offset, count);
            output += count;
        } else if (fd >= 0) {
            int code = darwin_write_all(fd, reader->buffer + reader->offset, count);
            if (code != 0) {
                return code;
            }
        }
        reader->offset += count;
        size -= count;
    }
    return 0;
}

static uint64_t octal(const char *field, size_t length) {
    uint64_t value = 0;
    for (size_t index = 0; index < length && field[index] >= '0' && field[index] <= '7'; ++index) {
        value = value << 3 | (uint64_t)(field[index] - '0');
    }
    return value;
}

static size_t padded(uint64_t size) {
    return (size_t)((size + BLOCK_SIZE - 1) / BLOCK_SIZE * BLOCK_SIZE);
}

// Applies the path and linkpath records of a PAX extended header.
static void pax_records(char *records, size_t length, char **path, char **link) {
    size_t offset = 0;
    while (offset < length) {
        char *end;
        unsigned long size = strtoul(records + offset, &end, 10);
        char *key = end + 1;
        if (size == 0 || offset + size > length || *end != ' ') {
            return;
        }
        char *value = strchr(key, '=');
        if (value != nullptr && value < records + offset + size) {
            *value++ = '\0';
            records[offset + size - 1] = '\0';
            if (strcmp(key, "path") == 0) {
                free(*path);
                *path = strdup(value);
            } else if (strcmp(key, "linkpath") == 0) {
                free(*link);
                *link = strdup(value);
            }
        }
        offset += size;
    }
}

// The sidecar is sorted in tar order, with one extra entry for the system root.
static bool manifest_matches(const darwin_manifest *manifest, uint32_t index, const char *path, const char *header) {
    if (index >= manifest->count) {
        return false;
    }
    const darwin_manifest_entry *entry = &manifest->entries[index];
    const char *strings = (const char *)&manifest->entries[manifest->count];
    mode_t type = header[156] == '5' ? S_IFDIR : header[156] == '2' ? S_IFLNK : S_IFREG;
    return entry->path < manifest->strings_size && !strcmp(strings + entry->path, path) &&
           entry->uid == octal(header + 108, 8) && entry->gid == octal(header + 116, 8) &&
           entry->mode == (type | octal(header + 100, 8));
}

static int extract(archive_reader *reader, int directory, const darwin_manifest *manifest) {
    uint32_t index = 1;
    char *pax_path = nullptr;
    char *pax_link = nullptr;
    int code = 0;
    for (;;) {
        char header[BLOCK_SIZE];
        code = archive_read(reader, header, -1, sizeof(header));
        if (code != 0 || header[0] == '\0') {
            break;
        }
        uint64_t size = octal(header + 124, 12);
        char type = header[156];
        if (type == 'x' || type == 'g') {
            char *records = malloc(padded(size) + 1);
            if (records == nullptr) {
                code = ENOMEM;
                break;
            }
            code = archive_read(reader, records, -1, padded(size));
            if (code == 0 && type == 'x') {
                records[size] = '\0';
                pax_records(records, (size_t)size, &pax_path, &pax_link);
            }
            free(records);
            if (code != 0) {
                break;
            }
            continue;
        }
        char name[257] = {};
        if (header[345] != '\0') {
            snprintf(name, sizeof(name), "%.155s/%.100s", header + 345, header);
        } else {
            snprintf(name, sizeof(name), "%.100s", header);
        }
        char link[101] = {};
        memcpy(link, header + 157, 100);
        char *path = pax_path != nullptr ? pax_path : name;
        if (type == '5') {
            path[strlen(path) - 1] = '\0';
        }
        if (!manifest_matches(manifest, index++, path, header)) {
            code = EINVAL;
            break;
        }
        const char *target = pax_link != nullptr ? pax_link : link;
        mode_t mode = (mode_t)octal(header + 100, 8) & 0111 ? 0755 : 0644;
        uint64_t consumed = 0;
        switch (type) {
        case '5':
            if (mkdirat(directory, path, 0755) != 0) {
                code = errno;
            }
            break;
        case '0':
        case '\0': {
            int fd = openat(directory, path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
            if (fd < 0) {
                code = errno;
                break;
            }
            code = archive_read(reader, nullptr, fd, size);
            if (close(fd) != 0 && code == 0) {
                code = errno;
            }
            consumed = size;
            break;
        }
        case '1':
            if (linkat(directory, target, directory, path, 0) != 0) {
                code = errno;
            }
            break;
        case '2':
            if (symlinkat(target, directory, path) != 0) {
                code = errno;
            }
            break;
        default:
            code = EINVAL;
            break;
        }
        free(pax_path);
        free(pax_link);
        pax_path = nullptr;
        pax_link = nullptr;
        if (code == 0) {
            code = archive_read(reader, nullptr, -1, padded(size) - (size_t)consumed);
        }
        if (code != 0) {
            break;
        }
    }
    free(pax_path);
    free(pax_link);
    return code == 0 && index != manifest->count ? EINVAL : code;
}

static int install_archive(int directory, const char *archive_path, const darwin_manifest *manifest) {
    void *bytes;
    size_t size;
    int code = darwin_map_file(archive_path, &bytes, &size);
    if (code != 0) {
        return code;
    }
    archive_reader reader = {
        .context = ZSTD_createDCtx(),
        .input = {.src = bytes, .size = size},
        .capacity = ZSTD_DStreamOutSize(),
    };
    reader.buffer = malloc(reader.capacity);
    code = reader.context && reader.buffer ? archive_verify(&reader) : ENOMEM;
    if (code == 0) {
        code = extract(&reader, directory, manifest);
    }
    ZSTD_freeDCtx(reader.context);
    free(reader.buffer);
    munmap(bytes, size);
    return code;
}

static int install_image(int directory, const char *archive_path, char **error_message) {
    const char *slash = strrchr(archive_path, '/');
    char path[PATH_MAX];
    int prefix = slash == nullptr ? 0 : (int)(slash + 1 - archive_path);
    if (snprintf(path, sizeof(path), "%.*sdarwin-system.manifest", prefix, archive_path) >= PATH_MAX) {
        return path_error(error_message, archive_path, ENAMETOOLONG);
    }
    void *bytes;
    size_t size;
    int code = darwin_map_file(path, &bytes, &size);
    if (code != 0) {
        return path_error(error_message, path, code);
    }
    const darwin_manifest *manifest = darwin_manifest_load(bytes, size);
    if (manifest == nullptr || manifest->count == 0 || manifest->entries[0].path != 0 ||
        *(const char *)&manifest->entries[manifest->count] != '\0') {
        code = path_error(error_message, path, EINVAL);
    } else {
        code = install_archive(directory, archive_path, manifest);
        if (code == EBADMSG) {
            darwin_set_error(error_message, "%s: system image digest mismatch", archive_path);
        } else if (code != 0) {
            path_error(error_message, archive_path, code);
        } else {
            code = darwin_file_provide(directory, "manifest", bytes, size, 0644);
            if (code != 0) {
                path_error(error_message, path, code);
            }
        }
    }
    munmap(bytes, size);
    return code;
}

int darwin_remove_tree(const char *path) {
    return removefile(path, nullptr, REMOVEFILE_RECURSIVE) == 0 || errno == ENOENT ? 0 : errno;
}

static int prune(const char *parent_path) {
    DIR *directory = opendir(parent_path);
    if (directory == nullptr) {
        return errno;
    }
    int code = 0;
    struct dirent *item;
    while ((item = readdir(directory)) != nullptr) {
        const char *name = item->d_name;
        if (!strcmp(name, ".") || !strcmp(name, "..") || !strcmp(name, ".lock") || !strcmp(name, DARWIN_SYSTEM_DIGEST)) {
            continue;
        }
        char path[PATH_MAX];
        code = snprintf(path, sizeof(path), "%s/%s", parent_path, name) >= PATH_MAX ? ENAMETOOLONG
                                                                                   : darwin_remove_tree(path);
        if (code != 0) {
            break;
        }
    }
    closedir(directory);
    return code;
}

static int install_locked(const char *archive_path, const char *parent_path, char **path_out, char **error_message) {
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/%s", parent_path, DARWIN_SYSTEM_DIGEST) >= PATH_MAX) {
        return path_error(error_message, parent_path, ENAMETOOLONG);
    }
    int code = 0;
    struct stat info;
    if (lstat(path, &info) != 0) {
        if (errno != ENOENT) {
            return path_error(error_message, path, errno);
        }
        char partial[PATH_MAX];
        snprintf(partial, sizeof(partial), "%s/.install-XXXXXX", parent_path);
        if (mkdtemp(partial) == nullptr) {
            return path_error(error_message, partial, errno);
        }
        int directory = open(partial, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (directory < 0) {
            code = path_error(error_message, partial, errno);
        } else {
            code = install_image(directory, archive_path, error_message);
            close(directory);
        }
        if (code == 0 && rename(partial, path) != 0) {
            code = path_error(error_message, path, errno);
        }
        if (code != 0) {
            darwin_remove_tree(partial);
            return code;
        }
    } else if (!S_ISDIR(info.st_mode)) {
        return path_error(error_message, path, ENOTDIR);
    }
    code = prune(parent_path);
    if (code != 0) {
        return path_error(error_message, parent_path, code);
    }
    *path_out = strdup(path);
    return *path_out != nullptr ? 0 : path_error(error_message, path, ENOMEM);
}

int swipterm_darwin_system_install(const char *archive_path, const char *parent_path, char **path_out,
                                   char **error_message) {
    int code = mkpath_np(parent_path, 0755);
    if (code != 0 && code != EEXIST) {
        return path_error(error_message, parent_path, code);
    }
    char lock_path[PATH_MAX];
    if (snprintf(lock_path, sizeof(lock_path), "%s/.lock", parent_path) >= PATH_MAX) {
        return path_error(error_message, parent_path, ENAMETOOLONG);
    }
    int lock = open(lock_path, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lock < 0) {
        return path_error(error_message, lock_path, errno);
    }
    code = flock(lock, LOCK_EX) == 0 ? install_locked(archive_path, parent_path, path_out, error_message)
                                    : path_error(error_message, lock_path, errno);
    close(lock);
    return code;
}

// MARK: - Data layer

int darwin_data_lock(const char *path) {
    int code = mkpath_np(path, 0755);
    if (code != 0 && code != EEXIST) {
        errno = code;
        return -1;
    }
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) != 0) {
        code = errno;
        close(fd);
        errno = code;
        return -1;
    }
    return fd;
}

// Both the manifest and the installed template state are sorted by path. Advance the previous
// state alongside the manifest so that an upgrade only replaces unmodified files.
typedef struct {
    FILE *file;
    char *line;
    size_t capacity;
    const char *path;
} template_state;

static const char *state_find(template_state *state, const char *relative) {
    if (state->file == nullptr) {
        return nullptr;
    }
    while (state->path == nullptr || strcmp(state->path, relative) < 0) {
        ssize_t length = getline(&state->line, &state->capacity, state->file);
        if (length < 0) {
            return nullptr;
        }
        if (length <= (ssize_t)sizeof(sha256_digest) || state->line[sizeof(sha256_digest) - 1] != ' ') {
            state->path = nullptr;
            continue;
        }
        if (state->line[length - 1] == '\n') {
            state->line[length - 1] = '\0';
        }
        state->line[sizeof(sha256_digest) - 1] = '\0';
        state->path = state->line + sizeof(sha256_digest);
    }
    return !strcmp(state->path, relative) ? state->line : nullptr;
}

static int node_digest(const char *path, mode_t mode, sha256_digest digest) {
    struct stat info;
    if (lstat(path, &info) != 0) {
        return errno;
    }
    if ((info.st_mode & S_IFMT) != (mode & S_IFMT)) {
        return EEXIST;
    }
    CC_SHA256_CTX context;
    CC_SHA256_Init(&context);
    if (S_ISLNK(info.st_mode)) {
        char target[PATH_MAX];
        ssize_t length = readlink(path, target, sizeof(target));
        if (length < 0) {
            return errno;
        }
        CC_SHA256_Update(&context, target, (CC_LONG)length);
    } else {
        int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) {
            return errno;
        }
        uint8_t buffer[16384];
        ssize_t length;
        while ((length = read(fd, buffer, sizeof(buffer))) > 0) {
            CC_SHA256_Update(&context, buffer, (CC_LONG)length);
        }
        int error = length < 0 ? errno : 0;
        close(fd);
        if (error != 0) {
            return error;
        }
    }
    hash_finish(&context, digest);
    return 0;
}

static int copy_link(const char *source, int directory, const char *name) {
    char target[PATH_MAX];
    ssize_t length = readlink(source, target, sizeof(target) - 1);
    if (length < 0) {
        return errno;
    }
    target[length] = '\0';
    return symlinkat(target, directory, name) == 0 ? 0 : errno;
}

static int install_node(darwin_container *container, const darwin_manifest_entry *entry, const char *from,
                        const char *relative) {
    int data = container->data_lock;
    char temporary[32];
    snprintf(temporary, sizeof(temporary), ".swipterm-%08x%08x", arc4random(), arc4random());
    if (S_ISLNK(entry->mode)) {
        int code = copy_link(from, data, temporary);
        if (code != 0) {
            return code;
        }
    } else {
        char path[PATH_MAX];
        if (snprintf(path, sizeof(path), "%s/%s", container->data_path, temporary) >= PATH_MAX) {
            return ENAMETOOLONG;
        }
        if (copyfile(from, path, nullptr, COPYFILE_DATA | COPYFILE_EXCL) != 0) {
            return errno;
        }
    }
    int code = swipterm_darwin_data_set_attributes(container->data_path, temporary, entry->uid, entry->gid,
                                                   entry->mode & ALLPERMS);
    if (code == 0 && renameat(data, temporary, data, relative) != 0) {
        code = errno;
    }
    if (code != 0) {
        unlinkat(data, temporary, 0);
    }
    return code;
}

static int merge_entry(darwin_container *container, const darwin_manifest_entry *entry, const char *path,
                       template_state *previous, FILE *next) {
    const char *relative = path + sizeof(template_root) - 1;
    if (S_ISDIR(entry->mode)) {
        struct stat info;
        if (fstatat(container->data_lock, relative, &info, AT_SYMLINK_NOFOLLOW) == 0) {
            return S_ISDIR(info.st_mode) ? 0 : ENOTDIR;
        }
        if (errno != ENOENT || mkdirat(container->data_lock, relative, 0755) != 0) {
            return errno;
        }
        return swipterm_darwin_data_set_attributes(container->data_path, relative, entry->uid, entry->gid,
                                                   entry->mode & ALLPERMS);
    }
    char from[PATH_MAX];
    char to[PATH_MAX];
    if (snprintf(from, sizeof(from), "%s/%s", container->system_path, path) >= PATH_MAX ||
        snprintf(to, sizeof(to), "%s/%s", container->data_path, relative) >= PATH_MAX) {
        return ENAMETOOLONG;
    }
    sha256_digest wanted;
    int code = node_digest(from, entry->mode, wanted);
    if (code != 0) {
        return code;
    }
    const char *record = state_find(previous, relative);
    sha256_digest current;
    int found = node_digest(to, entry->mode, current);
    if (found == 0 && !strcmp(current, wanted)) {
        record = wanted;
    } else if ((found == ENOENT && record == nullptr) ||
               (found == 0 && record != nullptr && !strcmp(current, record))) {
        code = install_node(container, entry, from, relative);
        if (code != 0) {
            return code;
        }
        record = wanted;
    } else if (found != 0 && found != ENOENT && found != EEXIST) {
        return found;
    }
    if (record != nullptr && fprintf(next, "%s %s\n", record, relative) < 0) {
        return errno;
    }
    return 0;
}

static int data_prepare(darwin_container *container, char **error_message) {
    int data = container->data_lock;
    template_state previous = {};
    int fd = openat(data, template_state_name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd >= 0) {
        previous.file = fdopen(fd, "r");
        if (previous.file == nullptr) {
            int code = errno;
            close(fd);
            return path_error(error_message, template_state_name, code);
        }
    } else if (errno != ENOENT) {
        return path_error(error_message, template_state_name, errno);
    }
    char temporary[] = ".swipterm-template.XXXXXX";
    fd = mkostempsat_np(data, temporary, 0, O_CLOEXEC);
    FILE *next = fd < 0 ? nullptr : fdopen(fd, "w");
    int code = next == nullptr ? errno : 0;
    const char *failed = template_state_name;
    const darwin_manifest *manifest = container->vfs.manifest;
    const char *strings = (const char *)&manifest->entries[manifest->count];
    for (uint32_t i = 0; code == 0 && i < manifest->count; ++i) {
        const darwin_manifest_entry *entry = &manifest->entries[i];
        const char *path = strings + entry->path;
        if (strncmp(path, template_root, sizeof(template_root) - 1) == 0) {
            code = merge_entry(container, entry, path, &previous, next);
            if (code != 0) {
                failed = path;
            }
        }
    }
    if (previous.file != nullptr) {
        if (code == 0 && ferror(previous.file)) {
            code = EIO;
        }
        fclose(previous.file);
    }
    free(previous.line);
    if (next != nullptr) {
        if (fclose(next) != 0 && code == 0) {
            code = errno;
        }
    } else if (fd >= 0) {
        close(fd);
    }
    if (code == 0 && renameat(data, temporary, data, template_state_name) != 0) {
        code = errno;
    }
    if (code != 0) {
        if (fd >= 0) {
            unlinkat(data, temporary, 0);
        }
        return path_error(error_message, failed, code);
    }
    return 0;
}

// MARK: - Users

static int sudoers_nopasswd(darwin_container *container, const char *name) {
    char relative[PATH_MAX];
    char rule[NAME_MAX + 32];
    snprintf(relative, sizeof(relative), "private/etc/sudoers.d/%s", name);
    int length = snprintf(rule, sizeof(rule), "%s\tALL = (ALL) NOPASSWD: ALL\n", name);
    int code = darwin_file_provide(container->data_lock, relative, rule, (size_t)length, 0600);
    if (code != 0) {
        return code;
    }
    return swipterm_darwin_data_set_attributes(container->data_path, relative, 0, 0, 0440);
}

int swipterm_darwin_data_create_home(const char *data_path, const char *path, uid_t uid, gid_t gid,
                                     char **error_message) {
    char full[PATH_MAX];
    if (snprintf(full, sizeof(full), "%s/%s", data_path, path) >= PATH_MAX) {
        return path_error(error_message, path, ENAMETOOLONG);
    }
    if (mkdir(full, 0750) != 0 && errno != EEXIST) {
        return path_error(error_message, full, errno);
    }
    int code = swipterm_darwin_data_set_attributes(data_path, path, uid, gid, 0750);
    return code == 0 ? 0 : path_error(error_message, full, code);
}

int swipterm_darwin_data_create_user(const char *system_path, const char *data_path, const char *name,
                                     const char *real_name, uid_t uid, gid_t primary_gid, const char *home,
                                     const char *shell, const char *password, bool administrator, char **error_message) {
    if (name[0] == '\0' || name[0] == '.' || strchr(name, '/') != nullptr || strlen(name) > NAME_MAX - 6) {
        darwin_set_error(error_message, "%s: invalid user name", name);
        return EINVAL;
    }
    darwin_container container = {
        .system_path = system_path,
        .data_path = data_path,
        .data_lock = darwin_data_lock(data_path),
    };
    if (container.data_lock < 0) {
        return path_error(error_message, data_path, errno);
    }
    int code = darwin_mounts_init(&container);
    if (code != 0) {
        path_error(error_message, system_path, code);
    } else if ((code = data_prepare(&container, error_message)) == 0) {
        code = darwin_users_add(data_path, name, real_name, uid, primary_gid, home, shell, password, administrator);
        if (code == 0 && administrator && password == nullptr) {
            code = sudoers_nopasswd(&container, name);
        }
        if (code != 0) {
            path_error(error_message, name, code);
        }
    }
    darwin_mounts_free(&container);
    close(container.data_lock);
    return code;
}

// MARK: - Container layers

static int mount_devices(darwin_container *container, int root) {
    if (symlinkat("fd/0", root, "dev/stdin") != 0 || symlinkat("fd/1", root, "dev/stdout") != 0 ||
        symlinkat("fd/2", root, "dev/stderr") != 0) {
        return errno;
    }
    if (mkdirat(container->run_lock, "fd", 0555) != 0) {
        return errno;
    }
    char directory[PATH_MAX];
    if (snprintf(directory, sizeof(directory), "%s/fd", container->run_path) >= PATH_MAX) {
        return ENAMETOOLONG;
    }
    darwin_mount_options fd_options = {
        .flags = MNT_NOSUID | MNT_IGNORE_OWNERSHIP,
        .metadata = DARWIN_METADATA_NONE,
        .fd_directory = DARWIN_FD_DIR_PROCESS,
    };
    int code = darwin_mount_add(container, directory, "/dev/fd", &fd_options);
    if (code != 0) {
        return code;
    }
    static const char *const paths[] = {
        "/dev/null", "/dev/ptmx", "/dev/random", "/dev/tty", "/dev/urandom", "/dev/zero",
    };
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); ++i) {
        const char *path = paths[i];
        darwin_mount_options options = {
            .flags = MNT_NOSUID,
            .metadata = DARWIN_METADATA_NONE,
        };
        if (strcmp(path, "/dev/tty") == 0) {
            options.flags |= MNT_IGNORE_OWNERSHIP;
        }
        code = darwin_mount_add(container, path, path, &options);
        if (code != 0) {
            return code;
        }
    }
    return 0;
}

static int mount_root(darwin_container *container, int root, const char *root_path) {
    darwin_mount_options root_options = {
        .flags = MNT_RDONLY,
        .metadata = DARWIN_METADATA_MANIFEST,
        .mount_points = true,
    };
    int code = darwin_mount_add(container, root_path, "/", &root_options);
    if (code != 0) {
        return code;
    }
    const darwin_manifest *manifest = container->vfs.manifest;
    const char *strings = (const char *)&manifest->entries[manifest->count];
    for (uint32_t i = 0; i < manifest->count; ++i) {
        const darwin_manifest_entry *entry = &manifest->entries[i];
        const char *name = strings + entry->path;
        if (*name == '\0' || strchr(name, '/') != nullptr) {
            continue;
        }
        char host[PATH_MAX];
        if (snprintf(host, sizeof(host), "%s/%s", container->system_path, name) >= PATH_MAX) {
            return ENAMETOOLONG;
        }
        if (S_ISLNK(entry->mode)) {
            code = copy_link(host, root, name);
        } else if (mkdirat(root, name, 0755) != 0) {
            return errno;
        } else if (strcmp(name, "dev") == 0) {
            code = mount_devices(container, root);
        } else {
            char guest[PATH_MAX];
            snprintf(guest, sizeof(guest), "/%s", name);
            darwin_mount_options options = {
                .flags = MNT_RDONLY,
                .metadata = DARWIN_METADATA_MANIFEST,
                .manifest_prefix = name,
                .root_volume = true,
            };
            code = darwin_mount_add(container, host, guest, &options);
        }
        if (code != 0) {
            return code;
        }
    }
    return 0;
}

static int mount_firmlinks(darwin_container *container) {
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/usr/share/firmlinks", container->system_path) >= PATH_MAX) {
        return ENAMETOOLONG;
    }
    FILE *file = fopen(path, "re");
    if (file == nullptr) {
        return errno;
    }
    darwin_mount_options options = {
        .metadata = DARWIN_METADATA_XATTR,
        .owner = DARWIN_DATA_OWNER,
        .group = DARWIN_DATA_GROUP,
    };
    int code = 0;
    char *line = nullptr;
    size_t capacity = 0;
    while (code == 0 && getline(&line, &capacity, file) > 0) {
        char *relative = strchr(line, '\t');
        if (line[0] != '/' || relative == nullptr) {
            code = EINVAL;
            break;
        }
        *relative++ = '\0';
        relative[strcspn(relative, "\n")] = '\0';
        if (snprintf(path, sizeof(path), "%s/%s", container->data_path, relative) >= PATH_MAX) {
            code = ENAMETOOLONG;
            break;
        }
        code = darwin_mount_add(container, path, line, &options);
    }
    if (code == 0 && ferror(file)) {
        code = EIO;
    }
    free(line);
    fclose(file);
    return code;
}

static int mount_identity(darwin_container *container) {
    static const char *const names[] = {"SystemVersion.plist", "SystemVersionCompat.plist"};
    if (mkdirat(container->run_lock, "identity", 0700) != 0) {
        return errno;
    }
    int directory = openat(container->run_lock, "identity", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (directory < 0) {
        return errno;
    }
    darwin_mount_options options = {
        .flags = MNT_RDONLY,
        .metadata = DARWIN_METADATA_NONE,
        .root_volume = true,
    };
    int code = 0;
    for (size_t i = 0; code == 0 && i < sizeof(names) / sizeof(names[0]); ++i) {
        char host[PATH_MAX];
        char guest[PATH_MAX];
        if (snprintf(host, sizeof(host), "%s/identity/%s", container->run_path, names[i]) >= PATH_MAX) {
            code = ENAMETOOLONG;
            break;
        }
        snprintf(guest, sizeof(guest), "/System/Library/CoreServices/%s", names[i]);
        const char *content = darwin_identity_system_version(i != 0);
        code = darwin_file_provide(directory, names[i], content, strlen(content), 0644);
        if (code == 0) {
            code = darwin_mount_add(container, host, guest, &options);
        }
    }
    close(directory);
    return code;
}

int darwin_system_mount(darwin_container *container, char **error_message) {
    int code = data_prepare(container, error_message);
    if (code != 0) {
        return code;
    }
    char root_path[PATH_MAX];
    if (snprintf(root_path, sizeof(root_path), "%s/root", container->run_path) >= PATH_MAX) {
        return path_error(error_message, container->run_path, ENAMETOOLONG);
    }
    if (mkdirat(container->run_lock, "root", 0755) != 0) {
        return path_error(error_message, root_path, errno);
    }
    int root = openat(container->run_lock, "root", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (root < 0) {
        return path_error(error_message, root_path, errno);
    }
    code = mount_root(container, root, root_path);
    close(root);
    if (code != 0) {
        return path_error(error_message, root_path, code);
    }
    code = mount_firmlinks(container);
    if (code != 0) {
        return path_error(error_message, "firmlinks", code);
    }
    code = mount_identity(container);
    if (code != 0) {
        return path_error(error_message, "identity", code);
    }
    code = darwin_mounts_publish(container);
    return code == 0 ? 0 : path_error(error_message, "mounts", code);
}
