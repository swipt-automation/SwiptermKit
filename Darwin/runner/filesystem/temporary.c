#include "runner/filesystem/filesystem.h"

#include "runner/shim.h"
#include "runner/state.h"
#include "runner/system/environment.h"
#include "shared/allocation.h"
#include "shared/files.h"

#include <errno.h>
#include <fcntl.h>
#include <paths.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int create_unique(char *name, int suffix, int (^create)(void)) {
    static const char alphabet[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    size_t end = strlen(name);
    if ((size_t)suffix > end) {
        errno = EINVAL;
        return -1;
    }
    end -= (size_t)suffix;
    size_t start = end;
    while (start > 0 && name[start - 1] == 'X') {
        --start;
    }
    for (int attempt = 0; attempt < 100; ++attempt) {
        for (size_t index = start; index < end; ++index) {
            name[index] = alphabet[arc4random_uniform(sizeof(alphabet) - 1)];
        }
        int result = HOST_CALL(create());
        if (result != -EEXIST) {
            return shim_result(result);
        }
    }
    return shim_fail(EEXIST);
}

static int shim_mkostempsat_np(int dirfd, char *name, int suffix, int flags) {
    if ((flags & ~(O_APPEND | O_SHLOCK | O_EXLOCK | O_CLOEXEC)) != 0) {
        errno = EINVAL;
        return -1;
    }
    return create_unique(name, suffix,
                         ^{ return darwin_open_at(dirfd, name, O_RDWR | O_CREAT | O_EXCL | flags, 0600); });
}
DARWIN_SHIM(mkostempsat_np)

static int shim_mkstempsat_np(int dirfd, char *name, int suffix) {
    return shim_mkostempsat_np(dirfd, name, suffix, 0);
}
DARWIN_SHIM(mkstempsat_np)

static int shim_mkostemps(char *name, int suffix, int flags) {
    return shim_mkostempsat_np(AT_FDCWD, name, suffix, flags);
}
DARWIN_SHIM(mkostemps)

static int shim_mkstemp(char *name) {
    return shim_mkostemps(name, 0, 0);
}
DARWIN_SHIM(mkstemp)

static int shim_mkostemp(char *name, int flags) {
    return shim_mkostemps(name, 0, flags);
}
DARWIN_SHIM(mkostemp)

static int shim_mkstemps(char *name, int suffix) {
    return shim_mkostemps(name, suffix, 0);
}
DARWIN_SHIM(mkstemps)

static char *shim_mkdtempat_np(int dirfd, char *name) {
    int result = create_unique(name, 0, ^{ return shim_mkdirat(dirfd, name, 0700); });
    return result == 0 ? name : nullptr;
}
DARWIN_SHIM(mkdtempat_np)

char *shim_mkdtemp(char *name) {
    return shim_mkdtempat_np(AT_FDCWD, name);
}
DARWIN_SHIM(mkdtemp)

static char *shim_mktemp(char *name) {
    int result = create_unique(name, 0, ^{
        struct stat info;
        if (shim_lstat(name, &info) != 0 && errno == ENOENT) {
            return 0;
        }
        errno = EEXIST;
        return -1;
    });
    return result == 0 ? name : nullptr;
}
DARWIN_SHIM(mktemp)
DARWIN_SHIM_AS(_mktemp, shim_mktemp)

static char *shim_tmpnam(char *buffer) {
    DARWIN_STATIC_BUFFER(tmpnam_buffer, L_tmpnam, path);
    static _Atomic unsigned long counter;
    if (buffer == nullptr) {
        buffer = tmpnam_buffer;
    }
    snprintf(buffer, L_tmpnam, "%stmp.%lu.XXXXXX", P_tmpdir, atomic_fetch_add(&counter, 1));
    return shim_mktemp(buffer);
}
DARWIN_SHIM(tmpnam)

// Tries the directory argument, P_tmpdir, TMPDIR and /tmp in the order of the UNIX03 tempnam.
static char *shim_tempnam(const char *directory, const char *prefix) {
    char *name = guest_malloc(MAXPATHLEN);
    if (name == nullptr) {
        return nullptr;
    }
    prefix = prefix == nullptr ? "tmp." : prefix;
    darwin_environment();
    const char *candidates[] = {directory, P_tmpdir, getenv("TMPDIR"), _PATH_TMP};
    int result = -ENOENT;
    for (size_t index = 0; index < sizeof(candidates) / sizeof(candidates[0]); ++index) {
        const char *candidate = candidates[index];
        if (candidate == nullptr || *candidate == '\0' ||
            (index < 3 && (result = HOST_CALL(shim_faccessat(AT_FDCWD, candidate, W_OK, 0))) < 0)) {
            continue;
        }
        snprintf(name, MAXPATHLEN, "%s%s%sXXXXXX", candidate, candidate[strlen(candidate) - 1] == '/' ? "" : "/",
                 prefix);
        result = HOST_CALL(shim_mktemp(name) ? 0 : -1);
        if (result == 0) {
            return name;
        }
    }
    HOST_CALL((guest_free(name), 0));
    errno = -result;
    return nullptr;
}
DARWIN_SHIM(tempnam)

static FILE *shim_tmpfile(void) {
    char path[] = "/tmp/tmp.XXXXXX";
    int fd = shim_mkstemp(path);
    if (fd < 0) {
        return nullptr;
    }
    HOST_CALL(shim_unlink(path));
    FILE *stream = darwin_fdopen(fd, "w+");
    if (stream == nullptr) {
        HOST_CALL(shim_close(fd));
    }
    return stream;
}
DARWIN_SHIM(tmpfile)
