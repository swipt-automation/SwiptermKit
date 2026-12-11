// The embedded system image: a zstd-compressed tar archive written by internal/cmd/build_darwin_system, installed once
// per version in a directory shared by every container.

#include "darwin_internal.h"

#include <CommonCrypto/CommonDigest.h>
#include <copyfile.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <removefile.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zstd.h>

extern const uint8_t swipterm_darwin_system_archive[];
extern const uint8_t swipterm_darwin_system_archive_end[];
extern const char swipterm_darwin_system_digest_string[];
extern const uint8_t swipterm_darwin_system_manifest[];
extern const uint8_t swipterm_darwin_system_manifest_end[];

static const char template_root[] = "System/Library/Templates/Data";
static const char firmlinks_path[] = "usr/share/firmlinks";

enum : size_t {
    BLOCK_SIZE = 512,
    MANIFEST_HEADER_SIZE = 16,
    MANIFEST_ENTRY_SIZE = 20,
    MANIFEST_FLAG_COMMAND = 1,
};

static pthread_mutex_t install_lock = PTHREAD_MUTEX_INITIALIZER;

const char *swipterm_darwin_system_digest(void) {
    return swipterm_darwin_system_digest_string;
}

typedef struct {
    ZSTD_DCtx *context;
    ZSTD_inBuffer input;
    uint8_t *buffer;
    size_t capacity;
    size_t length;
    size_t offset;
    bool ended;
} archive_reader;

static int fail(char **error_message, int code, const char *format, ...) __attribute__((format(printf, 3, 4)));

static int fail(char **error_message, int code, const char *format, ...) {
    if (error_message != nullptr) {
        va_list arguments;
        va_start(arguments, format);
        free(*error_message);
        if (vasprintf(error_message, format, arguments) < 0) {
            *error_message = nullptr;
        }
        va_end(arguments);
    }
    return code;
}

