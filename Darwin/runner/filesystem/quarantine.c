#include "runner/filesystem/filesystem.h"

#include "runner/runtime.h"
#include "runner/shim.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/xattr.h>
#include <time.h>
#include <uuid/uuid.h>

typedef struct {
    uint32_t flags;
} quarantine;

static const char attribute[] = "com.apple.quarantine";

static quarantine *shim__qtn_proc_alloc(void) {
    return calloc(1, sizeof(quarantine));
}
DARWIN_SHIM(_qtn_proc_alloc)
DARWIN_SHIM_AS(_qtn_proc_free, free)

static int shim__qtn_proc_init(quarantine *state) {
    state->flags = 0;
    return 0;
}
DARWIN_SHIM(_qtn_proc_init)

static int shim__qtn_proc_init_with_self(quarantine *state) {
    state->flags = darwin_self->quarantine;
    if (!state->flags) {
        errno = ENOATTR;
        return -1;
    }
    return 0;
}
DARWIN_SHIM(_qtn_proc_init_with_self)

static int shim__qtn_proc_set_flags(quarantine *state, uint32_t flags) {
    state->flags = flags;
    return 0;
}
DARWIN_SHIM(_qtn_proc_set_flags)

static int shim__qtn_proc_apply_to_self(const quarantine *state) {
    darwin_self->quarantine = state ? state->flags : 0;
    return 0;
}
DARWIN_SHIM(_qtn_proc_apply_to_self)

static size_t quarantine_data(uint32_t flags, char data[512]) {
    uuid_t event;
    uuid_string_t string;
    uuid_generate(event);
    uuid_unparse_upper(event, string);
    const char *agent = getprogname();
    size_t length = strcspn(agent, ";");
    return (size_t)snprintf(data, 512, "%04x;%lx;%.*s;%s", flags, (unsigned long)time(nullptr),
                            (int)(length > 255 ? 255 : length), agent, string);
}

void darwin_quarantine_created(int fd) {
    uint32_t flags = darwin_self->quarantine;
    if (flags) {
        int saved = errno;
        char data[512];
        size_t size = quarantine_data(flags, data);
        fsetxattr(fd, attribute, data, size, 0, XATTR_CREATE);
        errno = saved;
    }
}

static int shim__qtn_file_apply_to_path(const quarantine *state, const char *path) {
    if (!state) {
        return shim_removexattr(path, attribute, XATTR_NOFOLLOW) == 0 || errno == ENOATTR ? 0 : errno;
    }
    char data[512];
    size_t size = quarantine_data(state->flags, data);
    return shim_setxattr(path, attribute, data, size, 0, XATTR_NOFOLLOW) == 0 ? 0 : errno;
}
DARWIN_SHIM(_qtn_file_apply_to_path)

static int shim__qtn_file_apply_to_fd(const quarantine *state, int fd) {
    if (!state) {
        return shim_fremovexattr(fd, attribute, 0) == 0 || errno == ENOATTR ? 0 : errno;
    }
    char data[512];
    size_t size = quarantine_data(state->flags, data);
    return shim_fsetxattr(fd, attribute, data, size, 0, 0) == 0 ? 0 : errno;
}
DARWIN_SHIM(_qtn_file_apply_to_fd)
