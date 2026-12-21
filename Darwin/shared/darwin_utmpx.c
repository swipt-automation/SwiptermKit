#include "darwin_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <notify.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>
#include <utmpx.h>

#define DARWIN_WTMPX "/var/log/wtmpx"

struct _utmpx {
    darwin_container *container;
    struct utmpx ut;
    char *utfile;
    FILE *fp;
    bool readonly;
};

static FILE *utmpx_open(struct _utmpx *current) {
#if DARWIN_RUNNER
    const char *path = current->utfile ?: _PATH_UTMPX;
    int fd = shim_open(path, O_RDWR | O_CLOEXEC | O_CREAT, 0644);
    if (fd < 0) {
        fd = shim_open(path, O_RDONLY | O_CLOEXEC);
        current->readonly = fd >= 0;
    }
#else
    int fd = openat(current->container->data_lock, "private" _PATH_UTMPX, O_RDWR | O_CLOEXEC | O_NOFOLLOW_ANY);
#endif
    if (fd < 0) {
        return nullptr;
    }
    FILE *file = fdopen(fd, current->readonly ? "r" : "r+");
    if (!file) {
        close(fd);
    }
    return file;
}

#include "utmpx/utmpx-darwin.inc"
#include "utmpx/utmpx.inc"

static int append_history(darwin_container *container, const struct utmpx *record) {
    int flags = O_WRONLY | O_APPEND | O_CLOEXEC | O_NOFOLLOW_ANY;
#if DARWIN_RUNNER
    (void)container;
    int fd = shim_open("/private" DARWIN_WTMPX, flags);
#else
    int fd = openat(container->data_lock, "private" DARWIN_WTMPX, flags);
#endif
    if (fd < 0) {
        return errno;
    }
    struct utmpx32 item;
    _utmpx64_32(record, &item);
    int error = darwin_write_all(fd, &item, sizeof(item));
    close(fd);
    return error;
}

static struct utmpx *record_write(struct _utmpx *db, const struct utmpx *entry) {
    struct utmpx *result = __pututxline(db, entry);
    if (result && !db->utfile) {
        int error = append_history(db->container, result);
        if (error) {
            darwin_log("wtmpx: %s\n", strerror(error));
        }
        char *name = darwin_notify_name(db->container, UTMPX_CHANGE_NOTIFICATION);
        if (name) {
            notify_post(name);
            free(name);
        }
    }
    return result;
}

#if DARWIN_RUNNER

#include "utmpx/wtmpx.inc"

static struct _utmpx current = {.container = &darwin_runtime};
static struct wtmp_reader history = {.fd = -1, .dir = -1};
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static void shim_setutxent(void) {
    pthread_mutex_lock(&lock);
    __setutxent(&current);
    pthread_mutex_unlock(&lock);
}
DARWIN_SHIM(setutxent)

static void shim_endutxent(void) {
    pthread_mutex_lock(&lock);
    __endutxent(&current);
    pthread_mutex_unlock(&lock);
}
DARWIN_SHIM(endutxent)

static struct utmpx *shim_getutxent(void) {
    pthread_mutex_lock(&lock);
    struct utmpx *result = __getutxent(&current);
    pthread_mutex_unlock(&lock);
    return result;
}
DARWIN_SHIM(getutxent)

static struct utmpx *shim_getutxid(const struct utmpx *record) {
    if (record->ut_type == EMPTY) {
        return nullptr;
    }
    pthread_mutex_lock(&lock);
    struct utmpx temp;
    const struct utmpx *entry = _utmpx_working_copy(record, &temp, 1);
    struct utmpx *result = entry ? __getutxid(&current, entry) : nullptr;
    pthread_mutex_unlock(&lock);
    return result;
}
DARWIN_SHIM(getutxid)

static struct utmpx *shim_getutxline(const struct utmpx *line) {
    pthread_mutex_lock(&lock);
    struct utmpx *result = __getutxline(&current, line);
    pthread_mutex_unlock(&lock);
    return result;
}
DARWIN_SHIM(getutxline)

