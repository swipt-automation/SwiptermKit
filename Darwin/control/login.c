#include "control/server.h"
#include "shared/log.h"

#include <errno.h>
#include <string.h>
#include <unistd.h>
#include <utmpx.h>

int darwin_login_start(darwin_container *container, const swipterm_darwin_spawn_options *options, pid_t pid) {
    char terminal[PATH_MAX];
    int i = 0;
    while (i < 3 && (options->stdio[i] < 0 || !isatty(options->stdio[i]))) {
        i++;
    }
    if (i == 3) {
        return 0;
    }
    __block int error = ttyname_r(options->stdio[i], terminal, sizeof(terminal));
    if (error) {
        return error;
    }

    __block struct utmpx login = {.ut_type = (short)(USER_PROCESS | UTMPX_AUTOFILL_MASK), .ut_pid = pid};
    const char *name = strrchr(terminal, '/');
    strlcpy(login.ut_line, name ? name + 1 : terminal, sizeof(login.ut_line));
    strlcpy(login.ut_user, options->user, sizeof(login.ut_user));
    darwin_services *server = container->services;
    dispatch_sync(server->queue, ^{ error = darwin_utmpx_write(container, &login); });
    if (error) {
        return error;
    }

    dispatch_source_t process =
        dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC, (uintptr_t)pid, DISPATCH_PROC_EXIT, server->queue);
    dispatch_group_enter(server->group);
    dispatch_source_set_event_handler(process, ^{
        // The Mac login session retains the login timestamp and ID in its DEAD_PROCESS slot.
        struct utmpx logout = {
            .ut_type = DEAD_PROCESS | UTMPX_DEAD_IF_CORRESPONDING_MASK,
            .ut_pid = pid,
            .ut_tv = login.ut_tv,
        };
        memcpy(logout.ut_id, login.ut_id, sizeof(logout.ut_id));
        int code = darwin_utmpx_write(container, &logout);
        if (code && code != EINVAL) {
            darwin_log("logout: %s\n", strerror(code));
        }
        dispatch_source_cancel(process);
        dispatch_release(process);
        dispatch_group_leave(server->group);
    });
    dispatch_activate(process);
    return 0;
}
