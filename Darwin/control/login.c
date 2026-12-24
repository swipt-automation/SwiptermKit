#include "control/server.h"
#include "shared/log.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <utmpx.h>

struct darwin_login {
    darwin_container *container;
    struct utmpx record;
};

int darwin_login_begin(darwin_container *container, const char *user, const char *line, pid_t pid, darwin_login **out) {
    darwin_login *login = calloc(1, sizeof(*login));
    login->container = container;
    login->record.ut_type = (short)(USER_PROCESS | UTMPX_AUTOFILL_MASK);
    login->record.ut_pid = pid;
    strlcpy(login->record.ut_line, line, sizeof(login->record.ut_line));
    strlcpy(login->record.ut_user, user, sizeof(login->record.ut_user));
    darwin_services *server = container->services;
    __block int error;
    dispatch_sync(server->queue, ^{ error = darwin_utmpx_write(container, &login->record); });
    if (error) {
        free(login);
        return error;
    }
    dispatch_group_enter(server->group);
    *out = login;
    return 0;
}

void darwin_login_end(darwin_login *login) {
    darwin_services *server = login->container->services;
    dispatch_async(server->queue, ^{
        // The Mac login session retains the login timestamp and ID in its DEAD_PROCESS slot.
        struct utmpx logout = {
            .ut_type = DEAD_PROCESS | UTMPX_DEAD_IF_CORRESPONDING_MASK,
            .ut_pid = login->record.ut_pid,
            .ut_tv = login->record.ut_tv,
        };
        memcpy(logout.ut_id, login->record.ut_id, sizeof(logout.ut_id));
        int code = darwin_utmpx_write(login->container, &logout);
        if (code && code != EINVAL) {
            darwin_log("logout: %s\n", strerror(code));
        }
        free(login);
        dispatch_group_leave(server->group);
    });
}

int darwin_login_start(darwin_container *container, const swipterm_darwin_spawn_options *options, pid_t pid) {
    char terminal[PATH_MAX];
    int i = 0;
    while (i < 3 && (options->stdio[i] < 0 || !isatty(options->stdio[i]))) {
        i++;
    }
    if (i == 3) {
        return 0;
    }
    int error = ttyname_r(options->stdio[i], terminal, sizeof(terminal));
    if (error) {
        return error;
    }
    const char *name = strrchr(terminal, '/');
    darwin_login *login;
    error = darwin_login_begin(container, options->user, name ? name + 1 : terminal, pid, &login);
    if (error) {
        return error;
    }
    dispatch_source_t process = dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC, (uintptr_t)pid, DISPATCH_PROC_EXIT,
                                                       container->services->queue);
    dispatch_source_set_event_handler(process, ^{
        darwin_login_end(login);
        dispatch_source_cancel(process);
        dispatch_release(process);
    });
    dispatch_activate(process);
    return 0;
}