static struct utmpx *shim_pututxline(const struct utmpx *record) {
    if (!record) {
        errno = EINVAL;
        return nullptr;
    }
    pthread_mutex_lock(&lock);
    struct utmpx *result = record_write(&current, record);
    pthread_mutex_unlock(&lock);
    return result;
}
DARWIN_SHIM(pututxline)

static void shim_setutxent_wtmp(int forward) {
    pthread_mutex_lock(&lock);
    set_file(&history, forward);
    pthread_mutex_unlock(&lock);
}
DARWIN_SHIM(setutxent_wtmp)

static void shim_endutxent_wtmp(void) {
    pthread_mutex_lock(&lock);
    end_file(&history);
    pthread_mutex_unlock(&lock);
}
DARWIN_SHIM(endutxent_wtmp)

static struct utmpx *shim_getutxent_wtmp(void) {
    pthread_mutex_lock(&lock);
    struct utmpx *result = get_file(&history);
    pthread_mutex_unlock(&lock);
    return result;
}
DARWIN_SHIM(getutxent_wtmp)

static int database_path(const char *path, bool log) {
    char *name = nullptr;
    if (path) {
        size_t length = strlen(path);
        if (!length || length >= PATH_MAX || path[length - 1] != 'x' || !(name = strdup(path))) {
            return 0;
        }
    }
    pthread_mutex_lock(&lock);
    if (log) {
        end_file(&history);
        free(history.file);
        history.file = name;
    } else {
        __endutxent(&current);
        free(current.utfile);
        current.utfile = name;
    }
    pthread_mutex_unlock(&lock);
    return 1;
}

static int shim_utmpxname(const char *path) {
    return database_path(path, false);
}
DARWIN_SHIM(utmpxname)

static int shim_wtmpxname(const char *path) {
    return database_path(path, true);
}
DARWIN_SHIM(wtmpxname)

static struct lastlogx *shim_getlastlogxbyname(const char *user, struct lastlogx *log) {
    if (!user || !*user) {
        return nullptr;
    }
    struct wtmp_reader reader = {.fd = -1, .dir = -1};
    struct lastlogx *result = nullptr;
    struct utmpx *record;
    while ((record = get_file(&reader))) {
        if (record->ut_type == USER_PROCESS && !strncmp(record->ut_user, user, sizeof(record->ut_user))) {
            result = log ?: malloc(sizeof(*log));
            if (result) {
                result->ll_tv = record->ut_tv;
                memcpy(result->ll_line, record->ut_line, sizeof(result->ll_line));
                memcpy(result->ll_host, record->ut_host, sizeof(result->ll_host));
            }
            break;
        }
    }
    end_file(&reader);
    return result;
}
DARWIN_SHIM(getlastlogxbyname)

static struct lastlogx *shim_getlastlogx(uid_t uid, struct lastlogx *log) {
    char user[_UTX_USERSIZE];
    return darwin_users_name(&darwin_runtime, uid, user, sizeof(user)) ? shim_getlastlogxbyname(user, log) : nullptr;
}
DARWIN_SHIM(getlastlogx)

#else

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
        memcpy(signature.ut_user, _utmpx_vers, sizeof(_utmpx_vers));
        error = darwin_write_all(fd, &signature, sizeof(signature));
    }
    close(fd);
    return error ?: swipterm_darwin_data_set_attributes(container->data_path, path, 0, 0, 0644);
}

int darwin_utmpx_write(darwin_container *container, struct utmpx *record) {
    struct _utmpx db = {.container = container};
    struct utmpx *result = record_write(&db, record);
    int error = result ? 0 : (errno ?: EIO);
    if (result) {
        *record = *result;
    }
    __endutxent(&db);
    return error;
}

int darwin_utmpx_boot(darwin_container *container) {
    int error = prepare_file(container, "private" _PATH_UTMPX, true);
    if (!error) {
        error = prepare_file(container, "private" DARWIN_WTMPX, false);
    }
    struct utmpx boot = {.ut_type = BOOT_TIME};
    TIMESPEC_TO_TIMEVAL(&boot.ut_tv, &container->registry->boot_time);
    return error ?: darwin_utmpx_write(container, &boot);
}

#endif
