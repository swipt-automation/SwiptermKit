#include "shared/log.h"
#include "shared/universal.h"
#include "signer/macho.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/clonefile.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum {
    TRANSFORM_VERSION = 1,
    RECENT_SETS = 1024,
    RECENT_WAYS = 4,
    FD_LRU_MIN_SLOTS = 64,
    FD_LRU_SLOTS = 512,
    TOUCH_INTERVAL_SEC = 300,
    INLINE_COPY_LIMIT = 8 << 20,
    SOURCE_ATTEMPTS = 8,
    HASH_TEXT_SIZE = 2 * CC_SHA256_DIGEST_LENGTH + 1,
    COPY_SIZE = 1 << 20,
};

static_assert(CC_SHA256_DIGEST_LENGTH == 32);

static const char staging_prefix[] = "staging.";
static const char recent_name[] = ".recent-2";

typedef struct {
    uint8_t volume_uuid[16];
    dev_t device;
    ino_t inode;
    off_t size;
    struct timespec modified;
    struct timespec changed;
} file_version;

typedef struct {
    file_version version;
    off_t offset;
    _Atomic size_t size;
    uint8_t default_slice;
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    uint64_t last_used;
} recent_file;

typedef struct {
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    int fd;
    time_t last_touched;
    uint64_t last_used;
} fd_lru_entry;

typedef struct {
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    uint64_t last_used;
} lru_use_time;

typedef struct content_lock {
    struct content_lock *next;
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    pthread_mutex_t mutex;
    unsigned users;
} content_lock;

struct darwin_signed_cache {
    int directory;
    uint64_t capacity;
    const darwin_signer *signer;
    char *identifier;
    char copy_suffix[HASH_TEXT_SIZE + 16];
    pthread_mutex_t lock;
    pthread_mutex_t evict_lock;
    uint64_t total_bytes;
    uint64_t bytes_added;
    uint64_t last_lru_ns;
    content_lock *contents;
    recent_file (*recent)[RECENT_WAYS];
    fd_lru_entry fd_lru[FD_LRU_SLOTS];
    size_t fd_lru_count;
    size_t fd_lru_cap;
};

typedef struct {
    const darwin_code_source *file;
    file_version version;
    off_t offset;
    size_t size;
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
} source_slice;

static void format_hash(const uint8_t digest[CC_SHA256_DIGEST_LENGTH], char text[HASH_TEXT_SIZE]) {
    for (size_t i = 0; i < CC_SHA256_DIGEST_LENGTH; ++i) {
        snprintf(text + 2 * i, 3, "%02x", digest[i]);
    }
}

static int hex_value(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    return -1;
}

