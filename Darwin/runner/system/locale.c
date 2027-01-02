#include "runner/system/locale.h"

#include "runner/filesystem/nodes.h"
#include "runner/filesystem/resolve.h"
#include "runner/filesystem/root.h"
#include "runner/process/credentials.h"
#include "runner/runtime.h"
#include "shared/volume.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <paths.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

extern char *_PathLocale;

static const char *const categories[] = {
    "LC_COLLATE", "LC_CTYPE", "LC_MONETARY", "LC_NUMERIC", "LC_TIME", "LC_MESSAGES/LC_MESSAGES",
};

static char paths[2][PATH_MAX];
static unsigned active;
static uint64_t default_generation = UINT64_MAX;
static bool default_valid;
static bool default_staged;
static char default_path[PATH_MAX];
static char default_guest_dir[DARWIN_PATH_MAX];

static bool staged;
static char guest_dir[DARWIN_PATH_MAX];
static char stage_root[PATH_MAX];

// Libc may initialize _PathLocale to a read-only literal and never frees it.
static void publish_path(const char *path) {
    if (strcmp(path, _PATH_LOCALE) == 0) {
        __atomic_store_n(&_PathLocale, (char *)_PATH_LOCALE, __ATOMIC_RELEASE);
        return;
    }
    if (_PathLocale == paths[active] && strcmp(paths[active], path) == 0) {
        return;
    }
    unsigned next = active ^ 1;
    strlcpy(paths[next], path, sizeof(paths[next]));
    __atomic_store_n(&_PathLocale, paths[next], __ATOMIC_RELEASE);
    active = next;
}

static bool copy_category(const darwin_node *node, const char *dst) {
    int fd = (open)(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        return false;
    }
    uint8_t buffer[16384];
    off_t offset = 0;
    bool ok = true;
    for (;;) {
        ssize_t count = darwin_node_read(node, buffer, sizeof(buffer), offset);
        if (count == 0) {
            break;
        }
        if (count < 0) {
            ok = false;
            break;
        }
        ssize_t written = 0;
        while (written < count) {
            ssize_t step = (write)(fd, buffer + written, (size_t)(count - written));
            if (step < 0) {
                if (errno == EINTR) {
                    continue;
                }
                ok = false;
                break;
            }
            written += step;
        }
        if (!ok) {
            break;
        }
        offset += count;
    }
    if ((close)(fd) != 0) {
        ok = false;
    }
    return ok;
}

static void remove_staged(const char *dir) {
    char path[PATH_MAX];
    for (size_t i = 0; i < sizeof(categories) / sizeof(*categories); ++i) {
        if (snprintf(path, sizeof(path), "%s/%s", dir, categories[i]) < (int)sizeof(path)) {
            (unlink)(path);
        }
    }
    if (snprintf(path, sizeof(path), "%s/LC_MESSAGES", dir) < (int)sizeof(path)) {
        (rmdir)(path);
    }
    (rmdir)(dir);
}

static void stage_locale(const char *name) {
    if (!staged || name[0] == '\0' || strcmp(name, "C") == 0 || strcmp(name, "POSIX") == 0 || strcmp(name, ".") == 0 ||
        strcmp(name, "..") == 0 || strchr(name, '/') != nullptr) {
        return;
    }
    char dest[PATH_MAX];
    if (snprintf(dest, sizeof(dest), "%s/%s", stage_root, name) >= (int)sizeof(dest) || (access)(dest, F_OK) == 0) {
        return;
    }
    char src[DARWIN_PATH_MAX];
    if (snprintf(src, sizeof(src), "%s/%s", guest_dir, name) >= (int)sizeof(src)) {
        return;
    }
    DARWIN_NODE(dir);
    if (!darwin_node_resolve_at(AT_FDCWD, src, true, &dir) || !dir.exists || !S_ISDIR(dir.host.st_mode)) {
        return;
    }
    char parent[PATH_MAX];
    if (snprintf(parent, sizeof(parent), "%s/locale", darwin_runtime.run_path) >= (int)sizeof(parent)) {
        return;
    }
    if (((mkdir)(parent, 0700) != 0 && errno != EEXIST) || ((mkdir)(stage_root, 0700) != 0 && errno != EEXIST)) {
        return;
    }
    static _Atomic uint64_t sequence;
    char temp[PATH_MAX];
    if (snprintf(temp, sizeof(temp), "%s/.tmp-%d-%llu", parent, (getpid)(),
                 (unsigned long long)atomic_fetch_add(&sequence, 1)) >= (int)sizeof(temp) ||
        (mkdir)(temp, 0700) != 0) {
        return;
    }
    bool ok = true;
    for (size_t i = 0; i < sizeof(categories) / sizeof(*categories) && ok; ++i) {
        if (snprintf(src, sizeof(src), "%s/%s/%s", guest_dir, name, categories[i]) >= (int)sizeof(src)) {
            ok = false;
            break;
        }
        DARWIN_NODE(file);
        if (!darwin_node_resolve_at(AT_FDCWD, src, true, &file) || !file.exists || !S_ISREG(file.host.st_mode) ||
            !darwin_node_permits(&file, DARWIN_ACCESS_READ)) {
            continue;
        }
        if (strchr(categories[i], '/') != nullptr) {
            char sub[PATH_MAX];
            if (snprintf(sub, sizeof(sub), "%s/LC_MESSAGES", temp) >= (int)sizeof(sub) ||
                ((mkdir)(sub, 0700) != 0 && errno != EEXIST)) {
                ok = false;
                break;
            }
        }
        char dst[PATH_MAX];
        if (snprintf(dst, sizeof(dst), "%s/%s", temp, categories[i]) >= (int)sizeof(dst) ||
            !copy_category(&file, dst)) {
            ok = false;
            break;
        }
    }
    if (!ok || (rename)(temp, dest) != 0) {
        remove_staged(temp);
    }
}

