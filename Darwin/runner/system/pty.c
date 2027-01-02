#ifndef DARWIN_WORKER

#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/vfd.h"
#include "runner/process/process.h"
#include "runner/sandbox/sandbox.h"
#include "runner/shim.h"

#include <stdlib.h>
#include <sys/ttycom.h>
#include <termios.h>
#include <unistd.h>
#include <util.h>

static int shim_grantpt(int fd) {
    int result = grantpt(fd);
    if (result == 0) {
        darwin_terminal_granted(fd);
    }
    return result;
}
DARWIN_SHIM(grantpt)

static int shim_openpty(int *master, int *slave, char *name, struct termios *termios, struct winsize *size) {
    int result = openpty(master, slave, name, termios, size);
    if (result == 0) {
        darwin_terminal_opened(*slave);
    }
    return result;
}
DARWIN_SHIM(openpty)

static pid_t shim_forkpty(int *master, char *name, struct termios *termios, struct winsize *size) {
    pid_t child = forkpty(master, name, termios, size), pid = darwin_forked(child);
    if (pid < 0 && child > 0) {
        darwin_close_keep_errno(*master);
    } else if (pid == 0) {
        darwin_terminal_opened(STDIN_FILENO);
    } else if (pid > 0) {
        darwin_terminal_granted(*master);
    }
    return pid;
}
DARWIN_SHIM(forkpty)

static int shim_tcgetattr(int fd, struct termios *attributes) {
    return darwin_vfd_is_virtual(fd) ? darwin_vfd_ioctl(fd, TIOCGETA, attributes) : tcgetattr(fd, attributes);
}
DARWIN_SHIM(tcgetattr)

#endif