// Reads `size` bytes of the archive into `destination`, or skips them when it is null.
static int archive_read(archive_reader *reader, void *destination, size_t size, char **error_message) {
    uint8_t *output = destination;
    while (size > 0) {
        if (reader->offset == reader->length) {
            if (reader->ended) {
                return fail(error_message, EIO, "embedded system image: truncated archive");
            }
            ZSTD_outBuffer buffer = {.dst = reader->buffer, .size = reader->capacity, .pos = 0};
            size_t result = ZSTD_decompressStream(reader->context, &buffer, &reader->input);
            if (ZSTD_isError(result)) {
                return fail(error_message, EIO, "embedded system image: %s", ZSTD_getErrorName(result));
            }
            reader->ended = result == 0 && reader->input.pos == reader->input.size;
            reader->length = buffer.pos;
            reader->offset = 0;
            continue;
        }
        size_t count = reader->length - reader->offset;
        count = count < size ? count : size;
        if (output != nullptr) {
            memcpy(output, reader->buffer + reader->offset, count);
            output += count;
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

static int write_file(archive_reader *reader, int directory, const char *path, mode_t mode, uint64_t size,
                      char **error_message) {
    int fd = openat(directory, path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
    if (fd < 0) {
        return fail(error_message, errno, "%s: %s", path, strerror(errno));
    }
    uint8_t chunk[65536];
    int code = 0;
    while (code == 0 && size > 0) {
        size_t count = size < sizeof(chunk) ? (size_t)size : sizeof(chunk);
        code = archive_read(reader, chunk, count, error_message);
        for (size_t written = 0; code == 0 && written < count;) {
            ssize_t result = write(fd, chunk + written, count - written);
            if (result < 0 && errno != EINTR) {
                code = fail(error_message, errno, "%s: %s", path, strerror(errno));
            } else if (result > 0) {
                written += (size_t)result;
            }
        }
        size -= count;
    }
    close(fd);
    return code;
}

// Host permissions only keep files readable and executables executable: the manifest provides the guest's view.
static int extract(int directory, char **error_message) {
    archive_reader reader = {
        .context = ZSTD_createDCtx(),
        .input = {
            .src = swipterm_darwin_system_archive,
            .size = (size_t)(swipterm_darwin_system_archive_end - swipterm_darwin_system_archive),
        },
        .capacity = ZSTD_DStreamOutSize(),
    };
    reader.buffer = malloc(reader.capacity);
    if (reader.context == nullptr || reader.buffer == nullptr) {
        ZSTD_freeDCtx(reader.context);
        free(reader.buffer);
        return fail(error_message, ENOMEM, "embedded system image: %s", strerror(ENOMEM));
    }
    char *pax_path = nullptr;
    char *pax_link = nullptr;
    int code = 0;
    for (;;) {
        char header[BLOCK_SIZE];
        code = archive_read(&reader, header, sizeof(header), error_message);
        if (code != 0 || header[0] == '\0') {
            break;
        }
        uint64_t size = octal(header + 124, 12);
        char type = header[156];
        if (type == 'x' || type == 'g') {
            char *records = malloc(padded(size) + 1);
            if (records == nullptr) {
                code = fail(error_message, ENOMEM, "embedded system image: %s", strerror(ENOMEM));
                break;
            }
            code = archive_read(&reader, records, padded(size), error_message);
            if (code == 0 && type == 'x') {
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
        const char *path = pax_path != nullptr ? pax_path : name;
        const char *target = pax_link != nullptr ? pax_link : link;
        mode_t mode = (mode_t)octal(header + 100, 8) & 0111 ? 0755 : 0644;
        uint64_t consumed = 0;
        switch (type) {
        case '5': {
            size_t length = strlen(path);
            char *directory_path = strndup(path, length > 0 && path[length - 1] == '/' ? length - 1 : length);
            if (directory_path == nullptr || (mkdirat(directory, directory_path, 0755) != 0 && errno != EEXIST)) {
                code = fail(error_message, directory_path != nullptr ? errno : ENOMEM, "%s: %s", path, strerror(errno));
            }
            free(directory_path);
            break;
        }
        case '0':
        case '\0':
            code = write_file(&reader, directory, path, mode, size, error_message);
            consumed = size;
            break;
        case '1':
            if (linkat(directory, target, directory, path, 0) != 0) {
                code = fail(error_message, errno, "%s: %s", path, strerror(errno));
            }
            break;
        case '2':
            if (symlinkat(target, directory, path) != 0) {
                code = fail(error_message, errno, "%s: %s", path, strerror(errno));
            }
            break;
        default:
            code = fail(error_message, EINVAL, "%s: unsupported archive entry type %c", path, type);
            break;
        }
        free(pax_path);
        free(pax_link);
        pax_path = nullptr;
        pax_link = nullptr;
        if (code == 0) {
            code = archive_read(&reader, nullptr, padded(size) - (size_t)consumed, error_message);
        }
        if (code != 0) {
            break;
        }
    }
    free(pax_path);
    free(pax_link);
    ZSTD_freeDCtx(reader.context);
    free(reader.buffer);
    return code;
}

static int remove_tree(const char *path) {
    removefile_state_t state = removefile_state_alloc();
    int result = removefile(path, state, REMOVEFILE_RECURSIVE);
    int error = errno;
    removefile_state_free(state);
    return result == 0 || error == ENOENT ? 0 : error;
}

// Removes every entry of `parent_path` except the installed system.
static void prune(const char *parent_path, const char *digest) {
    DIR *directory = opendir(parent_path);
    if (directory == nullptr) {
        return;
    }
    struct dirent *item;
    while ((item = readdir(directory)) != nullptr) {
        if (strcmp(item->d_name, ".") == 0 || strcmp(item->d_name, "..") == 0 || strcmp(item->d_name, digest) == 0) {
            continue;
        }
        char *path;
        if (asprintf(&path, "%s/%s", parent_path, item->d_name) >= 0) {
            remove_tree(path);
            free(path);
        }
    }
    closedir(directory);
}

int swipterm_darwin_system_install(const char *parent_path, char **path_out, char **error_message) {
    const char *digest = swipterm_darwin_system_digest();
    char *path = nullptr;
    char *partial = nullptr;
    if (asprintf(&path, "%s/%s", parent_path, digest) < 0 ||
        asprintf(&partial, "%s/.%s.partial", parent_path, digest) < 0) {
        free(path);
        return fail(error_message, ENOMEM, "%s", strerror(ENOMEM));
    }
    pthread_mutex_lock(&install_lock);
    int code = 0;
    struct stat info;
    if (stat(path, &info) != 0) {
        if (mkdir(parent_path, 0755) != 0 && errno != EEXIST) {
            code = fail(error_message, errno, "%s: %s", parent_path, strerror(errno));
        }
        if (code == 0) {
            code = remove_tree(partial);
            if (code != 0) {
                fail(error_message, code, "%s: %s", partial, strerror(code));
            }
        }
        if (code == 0 && mkdir(partial, 0755) != 0) {
            code = fail(error_message, errno, "%s: %s", partial, strerror(errno));
        }
        if (code == 0) {
            int directory = open(partial, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (directory < 0) {
                code = fail(error_message, errno, "%s: %s", partial, strerror(errno));
            } else {
                code = extract(directory, error_message);
                close(directory);
            }
        }
        if (code == 0 && rename(partial, path) != 0) {
            code = fail(error_message, errno, "%s: %s", path, strerror(errno));
        }
    }
    if (code == 0) {
        prune(parent_path, digest);
        *path_out = path;
        path = nullptr;
    }
    pthread_mutex_unlock(&install_lock);
    free(path);
    free(partial);
    return code;
}

// MARK: - Data layer

typedef struct {
    const char *path;
    uint32_t uid;
    uint32_t gid;
    uint32_t mode;
    uint32_t flags;
} manifest_entry;

static uint32_t manifest_word(const uint8_t *data) {
    return (uint32_t)data[0] | (uint32_t)data[1] << 8 | (uint32_t)data[2] << 16 | (uint32_t)data[3] << 24;
}

static size_t manifest_count(void) {
    return manifest_word(swipterm_darwin_system_manifest + 8);
}

static manifest_entry manifest_get(size_t index) {
    size_t count = manifest_count();
    const uint8_t *entry = swipterm_darwin_system_manifest + MANIFEST_HEADER_SIZE + index * MANIFEST_ENTRY_SIZE;
    const char *strings =
        (const char *)swipterm_darwin_system_manifest + MANIFEST_HEADER_SIZE + count * MANIFEST_ENTRY_SIZE;
    return (manifest_entry){
        .path = strings + manifest_word(entry),
        .uid = manifest_word(entry + 4),
        .gid = manifest_word(entry + 8),
        .mode = manifest_word(entry + 12),
        .flags = manifest_word(entry + 16),
    };
}

static int copy_node(const char *from, const char *to, const manifest_entry *entry, char **error_message) {
    switch (entry->mode & S_IFMT) {
    case S_IFDIR: {
        struct stat info;
        if (mkdir(to, 0755) != 0 && (errno != EEXIST || lstat(to, &info) != 0 || !S_ISDIR(info.st_mode))) {
            return fail(error_message, errno, "%s: %s", to, strerror(errno));
        }
        return 0;
    }
    case S_IFLNK: {
        char target[PATH_MAX];
        ssize_t length = readlink(from, target, sizeof(target) - 1);
        if (length < 0) {
            return fail(error_message, errno, "%s: %s", from, strerror(errno));
        }
        target[length] = '\0';
        if ((unlink(to) != 0 && errno != ENOENT) || symlink(target, to) != 0) {
            return fail(error_message, errno, "%s: %s", to, strerror(errno));
        }
        return 0;
    }
    default:
        if ((unlink(to) != 0 && errno != ENOENT) || copyfile(from, to, nullptr, COPYFILE_DATA) != 0 ||
            chmod(to, entry->mode & 0111 ? 0755 : 0644) != 0) {
            return fail(error_message, errno, "%s: %s", to, strerror(errno));
        }
        return 0;
    }
}

// MARK: - Data layer template

// Records, for every file the data template installed, the digest of the template version it installed, so that an
// update replaces only the files nobody changed since.
static const char template_state_name[] = ".swipterm-template";

typedef uint8_t template_digest[CC_SHA256_DIGEST_LENGTH];

typedef struct {
    char *path;
    template_digest digest;
} template_record;

typedef struct {
    template_record *records;
    size_t count;
} template_state;

static void state_add(template_state *state, const char *path, const template_digest digest) {
    state->records = realloc(state->records, (state->count + 1) * sizeof(*state->records));
    template_record *record = &state->records[state->count++];
    record->path = strdup(path);
    memcpy(record->digest, digest, sizeof(template_digest));
}

static void state_free(template_state *state) {
    for (size_t index = 0; index < state->count; ++index) {
        free(state->records[index].path);
    }
    free(state->records);
}

static void state_read(int data, template_state *state) {
    int fd = openat(data, template_state_name, O_RDONLY | O_CLOEXEC);
    FILE *file = fd < 0 ? nullptr : fdopen(fd, "r");
    if (file == nullptr) {
        if (fd >= 0) {
            close(fd);
        }
        return;
    }
    char *line = nullptr;
    size_t capacity = 0;
    ssize_t length;
    while ((length = getline(&line, &capacity, file)) > (ssize_t)(2 * sizeof(template_digest) + 1)) {
        line[length - 1] = line[length - 1] == '\n' ? '\0' : line[length - 1];
        template_digest digest;
        bool valid = line[2 * sizeof(template_digest)] == ' ';
        for (size_t index = 0; valid && index < sizeof(template_digest); ++index) {
            unsigned value;
            valid = sscanf(line + 2 * index, "%2x", &value) == 1;
            digest[index] = (uint8_t)value;
        }
        if (valid) {
            state_add(state, line + 2 * sizeof(template_digest) + 1, digest);
        }
    }
    free(line);
    fclose(file);
}

static int state_write(int data, const template_state *state) {
    char partial[sizeof(template_state_name) + 8];
    snprintf(partial, sizeof(partial), "%s.new", template_state_name);
    int fd = openat(data, partial, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    FILE *file = fd < 0 ? nullptr : fdopen(fd, "w");
    if (file == nullptr) {
        int error = errno;
        if (fd >= 0) {
            close(fd);
        }
        return error;
    }
    for (size_t index = 0; index < state->count; ++index) {
        for (size_t byte = 0; byte < sizeof(template_digest); ++byte) {
            fprintf(file, "%02x", state->records[index].digest[byte]);
        }
        fprintf(file, " %s\n", state->records[index].path);
    }
    if (fclose(file) != 0 || renameat(data, partial, data, template_state_name) != 0) {
        return errno;
    }
    return 0;
}

static const template_record *state_find(const template_state *state, const char *path) {
    for (size_t index = 0; index < state->count; ++index) {
        if (strcmp(state->records[index].path, path) == 0) {
            return &state->records[index];
        }
    }
    return nullptr;
}

// The digest of the regular file or symbolic link at `path` of the kind `mode`. Returns 0, ENOENT when nothing is
// there, or another errno value when it cannot be read or is of another kind.
static int node_digest(const char *path, mode_t mode, template_digest digest) {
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
    CC_SHA256_Final(digest, &context);
    return 0;
}

int swipterm_darwin_data_prepare(const char *system_path, const char *data_path, char **error_message) {
    int made = mkpath_np(data_path, 0755);
    if (made != 0 && made != EEXIST) {
        return fail(error_message, made, "%s: %s", data_path, strerror(made));
    }
    int data = open(data_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (data < 0) {
        return fail(error_message, errno, "%s: %s", data_path, strerror(errno));
    }
    template_state previous = {};
    template_state next = {};
    state_read(data, &previous);
    size_t prefix = strlen(template_root);
    int code = 0;
    for (size_t index = 0, count = manifest_count(); index < count && code == 0; ++index) {
        manifest_entry entry = manifest_get(index);
        if (strncmp(entry.path, template_root, prefix) != 0 || entry.path[prefix] != '/' ||
            entry.flags & MANIFEST_FLAG_COMMAND) {
            continue;
        }
        const char *relative = entry.path + prefix + 1;
        char from[PATH_MAX];
        char to[PATH_MAX];
        snprintf(from, sizeof(from), "%s/%s", system_path, entry.path);
        snprintf(to, sizeof(to), "%s/%s", data_path, relative);
        bool install;
        template_digest wanted;
        const template_record *record = nullptr;
        if (S_ISDIR(entry.mode)) {
            struct stat info;
            install = lstat(to, &info) != 0 && errno == ENOENT;
        } else {
            code = node_digest(from, entry.mode, wanted);
            if (code != 0) {
                fail(error_message, code, "%s: %s", from, strerror(code));
                break;
            }
            record = state_find(&previous, relative);
            template_digest current;
            int found = node_digest(to, entry.mode, current);
            bool unchanged = found == 0 && memcmp(current, wanted, sizeof(wanted)) == 0;
            install = (found == ENOENT && record == nullptr) ||
                      (found == 0 && !unchanged && record != nullptr && memcmp(current, record->digest, sizeof(current)) == 0);
            if (install || unchanged) {
                state_add(&next, relative, wanted);
            } else if (record != nullptr) {
                state_add(&next, relative, record->digest);
            }
        }
        if (install) {
            code = copy_node(from, to, &entry, error_message);
            if (code == 0) {
                code = swipterm_darwin_data_set_attributes(data_path, relative, entry.uid, entry.gid,
                                                           entry.mode & 07777);
                if (code != 0) {
                    fail(error_message, code, "%s: %s", to, strerror(code));
                }
            }
        }
    }
    if (code == 0) {
        code = state_write(data, &next);
        if (code != 0) {
            fail(error_message, code, "%s/%s: %s", data_path, template_state_name, strerror(code));
        }
    }
    state_free(&previous);
    state_free(&next);
    close(data);
    return code;
}

// MARK: - Users

static int sudoers_nopasswd(const char *data_path, const char *name, char **error_message) {
    char relative[PATH_MAX];
    char path[PATH_MAX];
    snprintf(relative, sizeof(relative), "private/etc/sudoers.d/%s", name);
    snprintf(path, sizeof(path), "%s/%s", data_path, relative);
    FILE *file = fopen(path, "wxe");
    if (file == nullptr) {
        return fail(error_message, errno, "%s: %s", path, strerror(errno));
    }
    fprintf(file, "%s\tALL = (ALL) NOPASSWD: ALL\n", name);
    if (fclose(file) != 0) {
        return fail(error_message, errno, "%s: %s", path, strerror(errno));
    }
    int code = swipterm_darwin_data_set_attributes(data_path, relative, 0, 0, 0440);
    return code == 0 ? 0 : fail(error_message, code, "%s: %s", path, strerror(code));
}

int swipterm_darwin_data_create_home(const char *data_path, const char *path, uid_t uid, gid_t gid,
                                     char **error_message) {
    char full[PATH_MAX];
    snprintf(full, sizeof(full), "%s/%s", data_path, path);
    if (mkdir(full, 0750) != 0 && errno != EEXIST) {
        return fail(error_message, errno, "%s: %s", full, strerror(errno));
    }
    int code = swipterm_darwin_data_set_attributes(data_path, path, uid, gid, 0750);
    return code == 0 ? 0 : fail(error_message, code, "%s: %s", full, strerror(code));
}

int swipterm_darwin_data_create_user(const char *data_path, const char *name, const char *real_name, uid_t uid,
                                     gid_t primary_gid, const char *home, const char *shell, const char *password,
                                     bool administrator, char **error_message) {
    if (name[0] == '\0' || name[0] == '.' || strchr(name, '/') != nullptr || strlen(name) > NAME_MAX - 6) {
        return fail(error_message, EINVAL, "%s: invalid user name", name);
    }
    int code = darwin_users_add(data_path, name, real_name, uid, primary_gid, home, shell, password, administrator);
    if (code != 0) {
        return fail(error_message, code, "%s: %s", name, strerror(code));
    }
    if (administrator && password == nullptr) {
        code = sudoers_nopasswd(data_path, name, error_message);
    }
    return code;
}

// MARK: - Container layers

static const darwin_manifest *system_manifest;

static void system_manifest_load(void) {
    system_manifest = darwin_manifest_load(swipterm_darwin_system_manifest,
                                           (size_t)(swipterm_darwin_system_manifest_end - swipterm_darwin_system_manifest));
}

// The directory of the data volume that holds the root layer of the container: an entry for each one at the root of
// the system, on which the system's directories are mounted, entries named after the devices of /dev, and the mount
// points that the runtime makes.
static const char root_layer_name[] = ".swipterm-root";

static int root_layer_make(int system, const char *root_path, char **error_message) {
    int code = remove_tree(root_path);
    if (code != 0) {
        return fail(error_message, code, "%s: %s", root_path, strerror(code));
    }
    if (mkdir(root_path, 0755) != 0) {
        return fail(error_message, errno, "%s: %s", root_path, strerror(errno));
    }
    int root = open(root_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int listing = root < 0 ? -1 : openat(system, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR *directory = listing < 0 ? nullptr : fdopendir(listing);
    if (directory == nullptr) {
        code = fail(error_message, errno, "%s: %s", root_path, strerror(errno));
        if (listing >= 0) {
            close(listing);
        }
        if (root >= 0) {
            close(root);
        }
        return code;
    }
    struct dirent *item;
    while (code == 0 && (item = readdir(directory)) != nullptr) {
        const char *name = item->d_name;
        struct stat info;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
            fstatat(system, name, &info, AT_SYMLINK_NOFOLLOW) != 0) {
            continue;
        }
        int result;
        if (S_ISDIR(info.st_mode)) {
            result = mkdirat(root, name, 0755);
        } else if (S_ISLNK(info.st_mode)) {
            char target[PATH_MAX];
            ssize_t length = readlinkat(system, name, target, sizeof(target) - 1);
            target[length < 0 ? 0 : length] = '\0';
            result = length < 0 ? -1 : symlinkat(target, root, name);
        } else {
            int fd = openat(root, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
            result = fd < 0 ? -1 : close(fd);
        }
        if (result != 0) {
            code = fail(error_message, errno, "%s/%s: %s", root_path, name, strerror(errno));
        }
    }
    closedir(directory);
    int devices = code == 0 ? openat(root, "dev", O_RDONLY | O_DIRECTORY | O_CLOEXEC) : -1;
    if (code == 0 && (devices < 0 || (code = darwin_devices_populate(devices)) != 0)) {
        code = fail(error_message, devices < 0 ? errno : code, "%s/dev: %s", root_path,
                    strerror(devices < 0 ? errno : code));
    }
    if (devices >= 0) {
        close(devices);
    }
    close(root);
    return code;
}

// Writes the files of the system whose contents the runtime knows: the system version, from the host's release, and
// the files at the paths of built-in commands.
static int system_files_provide(int system, char **error_message) {
    static const struct {
        const char *path;
        bool compat;
    } versions[] = {
        {"System/Library/CoreServices/SystemVersion.plist", false},
        {"System/Library/CoreServices/SystemVersionCompat.plist", true},
    };
    for (size_t index = 0; index < sizeof(versions) / sizeof(versions[0]); ++index) {
        const char *content = darwin_identity_system_version(versions[index].compat);
        int code = darwin_file_provide(system, versions[index].path, content, strlen(content), 0644);
        if (code != 0) {
            return fail(error_message, code, "%s: %s", versions[index].path, strerror(code));
        }
    }
    for (size_t index = 0, count = manifest_count(); index < count; ++index) {
        manifest_entry entry = manifest_get(index);
        if ((entry.flags & MANIFEST_FLAG_COMMAND) == 0) {
            continue;
        }
        int code = darwin_file_provide(system, entry.path, darwin_command_stub, strlen(darwin_command_stub), 0755);
        if (code != 0) {
            return fail(error_message, code, "%s: %s", entry.path, strerror(code));
        }
    }
    return 0;
}

// Whether the firmlink table names the guest path `/name`.
static bool firmlinked(char *const *firmlinks, size_t count, const char *name) {
    for (size_t index = 0; index < count; ++index) {
        if (strcmp(firmlinks[index] + 1, name) == 0) {
            return true;
        }
    }
    return false;
}

int darwin_system_mount(darwin_container *container, const char *system_path, const char *data_path,
                        char **error_message) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, system_manifest_load);
    if (system_manifest == nullptr) {
        return fail(error_message, EINVAL, "the embedded system manifest is malformed");
    }
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", system_path, firmlinks_path);
    FILE *table = fopen(path, "re");
    if (table == nullptr) {
        return fail(error_message, errno, "%s: %s", path, strerror(errno));
    }
    char **firmlinks = nullptr;
    size_t firmlink_count = 0;
    char *line = nullptr;
    size_t capacity = 0;
    ssize_t length;
    while ((length = getline(&line, &capacity, table)) > 0) {
        line[length - 1] = line[length - 1] == '\n' ? '\0' : line[length - 1];
        if (line[0] == '/' && strchr(line, '\t') != nullptr) {
            firmlinks = realloc(firmlinks, (firmlink_count + 1) * sizeof(char *));
            firmlinks[firmlink_count++] = strdup(line);
            *strchr(firmlinks[firmlink_count - 1], '\t') = '\0';
        }
    }
    free(line);
    fclose(table);
    int system = open(system_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int code = system < 0 ? fail(error_message, errno, "%s: %s", system_path, strerror(errno))
                          : swipterm_darwin_data_prepare(system_path, data_path, error_message);
    char root_path[PATH_MAX];
    snprintf(root_path, sizeof(root_path), "%s/%s", data_path, root_layer_name);
    if (code == 0) {
        code = system_files_provide(system, error_message);
    }
    if (code == 0) {
        code = root_layer_make(system, root_path, error_message);
    }
    darwin_mount_options root = {
        .flags = MNT_RDONLY,
        .metadata = DARWIN_METADATA_MANIFEST,
        .manifest = system_manifest,
        .mount_points = true,
    };
    if (code == 0 && (code = darwin_mount_add(container, root_path, "/", &root)) != 0) {
        fail(error_message, code, "%s: %s", root_path, strerror(code));
    }
    DIR *directory = code == 0 ? fdopendir(dup(system)) : nullptr;
    struct dirent *item;
    while (directory != nullptr && code == 0 && (item = readdir(directory)) != nullptr) {
        const char *name = item->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 || strcmp(name, "dev") == 0 ||
            item->d_type == DT_LNK || firmlinked(firmlinks, firmlink_count, name)) {
            continue;
        }
        darwin_mount_options options = {
            .flags = MNT_RDONLY,
            .metadata = DARWIN_METADATA_MANIFEST,
            .manifest = system_manifest,
            .manifest_prefix = name,
            .root_volume = true,
        };
        char host[PATH_MAX];
        char guest[PATH_MAX];
        snprintf(host, sizeof(host), "%s/%s", system_path, name);
        snprintf(guest, sizeof(guest), "/%s", name);
        code = darwin_mount_add(container, host, guest, &options);
        if (code != 0) {
            fail(error_message, code, "%s: %s", host, strerror(code));
        }
    }
    if (directory != nullptr) {
        closedir(directory);
    }
    for (size_t index = 0; index < firmlink_count && code == 0; ++index) {
        const char *guest = firmlinks[index];
        char host[PATH_MAX];
        snprintf(host, sizeof(host), "%s/%s", data_path, guest + 1);
        int made = mkpath_np(host, 0755);
        if (made != 0 && made != EEXIST) {
            code = fail(error_message, made, "%s: %s", host, strerror(made));
            break;
        }
        darwin_mount_options options = {
            .metadata = DARWIN_METADATA_XATTR,
            .owner = DARWIN_DATA_OWNER,
            .group = DARWIN_DATA_GROUP,
        };
        code = darwin_mount_add(container, host, guest, &options);
        if (code != 0) {
            fail(error_message, code, "%s: %s", guest, strerror(code));
        }
    }
    for (size_t index = 0; index < firmlink_count; ++index) {
        free(firmlinks[index]);
    }
    free(firmlinks);
    if (system >= 0) {
        close(system);
    }
    return code;
}