static void stage_spec(const char *spec) {
    if (spec == nullptr || spec[0] == '\0' || strcmp(spec, "C") == 0 || strcmp(spec, "POSIX") == 0) {
        return;
    }
    const char *cursor = spec;
    while (*cursor != '\0') {
        const char *slash = strchr(cursor, '/');
        size_t length = slash != nullptr ? (size_t)(slash - cursor) : strlen(cursor);
        if (length > 0 && length < NAME_MAX) {
            char name[NAME_MAX];
            memcpy(name, cursor, length);
            name[length] = '\0';
            stage_locale(name);
        }
        if (slash == nullptr) {
            break;
        }
        cursor = slash + 1;
    }
}

void darwin_locale_prepare(const char *locale) {
    if (!staged || locale == nullptr) {
        return;
    }
    int saved = errno;
    if (locale[0] != '\0') {
        stage_spec(locale);
    } else {
        const char *all = getenv("LC_ALL");
        if (all != nullptr && all[0] != '\0') {
            stage_spec(all);
        } else {
            static const char *const variables[] = {
                "LC_COLLATE", "LC_CTYPE", "LC_MONETARY", "LC_NUMERIC", "LC_TIME", "LC_MESSAGES", "LANG",
            };
            for (size_t i = 0; i < sizeof(variables) / sizeof(*variables); ++i) {
                stage_spec(getenv(variables[i]));
            }
        }
    }
    errno = saved;
}

void darwin_locale_init(void) {
    int saved = errno;
    const char *guest = darwin_cred_current()->sugid ? nullptr : getenv("PATH_LOCALE");
    bool use_default = guest == nullptr || *guest == '\0';
    const char *root = darwin_root();
    bool chrooted = root != nullptr && *root != '\0';
    uint64_t generation = atomic_load_explicit(&darwin_runtime.registry->mount_generation, memory_order_acquire);
    if (use_default && !chrooted && generation == default_generation) {
        staged = default_staged;
        if (default_staged) {
            strlcpy(guest_dir, default_guest_dir, sizeof(guest_dir));
            strlcpy(stage_root, default_path, sizeof(stage_root));
        }
        publish_path(default_valid ? default_path : _PATH_LOCALE);
        if (default_staged) {
            darwin_locale_prepare("");
        }
        errno = saved;
        return;
    }
    DARWIN_NODE(node);
    char resolved[PATH_MAX];
    char canonical_guest[DARWIN_PATH_MAX] = "";
    bool valid = false;
    bool is_staged = false;
    // Libc appends the encoding and category names to _PathLocale in a buffer of PATH_MAX, and on iOS libsystem_c
    // opens those files through direct calls into libsystem_kernel that bypass GOT hooking.
    if (darwin_node_resolve_at(AT_FDCWD, use_default ? _PATH_LOCALE : guest, true, &node) && node.exists &&
        S_ISDIR(node.host.st_mode)) {
        if (darwin_node_host_path(&node, resolved) == 0) {
            valid = strlen(resolved) + 64 < sizeof(resolved);
        } else if (errno == ENOTSUP && node.mount != nullptr) {
            int length = snprintf(resolved, sizeof(resolved), "%s/locale/%x-%llx", darwin_runtime.run_path,
                                  (unsigned int)node.mount->options.image_device, (unsigned long long)node.ino);
            if (length > 0 && (size_t)length + 64 < sizeof(resolved)) {
                strlcpy(canonical_guest, node.guest, sizeof(canonical_guest));
                darwin_root_strip(canonical_guest);
                valid = true;
                is_staged = true;
            }
        }
    }
    staged = is_staged;
    if (is_staged) {
        strlcpy(guest_dir, canonical_guest, sizeof(guest_dir));
        strlcpy(stage_root, resolved, sizeof(stage_root));
    }
    if (use_default && !chrooted) {
        default_generation = generation;
        default_valid = valid;
        default_staged = is_staged;
        if (valid) {
            strlcpy(default_path, resolved, sizeof(default_path));
        }
        if (is_staged) {
            strlcpy(default_guest_dir, canonical_guest, sizeof(default_guest_dir));
        }
    }
    publish_path(valid ? resolved : _PATH_LOCALE);
    if (is_staged) {
        darwin_locale_prepare("");
    }
    errno = saved;
}
