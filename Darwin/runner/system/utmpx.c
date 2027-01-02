#include "shared/allocation.h"
#include "shared/utmpx/utmpx.h"

#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/vfd.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "runner/system/wtmpx.h"
#include "shared/directory.h"
#include "shared/log.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static FILE *database_open(struct _utmpx *db) {
    const char *path = db->utfile ?: _PATH_UTMPX;
    int fd = shim_open(path, O_RDWR | O_CLOEXEC | O_CREAT, 0644);
    if (fd < 0) {
        fd = shim_open(path, O_RDONLY | O_CLOEXEC);
        db->readonly = fd >= 0;
    }
    return fd < 0 ? nullptr : darwin_fdopen(fd, db->readonly ? "r" : "r+");
}

static int database_lock(struct _utmpx *db, int command, struct flock *range) {
    return shim_fcntl(darwin_fileno(db->fp), command, range);
}

static int history_append(const struct utmpx *record) {
    int fd = shim_open("/private" DARWIN_WTMPX, O_WRONLY | O_APPEND | O_CLOEXEC | O_NOFOLLOW_ANY);
    if (fd < 0) {
        return errno;
    }
    struct utmpx32 item;
    darwin_utmpx_encode(record, &item);
    int error = darwin_fd_write(fd, &item, sizeof(item)) == sizeof(item) ? 0 : errno;
    shim_close(fd);
    return error;
}

static struct _utmpx current = {.open = database_open, .lock = database_lock};
static struct wtmp_reader history = {.fd = -1, .dir = -1};

static void shim_setutxent(void) {
    pthread_mutex_lock(&darwin_locks.utmpx);
    darwin_setutxent(&current);
    pthread_mutex_unlock(&darwin_locks.utmpx);
}
DARWIN_SHIM(setutxent)

static void shim_endutxent(void) {
    pthread_mutex_lock(&darwin_locks.utmpx);
    darwin_endutxent(&current);
    pthread_mutex_unlock(&darwin_locks.utmpx);
}
DARWIN_SHIM(endutxent)

static struct utmpx *shim_getutxent(void) {
    pthread_mutex_lock(&darwin_locks.utmpx);
    struct utmpx *result = darwin_getutxent(&current);
    pthread_mutex_unlock(&darwin_locks.utmpx);
    return result;
}
DARWIN_SHIM(getutxent)

static struct utmpx *shim_getutxid(const struct utmpx *record) {
    if (record->ut_type == EMPTY) {
        return nullptr;
    }
    pthread_mutex_lock(&darwin_locks.utmpx);
    struct utmpx temp;
    const struct utmpx *entry = darwin_utmpx_working_copy(record, &temp, 1);
    struct utmpx *result = entry ? darwin_getutxid(&current, entry) : nullptr;
    pthread_mutex_unlock(&darwin_locks.utmpx);
    return result;
}
DARWIN_SHIM(getutxid)

static struct utmpx *shim_getutxline(const struct utmpx *line) {
    pthread_mutex_lock(&darwin_locks.utmpx);
    struct utmpx *result = darwin_getutxline(&current, line);
    pthread_mutex_unlock(&darwin_locks.utmpx);
    return result;
}
DARWIN_SHIM(getutxline)

static struct utmpx *shim_pututxline(const struct utmpx *record) {
    if (!record) {
        errno = EINVAL;
        return nullptr;
    }
    pthread_mutex_lock(&darwin_locks.utmpx);
    struct utmpx filled = *record;
    int type = record->ut_type & ~(UTMPX_AUTOFILL_MASK | UTMPX_DEAD_IF_CORRESPONDING_MASK);
    if ((record->ut_type & UTMPX_AUTOFILL_MASK) != 0 && (type == USER_PROCESS || type == LOGIN_PROCESS) &&
        record->ut_user[0] == '\0') {
        darwin_users_name(&darwin_runtime, darwin_cred_current()->ruid, filled.ut_user, sizeof(filled.ut_user));
    }
    struct utmpx *result = nullptr;
    if (current.readonly || (current.utfile == nullptr && darwin_cred_current()->uid != 0)) {
        errno = EPERM;
    } else if (current.utfile != nullptr) {
        result = darwin_pututxline(&current, &filled);
    } else {
        result = darwin_pututxline(&current, &filled);
        int error = result != nullptr ? history_append(result) : 0;
        if (error != 0) {
            darwin_log("wtmpx: %s\n", strerror(error));
        }
        if (result != nullptr) {
            darwin_utmpx_notify(&darwin_runtime);
        }
    }
    pthread_mutex_unlock(&darwin_locks.utmpx);
    return result;
}
DARWIN_SHIM(pututxline)

static void shim_setutxent_wtmp(int forward) {
    pthread_mutex_lock(&darwin_locks.utmpx);
    darwin_wtmpx_set(&history, forward);
    pthread_mutex_unlock(&darwin_locks.utmpx);
}
DARWIN_SHIM(setutxent_wtmp)