static bool parse_copy_digest(const darwin_signed_cache *cache, const char *name,
                              uint8_t digest[CC_SHA256_DIGEST_LENGTH]) {
    for (size_t i = 0; i < CC_SHA256_DIGEST_LENGTH; ++i) {
        int hi = hex_value(name[2 * i]);
        int lo = hex_value(name[2 * i + 1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        digest[i] = (uint8_t)((hi << 4) | lo);
    }
    return strcmp(name + 2 * CC_SHA256_DIGEST_LENGTH, cache->copy_suffix) == 0;
}

static time_t monotonic_sec(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec;
}

static uint64_t realtime_ns(void) {
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    return (uint64_t)now.tv_sec * 1000000000ULL + (uint64_t)now.tv_nsec;
}

static uint64_t next_lru_timestamp(darwin_signed_cache *cache) {
    uint64_t now = realtime_ns();
    if (now <= cache->last_lru_ns) {
        now = cache->last_lru_ns + 1;
    }
    cache->last_lru_ns = now;
    return now;
}

// MARK: - Source files

static int read_version(const darwin_code_source *file, file_version *version) {
    struct stat status;
    int error = darwin_source_stat(file, &status);
    if (error == 0) {
        *version = (file_version){
            .device = status.st_dev,
            .inode = status.st_ino,
            .size = status.st_size,
            .modified = status.st_mtimespec,
            .changed = status.st_ctimespec,
        };
        memcpy(version->volume_uuid, file->volume_uuid, sizeof(version->volume_uuid));
    }
    return error;
}

static bool same_time(struct timespec left, struct timespec right) {
    return left.tv_sec == right.tv_sec && left.tv_nsec == right.tv_nsec;
}

static bool same_version(const file_version *left, const file_version *right) {
    return memcmp(left->volume_uuid, right->volume_uuid, sizeof(left->volume_uuid)) == 0 &&
           left->device == right->device && left->inode == right->inode && left->size == right->size &&
           same_time(left->modified, right->modified) && same_time(left->changed, right->changed);
}

static bool source_changed(const source_slice *source) {
    file_version version;
    return read_version(source->file, &version) != 0 || !same_version(&version, &source->version);
}

static int find_slice(source_slice *source) {
    size_t file_size = (size_t)source->version.size;
    if (source->size != 0) {
        return source->offset >= 0 && (size_t)source->offset <= file_size &&
                       source->size <= file_size - (size_t)source->offset
                   ? 0
                   : EINVAL;
    }
    uint8_t *page = malloc(DARWIN_PAGE_SIZE);
    if (page == nullptr) {
        return ENOMEM;
    }
    size_t length = MIN((size_t)DARWIN_PAGE_SIZE, file_size);
    int error = darwin_source_read(source->file, page, length, 0);
    size_t offset = 0;
    if (error == 0) {
        error = darwin_select_slice(page, length, file_size, &offset, &source->size);
    }
    source->offset = (off_t)offset;
    free(page);
    return error;
}

static size_t recent_set_index(const source_slice *source, off_t key_offset) {
    uint64_t u0 = 0, u1 = 0;
    memcpy(&u0, source->version.volume_uuid, sizeof(u0));
    memcpy(&u1, source->version.volume_uuid + sizeof(u0), sizeof(u1));
    uint64_t hash = (u0 ^ u1 ^ (uint64_t)source->version.inode ^ (uint64_t)source->version.device << 32 ^
                     (uint64_t)key_offset << 16) *
                    0x9e3779b97f4a7c15ULL;
    return (size_t)((hash >> 32) % RECENT_SETS);
}

static int map_recent(darwin_signed_cache *cache) {
    int fd = openat(cache->directory, recent_name, O_RDWR | O_CREAT | O_CLOEXEC, S_IRUSR | S_IWUSR);
    if (fd < 0) {
        return errno;
    }
    size_t size = RECENT_SETS * sizeof(*cache->recent);
    void *recent =
        ftruncate(fd, (off_t)size) == 0 ? mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    int error = recent == MAP_FAILED ? errno : 0;
    close(fd);
    cache->recent = recent;
    return error;
}

static bool recall_digest(darwin_signed_cache *cache, source_slice *source, bool default_slice) {
    off_t key_offset = default_slice ? 0 : source->offset;
    pthread_mutex_lock(&cache->lock);
    recent_file *set = cache->recent[recent_set_index(source, key_offset)];
    bool found = false;
    for (size_t i = 0; i < RECENT_WAYS && !found; ++i) {
        size_t entry_size = atomic_load_explicit(&set[i].size, memory_order_acquire);
        bool matches = default_slice ? (entry_size != 0 && set[i].default_slice != 0)
                                     : (entry_size == source->size && set[i].offset == source->offset);
        if (matches && same_version(&set[i].version, &source->version)) {
            memcpy(source->digest, set[i].digest, sizeof(source->digest));
            set[i].last_used = next_lru_timestamp(cache);
            found = true;
        }
    }
    pthread_mutex_unlock(&cache->lock);
    return found;
}

static void remember_digest(darwin_signed_cache *cache, const source_slice *source, bool default_slice) {
    off_t key_offset = default_slice ? 0 : source->offset;
    pthread_mutex_lock(&cache->lock);
    recent_file *set = cache->recent[recent_set_index(source, key_offset)];
    recent_file *entry = &set[0];
    for (size_t i = 0; i < RECENT_WAYS; ++i) {
        if (memcmp(set[i].version.volume_uuid, source->version.volume_uuid, sizeof(source->version.volume_uuid)) == 0 &&
            set[i].version.inode == source->version.inode && set[i].version.device == source->version.device &&
            set[i].offset == key_offset && set[i].default_slice == (default_slice ? 1u : 0u)) {
            entry = &set[i];
            break;
        }
        if (set[i].last_used < entry->last_used) {
            entry = &set[i];
        }
    }
    atomic_store_explicit(&entry->size, 0, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    entry->version = source->version;
    entry->offset = key_offset;
    entry->default_slice = default_slice ? 1u : 0u;
    memcpy(entry->digest, source->digest, sizeof(entry->digest));
    entry->last_used = next_lru_timestamp(cache);
    atomic_store_explicit(&entry->size, source->size, memory_order_release);
    pthread_mutex_unlock(&cache->lock);
}

// MARK: - Signed descriptor LRU

static int fd_lru_get(darwin_signed_cache *cache, const uint8_t digest[CC_SHA256_DIGEST_LENGTH]) {
    int dup_fd = -1;
    int stale_fd = -1;
    bool need_touch = false;

    pthread_mutex_lock(&cache->lock);
    for (size_t i = 0; i < cache->fd_lru_count; ++i) {
        if (memcmp(cache->fd_lru[i].digest, digest, CC_SHA256_DIGEST_LENGTH) != 0) {
            continue;
        }
        struct stat status;
        if (fstat(cache->fd_lru[i].fd, &status) != 0 || status.st_nlink == 0) {
            stale_fd = cache->fd_lru[i].fd;
            size_t tail = cache->fd_lru_count - 1 - i;
            if (tail > 0) {
                memmove(&cache->fd_lru[i], &cache->fd_lru[i + 1], tail * sizeof(*cache->fd_lru));
            }
            --cache->fd_lru_count;
            break;
        }
        dup_fd = fcntl(cache->fd_lru[i].fd, F_DUPFD_CLOEXEC, 0);
        if (dup_fd < 0) {
            break;
        }
        fd_lru_entry hit = cache->fd_lru[i];
        time_t now_mono = monotonic_sec();
        if (now_mono - hit.last_touched >= TOUCH_INTERVAL_SEC) {
            hit.last_touched = now_mono;
            need_touch = true;
        }
        hit.last_used = next_lru_timestamp(cache);
        if (i > 0) {
            memmove(&cache->fd_lru[1], &cache->fd_lru[0], i * sizeof(*cache->fd_lru));
        }
        cache->fd_lru[0] = hit;
        break;
    }
    pthread_mutex_unlock(&cache->lock);

    if (stale_fd >= 0) {
        close(stale_fd);
    }
    if (dup_fd >= 0 && need_touch) {
        futimens(dup_fd, nullptr);
    }
    return dup_fd;
}

static void fd_lru_put(darwin_signed_cache *cache, const uint8_t digest[CC_SHA256_DIGEST_LENGTH], int fd,
                       time_t last_touched) {
    int cached_fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (cached_fd < 0) {
        return;
    }
    int replaced_fd = -1;

    pthread_mutex_lock(&cache->lock);
    size_t slot = cache->fd_lru_count;
    for (size_t i = 0; i < cache->fd_lru_count; ++i) {
        if (memcmp(cache->fd_lru[i].digest, digest, CC_SHA256_DIGEST_LENGTH) == 0) {
            slot = i;
            replaced_fd = cache->fd_lru[i].fd;
            break;
        }
    }
    if (slot == cache->fd_lru_count) {
        if (cache->fd_lru_count == cache->fd_lru_cap) {
            slot = cache->fd_lru_cap - 1;
            replaced_fd = cache->fd_lru[slot].fd;
        } else {
            ++cache->fd_lru_count;
        }
    }
    if (slot > 0) {
        memmove(&cache->fd_lru[1], &cache->fd_lru[0], slot * sizeof(*cache->fd_lru));
    }
    fd_lru_entry *entry = &cache->fd_lru[0];
    memcpy(entry->digest, digest, CC_SHA256_DIGEST_LENGTH);
    entry->fd = cached_fd;
    entry->last_touched = last_touched;
    entry->last_used = next_lru_timestamp(cache);
    pthread_mutex_unlock(&cache->lock);

    if (replaced_fd >= 0) {
        close(replaced_fd);
    }
}

static void fd_lru_remove(darwin_signed_cache *cache, const uint8_t digest[CC_SHA256_DIGEST_LENGTH],
                          bool only_unlinked) {
    int removed_fd = -1;
    pthread_mutex_lock(&cache->lock);
    for (size_t i = 0; i < cache->fd_lru_count; ++i) {
        if (memcmp(cache->fd_lru[i].digest, digest, CC_SHA256_DIGEST_LENGTH) != 0) {
            continue;
        }
        if (only_unlinked) {
            struct stat status;
            if (fstat(cache->fd_lru[i].fd, &status) == 0 && status.st_nlink > 0) {
                break;
            }
        }
        removed_fd = cache->fd_lru[i].fd;
        size_t tail = cache->fd_lru_count - 1 - i;
        if (tail > 0) {
            memmove(&cache->fd_lru[i], &cache->fd_lru[i + 1], tail * sizeof(*cache->fd_lru));
        }
        --cache->fd_lru_count;
        break;
    }
    pthread_mutex_unlock(&cache->lock);
    if (removed_fd >= 0) {
        close(removed_fd);
    }
}

// MARK: - Signed copies

static void staging_name(char name[NAME_MAX]) {
    snprintf(name, NAME_MAX, "%s%08x%08x", staging_prefix, arc4random(), arc4random());
}

static void copy_name(const darwin_signed_cache *cache, const source_slice *source, char name[NAME_MAX]) {
    char content[HASH_TEXT_SIZE];
    format_hash(source->digest, content);
    snprintf(name, NAME_MAX, "%s%s", content, cache->copy_suffix);
}

static int open_copy(darwin_signed_cache *cache, const char *name, time_t *last_touched_out) {
    int fd = openat(cache->directory, name, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    struct stat status;
    bool has_stat = fstat(fd, &status) == 0;
    if (darwin_macho_register(fd, cache->signer == nullptr, nullptr) != 0) {
        close(fd);
        if (unlinkat(cache->directory, name, 0) == 0 && has_stat) {
            pthread_mutex_lock(&cache->lock);
            uint64_t size = (uint64_t)status.st_size;
            cache->total_bytes = cache->total_bytes > size ? cache->total_bytes - size : 0;
            pthread_mutex_unlock(&cache->lock);
        }
        return -1;
    }
    time_t now_mono = monotonic_sec();
    struct timespec now_real;
    clock_gettime(CLOCK_REALTIME, &now_real);
    if (!has_stat || now_real.tv_sec < status.st_mtimespec.tv_sec ||
        now_real.tv_sec - status.st_mtimespec.tv_sec >= TOUCH_INTERVAL_SEC) {
        futimens(fd, nullptr);
        *last_touched_out = now_mono;
    } else {
        *last_touched_out = now_mono - (now_real.tv_sec - status.st_mtimespec.tv_sec);
    }
    return fd;
}

static int copy_slice(const source_slice *source, int fd) {
    uint8_t *buffer = malloc(COPY_SIZE);
    if (buffer == nullptr) {
        return ENOMEM;
    }
    int error = 0;
    for (size_t done = 0; done < source->size && error == 0;) {
        size_t chunk = MIN(source->size - done, COPY_SIZE);
        error = darwin_source_read(source->file, buffer, chunk, source->offset + (off_t)done);
        if (error == 0) {
            error = darwin_write_exactly(fd, buffer, chunk, (off_t)done);
        }
        done += chunk;
    }
    free(buffer);
    return error;
}

static int stage_slice(const darwin_signed_cache *cache, const source_slice *source, const uint8_t *source_buffer,
                       const char *name, int *fd) {
    if (source->file->fd >= 0 && source->offset == 0 && source->size == (size_t)source->version.size) {
        if (fclonefileat(source->file->fd, cache->directory, name, 0) == 0) {
            if (fchmodat(cache->directory, name, S_IRUSR | S_IWUSR, 0) != 0) {
                return errno;
            }
            *fd = openat(cache->directory, name, O_RDWR | O_CLOEXEC);
            return *fd < 0 ? errno : 0;
        }
        // The sandbox of iOS denies clones with EPERM.
        if (errno == ENOSPC || errno == EDQUOT) {
            return errno;
        }
    }
    *fd = openat(cache->directory, name, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, S_IRUSR | S_IWUSR);
    if (*fd < 0) {
        return errno;
    }
    return source_buffer != nullptr ? darwin_write_exactly(*fd, source_buffer, source->size, 0)
                                    : copy_slice(source, *fd);
}

static int sign_staged(const darwin_signed_cache *cache, const char *staging, int *fd, const uint8_t *page_hashes,
                       size_t page_count, char **error_message) {
    int error = darwin_macho_sign(*fd, cache->signer, cache->identifier, page_hashes, page_count, error_message);
    if (error != 0) {
        return error;
    }
    if (fchmod(*fd, S_IRUSR) != 0) {
        return darwin_error(error_message, "write", "the signed copy", errno);
    }
    close(*fd);
    *fd = openat(cache->directory, staging, O_RDONLY | O_CLOEXEC);
    if (*fd < 0) {
        return darwin_error(error_message, "open", "the signed copy", errno);
    }
    return darwin_macho_register(*fd, cache->signer == nullptr, error_message);
}

// Returns EAGAIN when the source changed since its content was hashed.
static int make_copy(const darwin_signed_cache *cache, const source_slice *source, const uint8_t *source_buffer,
                     const uint8_t *page_hashes, size_t page_count, const char *name, int *fd_out, uint64_t *size_out,
                     char **error_message) {
    char staging[NAME_MAX];
    staging_name(staging);
    int fd = -1;
    int error =
        darwin_error(error_message, "copy", "the file", stage_slice(cache, source, source_buffer, staging, &fd));
    if (source_changed(source)) {
        error = EAGAIN;
    }
    if (error == 0) {
        error = sign_staged(cache, staging, &fd, page_hashes, page_count, error_message);
    }
    struct stat status;
    if (error == 0 && fstat(fd, &status) != 0) {
        error = darwin_error(error_message, "stat", "the signed copy", errno);
    }
    if (error == 0 && renameat(cache->directory, staging, cache->directory, name) != 0) {
        error = darwin_error(error_message, "rename", "the signed copy", errno);
    }
    if (error != 0) {
        if (fd >= 0) {
            close(fd);
        }
        unlinkat(cache->directory, staging, 0);
        return error;
    }
    *fd_out = fd;
    *size_out = (uint64_t)status.st_size;
    return 0;
}

int darwin_signed_cache_validate(const darwin_signed_cache *cache, char **error_message) {
    char staging[NAME_MAX];
    staging_name(staging);
    int fd = openat(cache->directory, staging, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, S_IRUSR | S_IWUSR);
    if (fd < 0) {
        return darwin_error(error_message, "create", "the validation file", errno);
    }
    int error = darwin_macho_write_sample(fd);
    if (error == 0) {
        error = sign_staged(cache, staging, &fd, nullptr, 0, error_message);
    }
    if (fd >= 0) {
        close(fd);
    }
    if (unlinkat(cache->directory, staging, 0) != 0 && error == 0) {
        return darwin_error(error_message, "remove", "the validation file", errno);
    }
    return darwin_error(error_message, "sign", "the validation file", error);
}

// MARK: - Eviction

typedef struct {
    char *name;
    uint64_t size;
    uint64_t used;
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    bool has_digest;
} cached_copy;

static int compare_use(const void *left, const void *right) {
    const cached_copy *a = left, *b = right;
    return (a->used > b->used) - (a->used < b->used);
}

static void visit_files(int directory, void (^visitor)(const char *name)) {
    int fd = openat(directory, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR *stream = fd < 0 ? nullptr : fdopendir(fd);
    if (stream == nullptr) {
        if (fd >= 0) {
            close(fd);
        }
        return;
    }
    for (struct dirent *entry; (entry = readdir(stream)) != nullptr;) {
        if (entry->d_type == DT_REG && strcmp(entry->d_name, recent_name) != 0) {
            visitor(entry->d_name);
        }
    }
    closedir(stream);
}

static void evict_copies(darwin_signed_cache *cache, const char *kept) {
    pthread_mutex_lock(&cache->evict_lock);

    lru_use_time lru_snapshot[FD_LRU_SLOTS];
    size_t lru_count = 0;
    uint64_t added_before = 0;
    pthread_mutex_lock(&cache->lock);
    if (cache->total_bytes <= cache->capacity) {
        pthread_mutex_unlock(&cache->lock);
        pthread_mutex_unlock(&cache->evict_lock);
        return;
    }
    added_before = cache->bytes_added;
    lru_count = cache->fd_lru_count;
    for (size_t i = 0; i < lru_count; ++i) {
        memcpy(lru_snapshot[i].digest, cache->fd_lru[i].digest, CC_SHA256_DIGEST_LENGTH);
        lru_snapshot[i].last_used = cache->fd_lru[i].last_used;
    }
    pthread_mutex_unlock(&cache->lock);

    const lru_use_time *lru_items = lru_snapshot;
    __block cached_copy *copies = nullptr;
    __block size_t count = 0;
    __block size_t allocated = 0;
    __block uint64_t total = 0;
    visit_files(cache->directory, ^(const char *name) {
        struct stat status;
        if (strncmp(name, staging_prefix, sizeof(staging_prefix) - 1) == 0 ||
            fstatat(cache->directory, name, &status, AT_SYMLINK_NOFOLLOW) != 0) {
            return;
        }
        total += (uint64_t)status.st_size;
        if (count == allocated) {
            size_t next = allocated == 0 ? 64 : allocated * 2;
            cached_copy *grown = realloc(copies, next * sizeof(*copies));
            if (grown == nullptr) {
                return;
            }
            copies = grown;
            allocated = next;
        }
        char *copy = strdup(name);
        if (copy == nullptr) {
            return;
        }
        uint64_t used = (uint64_t)status.st_mtimespec.tv_sec * 1000000000ULL + (uint64_t)status.st_mtimespec.tv_nsec;
        cached_copy entry = {.name = copy, .size = (uint64_t)status.st_size, .used = used};
        entry.has_digest = parse_copy_digest(cache, name, entry.digest);
        if (entry.has_digest) {
            for (size_t j = 0; j < lru_count; ++j) {
                if (memcmp(lru_items[j].digest, entry.digest, CC_SHA256_DIGEST_LENGTH) == 0) {
                    if (lru_items[j].last_used > entry.used) {
                        entry.used = lru_items[j].last_used;
                    }
                    break;
                }
            }
        }
        copies[count++] = entry;
    });

    if (total > cache->capacity) {
        qsort(copies, count, sizeof(*copies), compare_use);
        uint64_t target = cache->capacity - cache->capacity / 10;
        for (size_t i = 0; i < count && total > target; ++i) {
            if (strcmp(copies[i].name, kept) == 0) {
                continue;
            }
            if (copies[i].has_digest) {
                fd_lru_remove(cache, copies[i].digest, false);
            }
            if (unlinkat(cache->directory, copies[i].name, 0) == 0) {
                total -= copies[i].size;
                if (copies[i].has_digest) {
                    fd_lru_remove(cache, copies[i].digest, true);
                }
            }
        }
    }
    for (size_t i = 0; i < count; ++i) {
        free(copies[i].name);
    }
    free(copies);

    pthread_mutex_lock(&cache->lock);
    cache->total_bytes = total + (cache->bytes_added - added_before);
    pthread_mutex_unlock(&cache->lock);
    pthread_mutex_unlock(&cache->evict_lock);
}

// MARK: - Cache

static content_lock *lock_content(darwin_signed_cache *cache, const uint8_t digest[CC_SHA256_DIGEST_LENGTH]) {
    pthread_mutex_lock(&cache->lock);
    content_lock *content = cache->contents;
    while (content != nullptr && memcmp(content->digest, digest, sizeof(content->digest)) != 0) {
        content = content->next;
    }
    if (content == nullptr) {
        content = calloc(1, sizeof(*content));
        memcpy(content->digest, digest, sizeof(content->digest));
        pthread_mutex_init(&content->mutex, nullptr);
        content->next = cache->contents;
        cache->contents = content;
    }
    ++content->users;
    pthread_mutex_unlock(&cache->lock);
    pthread_mutex_lock(&content->mutex);
    return content;
}

static void unlock_content(darwin_signed_cache *cache, content_lock *content) {
    pthread_mutex_unlock(&content->mutex);
    pthread_mutex_lock(&cache->lock);
    if (--content->users == 0) {
        content_lock **link = &cache->contents;
        while (*link != content) {
            link = &(*link)->next;
        }
        *link = content->next;
        pthread_mutex_destroy(&content->mutex);
        free(content);
    }
    pthread_mutex_unlock(&cache->lock);
}

static int open_version(darwin_signed_cache *cache, source_slice *source, int *fd_out, char **error_message) {
    bool default_slice = source->offset == 0 && source->size == 0;
    int error = default_slice ? 0 : find_slice(source);
    if (error != 0) {
        return error;
    }
    uint8_t *page_hashes = nullptr;
    size_t page_count = 0;
    uint8_t *source_buffer = nullptr;
    if (!recall_digest(cache, source, default_slice)) {
        if (default_slice) {
            error = find_slice(source);
            if (error != 0) {
                return error;
            }
        }
        error = darwin_hash_slice(source->file, source->offset, source->size, source->digest, &page_hashes, &page_count,
                                  &source_buffer, INLINE_COPY_LIMIT);
        if (error != 0) {
            return error;
        }
        if (source_changed(source)) {
            free(page_hashes);
            free(source_buffer);
            return EAGAIN;
        }
        remember_digest(cache, source, default_slice);
    }
    int cached_fd = fd_lru_get(cache, source->digest);
    if (cached_fd >= 0) {
        free(page_hashes);
        free(source_buffer);
        *fd_out = cached_fd;
        return 0;
    }
    char name[NAME_MAX];
    copy_name(cache, source, name);
    content_lock *content = lock_content(cache, source->digest);
    *fd_out = fd_lru_get(cache, source->digest);
    bool need_evict = false;
    if (*fd_out < 0) {
        time_t last_touched = 0;
        *fd_out = open_copy(cache, name, &last_touched);
        bool made = *fd_out < 0;
        uint64_t made_size = 0;
        if (made) {
            if (source->size == 0) {
                error = find_slice(source);
            }
            if (error == 0) {
                error = make_copy(cache, source, source_buffer, page_hashes, page_count, name, fd_out, &made_size,
                                  error_message);
            }
            last_touched = monotonic_sec();
        }
        if (error == 0) {
            fd_lru_put(cache, source->digest, *fd_out, last_touched);
            if (made) {
                pthread_mutex_lock(&cache->lock);
                cache->total_bytes += made_size;
                cache->bytes_added += made_size;
                need_evict = cache->total_bytes > cache->capacity;
                pthread_mutex_unlock(&cache->lock);
            }
        }
    }
    unlock_content(cache, content);
    free(page_hashes);
    free(source_buffer);
    if (need_evict) {
        evict_copies(cache, name);
    }
    return error;
}

int darwin_signed_cache_open(darwin_signed_cache *cache, const darwin_code_source *file, off_t slice_offset,
                             size_t slice_size, int *fd_out, uint8_t digest_out[32], char **error_message) {
    int error = EAGAIN;
    source_slice source = {};
    for (int attempt = 0; attempt < SOURCE_ATTEMPTS && error == EAGAIN; ++attempt) {
        source = (source_slice){.file = file, .offset = slice_offset, .size = slice_size};
        if (error_message != nullptr) {
            free(*error_message);
            *error_message = nullptr;
        }
        error = read_version(file, &source.version);
        if (error != 0) {
            break;
        }
        error = open_version(cache, &source, fd_out, error_message);
        if (error != 0 && source_changed(&source)) {
            error = EAGAIN;
        }
    }
    if (error == 0 && digest_out != nullptr) {
        memcpy(digest_out, source.digest, sizeof(source.digest));
    }
    return darwin_error(error_message, "sign", "the file", error);
}

int darwin_signed_cache_create(const char *directory, uint64_t capacity, const darwin_signer *signer,
                               const char *identifier, darwin_signed_cache **cache_out, char **error_message) {
    int fd = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        int error = errno;
        darwin_set_error(error_message, "%s: %s", directory, strerror(error));
        return error;
    }
    __block uint64_t total_bytes = 0;
    visit_files(fd, ^(const char *name) {
        if (strncmp(name, staging_prefix, sizeof(staging_prefix) - 1) == 0) {
            unlinkat(fd, name, 0);
            return;
        }
        struct stat status;
        if (fstatat(fd, name, &status, AT_SYMLINK_NOFOLLOW) == 0) {
            total_bytes += (uint64_t)status.st_size;
        }
    });
    darwin_signed_cache *cache = calloc(1, sizeof(*cache));
    if (cache == nullptr) {
        close(fd);
        return ENOMEM;
    }
    cache->directory = fd;
    int error = map_recent(cache);
    if (error != 0) {
        darwin_set_error(error_message, "%s/%s: %s", directory, recent_name, strerror(error));
        close(fd);
        free(cache);
        return error;
    }
    cache->capacity = capacity;
    cache->signer = signer;
    cache->identifier = strdup(identifier);
    cache->total_bytes = total_bytes;
    size_t fd_lru_cap = FD_LRU_MIN_SLOTS;
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
        rlim_t cur = rl.rlim_cur;
        if (cur < 2048) {
            rlim_t target = rl.rlim_max < 4096 ? rl.rlim_max : 4096;
            if (target > cur) {
                struct rlimit next = {.rlim_cur = target, .rlim_max = rl.rlim_max};
                if (setrlimit(RLIMIT_NOFILE, &next) == 0) {
                    cur = getrlimit(RLIMIT_NOFILE, &rl) == 0 ? rl.rlim_cur : target;
                }
            }
        }
        rlim_t quarter = cur / 4;
        if (quarter >= FD_LRU_SLOTS) {
            fd_lru_cap = FD_LRU_SLOTS;
        } else if (quarter > FD_LRU_MIN_SLOTS) {
            fd_lru_cap = (size_t)quarter;
        }
    }
    cache->fd_lru_cap = fd_lru_cap;
    CC_SHA256_CTX hash;
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Init(&hash);
    if (signer != nullptr) {
        CC_SHA256_Update(&hash, darwin_signer_certificate_digest(signer), CC_SHA256_DIGEST_LENGTH);
    } else {
        static const char adhoc[] = "adhoc";
        CC_SHA256_Update(&hash, adhoc, (CC_LONG)(sizeof(adhoc) - 1));
    }
    CC_SHA256_Update(&hash, identifier, (CC_LONG)strlen(identifier));
    CC_SHA256_Final(digest, &hash);
    char identity[HASH_TEXT_SIZE];
    format_hash(digest, identity);
    snprintf(cache->copy_suffix, sizeof(cache->copy_suffix), "-%s-%d", identity, TRANSFORM_VERSION);
    pthread_mutex_init(&cache->lock, nullptr);
    pthread_mutex_init(&cache->evict_lock, nullptr);
    *cache_out = cache;
    return 0;
}

void darwin_signed_cache_destroy(darwin_signed_cache *cache) {
    if (cache == nullptr) {
        return;
    }
    for (size_t i = 0; i < cache->fd_lru_count; ++i) {
        close(cache->fd_lru[i].fd);
    }
    munmap(cache->recent, RECENT_SETS * sizeof(*cache->recent));
    close(cache->directory);
    pthread_mutex_destroy(&cache->evict_lock);
    pthread_mutex_destroy(&cache->lock);
    free(cache->identifier);
    free(cache);
}
