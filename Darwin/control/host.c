#include "shared/credentials.h"
#include "shared/descriptors.h"

#include <fcntl.h>

int darwin_fd_private(int fd) {
    return fd;
}

int darwin_fd_created(int fd) {
    return fd;
}

int darwin_fd_imported(int fd) {
    return fd;
}

bool darwin_fd_visible(int fd) {
    return fcntl(fd, F_GETFD) >= 0;
}

const darwin_cred *darwin_cred_current(void) {
    return nullptr;
}