static void shim_endutxent_wtmp(void) {
    pthread_mutex_lock(&darwin_locks.utmpx);
    darwin_wtmpx_end(&history);
    pthread_mutex_unlock(&darwin_locks.utmpx);
}
DARWIN_SHIM(endutxent_wtmp)

static struct utmpx *shim_getutxent_wtmp(void) {
    pthread_mutex_lock(&darwin_locks.utmpx);
    struct utmpx *result = darwin_wtmpx_get(&history);
    pthread_mutex_unlock(&darwin_locks.utmpx);
    return result;
}
DARWIN_SHIM(getutxent_wtmp)

static int database_path(const char *path, bool log) {
    char *name = nullptr;
    if (path) {
        size_t length = strlen(path);
        if (!length || length >= PATH_MAX || path[length - 1] != 'x' || !(name = runtime_strdup(path))) {
            return 0;
        }
    }
    pthread_mutex_lock(&darwin_locks.utmpx);
    if (log) {
        darwin_wtmpx_end(&history);
        runtime_free(history.file);
        history.file = name;
    } else {
        darwin_endutxent(&current);
        runtime_free(current.utfile);
        current.utfile = name;
    }
    pthread_mutex_unlock(&darwin_locks.utmpx);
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
    while ((record = darwin_wtmpx_get(&reader))) {
        if (record->ut_type == USER_PROCESS && !strncmp(record->ut_user, user, sizeof(record->ut_user))) {
            result = log ?: guest_malloc(sizeof(*log));
            if (result) {
                result->ll_tv = record->ut_tv;
                memcpy(result->ll_line, record->ut_line, sizeof(result->ll_line));
                memcpy(result->ll_host, record->ut_host, sizeof(result->ll_host));
            }
            break;
        }
    }
    darwin_wtmpx_end(&reader);
    return result;
}
DARWIN_SHIM(getlastlogxbyname)

static struct lastlogx *shim_getlastlogx(uid_t uid, struct lastlogx *log) {
    char user[_UTX_USERSIZE];
    return darwin_users_name(&darwin_runtime, uid, user, sizeof(user)) == 0 ? shim_getlastlogxbyname(user, log)
                                                                            : nullptr;
}
DARWIN_SHIM(getlastlogx)

// MARK: - Interface of utmp

// The SDK of iOS has no utmp.h.
struct utmp {
    char ut_line[8];
    char ut_name[8];
    char ut_host[16];
    long ut_time;
};

static void shim_getutmp(const struct utmpx *record, struct utmp *result) {
    memcpy(result->ut_line, record->ut_line, sizeof(result->ut_line));
    memcpy(result->ut_name, record->ut_user, sizeof(result->ut_name));
    memcpy(result->ut_host, record->ut_host, sizeof(result->ut_host));
    result->ut_time = record->ut_tv.tv_sec;
}
DARWIN_SHIM(getutmp)

static void shim_getutmpx(const struct utmp *record, struct utmpx *result) {
    *result = (struct utmpx){.ut_type = USER_PROCESS, .ut_pid = getpid(), .ut_tv.tv_sec = record->ut_time};
    memcpy(result->ut_line, record->ut_line, sizeof(record->ut_line));
    memcpy(result->ut_user, record->ut_name, sizeof(record->ut_name));
    memcpy(result->ut_host, record->ut_host, sizeof(record->ut_host));
}
DARWIN_SHIM(getutmpx)

static void shim_login(const struct utmp *user) {
    struct utmpx record;
    shim_getutmpx(user, &record);
    record.ut_type |= (short)UTMPX_AUTOFILL_MASK;
    shim_setutxent();
    shim_pututxline(&record);
    shim_endutxent();
}
DARWIN_SHIM(login)

static int shim_logout(const char *line) {
    struct utmpx record = {.ut_type = (short)(UTMPX_AUTOFILL_MASK | UTMPX_DEAD_IF_CORRESPONDING_MASK | DEAD_PROCESS)};
    strncpy(record.ut_line, line, sizeof(record.ut_line));
    gettimeofday(&record.ut_tv, nullptr);
    shim_setutxent();
    bool found = shim_pututxline(&record) != nullptr;
    shim_endutxent();
    return found;
}
DARWIN_SHIM(logout)

static void shim_logwtmp(const char *line, const char *user, const char *host) {
    struct utmpx record = {};
    if (strcmp(line, "~") == 0) {
        record.ut_type = strcmp(user, "reboot") == 0 ? BOOT_TIME : SHUTDOWN_TIME;
    } else {
        record.ut_type = *user ? USER_PROCESS : DEAD_PROCESS;
        record.ut_pid = getpid();
        strncpy(record.ut_line, line, sizeof(record.ut_line));
        strncpy(record.ut_user, user, sizeof(record.ut_user));
        strncpy(record.ut_host, host, sizeof(record.ut_host));
    }
    gettimeofday(&record.ut_tv, nullptr);
    history_append(&record);
}
DARWIN_SHIM(logwtmp)
