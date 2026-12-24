#include "shared/utmpx/utmpx.h"

#include "control/server.h"
#include "shared/files.h"
#include "shared/log.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

FILE *darwin_utmpx_open(struct _utmpx *db) {
    int fd = openat(db->container->data_lock, "private" _PATH_UTMPX, O_RDWR | O_CLOEXEC | O_NOFOLLOW_ANY);
    return fd < 0 ? nullptr : fdopen(fd, "r+");
}

int darwin_wtmpx_open(darwin_container *container) {
    return openat(container->data_lock, "private" DARWIN_WTMPX, O_WRONLY | O_APPEND | O_CLOEXEC | O_NOFOLLOW_ANY);
}

static int prepare_file(darwin_container *container, const char *path, bool reset) {
    int fd = openat(container->data_lock, path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW_ANY | O_NONBLOCK, 0644);
    if (fd < 0) {
        return errno;
    }
    struct stat info;
    int error = 0;
    if (fstat(fd, &info) != 0) {
        error = errno;
    } else if (!S_ISREG(info.st_mode) || info.st_nlink != 1) {
        error = EINVAL;
    } else if (reset && ftruncate(fd, 0) != 0) {
        error = errno;
    } else if (reset || info.st_size == 0) {
        struct utmpx32 signature = {.ut_type = SIGNATURE};
        memcpy(signature.ut_user, DARWIN_UTMPX_VERSION, sizeof(DARWIN_UTMPX_VERSION));
        error = darwin_write_all(fd, &signature, sizeof(signature));
    }
    close(fd);
    return error ?: swipterm_darwin_data_set_attributes(container->data_path, path, 0, 0, 0644);
}

int darwin_utmpx_write(darwin_container *container, struct utmpx *record) {
    struct _utmpx db = {.container = container};
    struct utmpx filled;
    const struct utmpx *entry = darwin_utmpx_working_copy(record, &filled, 0);
    struct utmpx *result = nullptr;
    // The PTY may already have been assigned to a new session.
    if (entry != nullptr && entry->ut_type == DEAD_PROCESS && (result = darwin_getutxid(&db, entry)) != nullptr &&
        result->ut_pid != entry->ut_pid) {
        errno = EINVAL;
        result = nullptr;
    } else {
        result = darwin_utmpx_record(&db, record);
    }
    int error = result ? 0 : (errno ?: EIO);
    if (result) {
        *record = *result;
    }
    darwin_endutxent(&db);
    return error;
}

int darwin_utmpx_boot(darwin_container *container, char **error_message) {
    static const char utmpx[] = "private" _PATH_UTMPX, wtmpx[] = "private" DARWIN_WTMPX;
    int error = darwin_error(error_message, "prepare", utmpx, prepare_file(container, utmpx, true))
                    ?: darwin_error(error_message, "prepare", wtmpx, prepare_file(container, wtmpx, false));
    if (error) {
        return error;
    }
    struct utmpx boot = {.ut_type = BOOT_TIME};
    TIMESPEC_TO_TIMEVAL(&boot.ut_tv, &container->registry->boot_time);
    return darwin_error(error_message, "write", utmpx, darwin_utmpx_write(container, &boot));
}
