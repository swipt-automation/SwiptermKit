#include "shared/utmpx/utmpx.h"

#include "shared/files.h"
#include "shared/log.h"
#include "shared/registry.h"

#include <errno.h>
#include <notify.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int darwin_wtmpx_append(darwin_container *container, const struct utmpx *record) {
    int fd = darwin_wtmpx_open(container);
    if (fd < 0) {
        return errno;
    }
    struct utmpx32 item;
    darwin_utmpx_encode(record, &item);
    int error = darwin_write_all(fd, &item, sizeof(item));
    (close)(fd);
    return error;
}

struct utmpx *darwin_utmpx_record(struct _utmpx *db, const struct utmpx *entry) {
    struct utmpx *result = darwin_pututxline(db, entry);
    if (result == nullptr) {
        return nullptr;
    }
    int error = darwin_wtmpx_append(db->container, result);
    if (error) {
        darwin_log("wtmpx: %s\n", strerror(error));
    }
    char *name = darwin_notify_name(db->container, UTMPX_CHANGE_NOTIFICATION);
    if (name) {
        notify_post(name);
        free(name);
    }
    return result;
}
