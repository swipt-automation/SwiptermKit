#include "shared/socket_address.h"

#include "shared/host_call.h"
#include "shared/namespace.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/un.h>
#include <unistd.h>

extern int __pthread_chdir(const char *path);
extern int __pthread_fchdir(int fd);

int darwin_socket_address_set(const char *socket_directory, const char *host, darwin_socket_address *out) {
    *out = (darwin_socket_address){};
    struct sockaddr_un *un = (struct sockaddr_un *)&out->storage;
    un->sun_family = AF_UNIX;
    if (strlen(host) < sizeof(un->sun_path)) {
        strcpy(un->sun_path, host);
    } else if (!*socket_directory) {
        const char *name = strrchr(host, '/') + 1;
        if (strlcpy(un->sun_path, name, sizeof(un->sun_path)) >= sizeof(un->sun_path)) {
            return ENAMETOOLONG;
        }
        strlcpy(out->directory, host, (size_t)(name - host) + 1);
    } else {
        // XNU follows the last symlink for AF_UNIX bind as well as connect.
        HOST_CALL(snprintf(un->sun_path, sizeof(un->sun_path), "%s/u%016llx", socket_directory, path_inode(host)));
        int status = HOST_CALL(symlink(host, un->sun_path));
        if (status != 0) {
            if (status != -EEXIST) {
                return -status;
            }
            char target[PATH_MAX];
            ssize_t n = HOST_CALL(readlink(un->sun_path, target, sizeof(target)));
            if (n < 0 || (size_t)n != strlen(host) || memcmp(target, host, (size_t)n)) {
                return n < 0 ? (int)-n : EADDRINUSE;
            }
        }
    }
    out->length = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + strlen(un->sun_path) + 1);
    un->sun_len = (uint8_t)out->length;
    return 0;
}

bool darwin_socket_address_enter(const darwin_socket_address *address) {
    return !*address->directory || __pthread_chdir(address->directory) == 0;
}

void darwin_socket_address_leave(const darwin_socket_address *address) {
    if (*address->directory) {
        HOST_CALL(__pthread_fchdir(-1));
    }
}
