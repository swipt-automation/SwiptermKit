#include "shared/utmpx/utmpx.h"

#include "runner/filesystem/filesystem.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "runner/system/wtmpx.h"
#include "shared/directory.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

FILE *darwin_utmpx_open(struct _utmpx *db) {
    const char *path = db->utfile ?: _PATH_UTMPX;
    int fd = shim_open(path, O_RDWR | O_CLOEXEC | O_CREAT, 0644);
    if (fd < 0) {
        fd = shim_open(path, O_RDONLY | O_CLOEXEC);
        db->readonly = fd >= 0;
    }
    return fd < 0 ? nullptr : fdopen(fd, db->readonly ? "r" : "r+");
}

int darwin_wtmpx_open(darwin_container *) {
    return shim_open("/private" DARWIN_WTMPX, O_WRONLY | O_APPEND | O_CLOEXEC | O_NOFOLLOW_ANY);
}

static struct _utmpx current = {.container = &darwin_runtime};
static struct wtmp_reader history = {.fd = -1, .dir = -1};
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static void shim_setutxent(void) {
    pthread_mutex_lock(&lock);
    darwin_setutxent(&current);
    pthread_mutex_unlock(&lock);
}
DARWIN_SHIM(setutxent)

static void shim_endutxent(void) {
    pthread_mutex_lock(&lock);
    darwin_endutxent(&current);
    pthread_mutex_unlock(&lock);
}
DARWIN_SHIM(endutxent)

static struct utmpx *shim_getutxent(void) {
    pthread_mutex_lock(&lock);
    struct utmpx *result = darwin_getutxent(&current);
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
    const struct utmpx *entry = darwin_utmpx_working_copy(record, &temp, 1);
    struct utmpx *result = entry ? darwin_getutxid(&current, entry) : nullptr;
    pthread_mutex_unlock(&lock);
    return result;
}
DARWIN_SHIM(getutxid)

static struct utmpx *shim_getutxline(const struct utmpx *line) {
    pthread_mutex_lock(&lock);
    struct utmpx *result = darwin_getutxline(&current, line);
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
        result = darwin_utmpx_record(&current, &filled);
    }
    pthread_mutex_unlock(&lock);
    return result;
}
DARWIN_SHIM(pututxline)

static void shim_setutxent_wtmp(int forward) {
    pthread_mutex_lock(&lock);
    darwin_wtmpx_set(&history, forward);
    pthread_mutex_unlock(&lock);
}
DARWIN_SHIM(setutxent_wtmp)

static void shim_endutxent_wtmp(void) {
    pthread_mutex_lock(&lock);
    darwin_wtmpx_end(&history);
    pthread_mutex_unlock(&lock);
}
DARWIN_SHIM(endutxent_wtmp)

static struct utmpx *shim_getutxent_wtmp(void) {
    pthread_mutex_lock(&lock);
    struct utmpx *result = darwin_wtmpx_get(&history);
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
        darwin_wtmpx_end(&history);
        free(history.file);
        history.file = name;
    } else {
        darwin_endutxent(&current);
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
    while ((record = darwin_wtmpx_get(&reader))) {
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
    darwin_wtmpx_end(&reader);
    return result;
}
DARWIN_SHIM(getlastlogxbyname)

static struct lastlogx *shim_getlastlogx(uid_t uid, struct lastlogx *log) {
    char user[_UTX_USERSIZE];
    return darwin_users_name(&darwin_runtime, uid, user, sizeof(user)) ? shim_getlastlogxbyname(user, log) : nullptr;
}
DARWIN_SHIM(getlastlogx)
