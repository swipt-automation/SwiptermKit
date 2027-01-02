#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/vfd.h"
#include "shared/host_call.h"
#include "worker/control.h"
#include "worker/process.h"
#include "worker/shim.h"
#include "worker/signals.h"
#include "worker/terminal.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <paths.h>
#include <readpassphrase.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/ttycom.h>
#include <termios.h>
#include <unistd.h>

// MARK: - Names

static int shim_ttyname_r(int fd, char *buffer, size_t size) {
    if (darwin_vfd_is_virtual(fd)) {
        return ENOTTY;
    }
    char name[TERMINAL_NAME_SIZE];
    if (!terminal_path(fd, name)) {
        int status = HOST_CALL((isatty)(fd) ? 0 : -1);
        return status < 0 ? -status : HOST_CALL(ttyname_r(fd, buffer, size));
    }
    return strlcpy(buffer, name, size) < size ? 0 : ERANGE;
}
WORKER_SHIM(ttyname_r)

static char *shim_ttyname(int fd) {
    int error = shim_ttyname_r(fd, worker_control->libc.terminal, sizeof(worker_control->libc.terminal));
    if (error) {
        errno = error;
        return nullptr;
    }
    return worker_control->libc.terminal;
}
WORKER_SHIM(ttyname)

int shim_ptsname_r(int fd, char *buffer, size_t size) {
    if (!buffer) {
        errno = EINVAL;
        return -1;
    }
    char name[TERMINAL_NAME_SIZE];
    if (terminal_slave_name(fd, name) != 0) {
        return -1;
    }
    if (strlen(name) >= size) {
        errno = ERANGE;
        return -1;
    }
    strcpy(buffer, name);
    return 0;
}
WORKER_SHIM(ptsname_r)

static char *shim_ptsname(int fd) {
    char *name = worker_control->libc.terminal;
    return shim_ptsname_r(fd, name, sizeof(worker_control->libc.terminal)) == 0 ? name : nullptr;
}
WORKER_SHIM(ptsname)

static int shim_openpty(int *master, int *slave, char *name, const struct termios *termios,
                        const struct winsize *size) {
    int primary, secondary;
    if (guest_openpty(&primary, &secondary, termios, size) != 0) {
        return -1;
    }
    *master = primary;
    *slave = secondary;
    if (name) {
        terminal_slave_name(primary, name);
    }
    return 0;
}
WORKER_SHIM(openpty)

// devname(3) searches the device directory of the host, which the sandbox hides.
static char *shim_devname_r(dev_t device, mode_t type, char *buffer, int size) {
    char name[TERMINAL_NAME_SIZE];
    if (type != S_IFCHR || !terminal_device_name(device, name)) {
        return devname_r(device, type, buffer, size);
    }
    const char *leaf = name + sizeof(_PATH_DEV) - 1;
    return strlcpy(buffer, leaf, (size_t)size) < (size_t)size ? buffer : nullptr;
}
WORKER_SHIM(devname_r)

static char *shim_devname(dev_t device, mode_t type) {
    return shim_devname_r(device, type, worker_control->libc.terminal, sizeof(worker_control->libc.terminal));
}
WORKER_SHIM(devname)

// MARK: - Passwords

static volatile sig_atomic_t received[NSIG];

static void remember_signal(int number) {
    received[number] = 1;
}

static char *read_passphrase(const char *prompt, char *buffer, size_t size, int flags) {
    static const int signals[] = {SIGALRM, SIGHUP, SIGINT, SIGPIPE, SIGQUIT, SIGTERM, SIGTSTP, SIGTTIN, SIGTTOU};

    enum { SIGNAL_COUNT = sizeof(signals) / sizeof(*signals) };

    if (!size) {
        errno = EINVAL;
        return nullptr;
    }
    for (;;) {
        struct sigaction previous[SIGNAL_COUNT], action = {.sa_handler = remember_signal};
        int input = STDIN_FILENO, output = STDERR_FILENO, terminal = -1;
        if (!(flags & RPP_STDIN)) {
            if (!HOST_CALL((int)terminal_open(_PATH_TTY, O_RDWR | O_CLOEXEC, &terminal)) || terminal < 0) {
                if (flags & RPP_REQUIRE_TTY) {
                    errno = ENOTTY;
                    return nullptr;
                }
            } else {
                input = output = terminal;
            }
        }
        for (size_t index = 0; index < SIGNAL_COUNT; ++index) {
            received[signals[index]] = 0;
            HOST_CALL(guest_sigaction(signals[index], &action, &previous[index]));
        }
        struct termios original, silent;
        bool changed = false;
        if (HOST_CALL(guest_tcgetattr(input, &original)) == 0) {
            silent = original;
            if (!(flags & RPP_ECHO_ON)) {
                silent.c_lflag &= ~(tcflag_t)(ECHO | ECHONL);
            }
            silent.c_cc[VSTATUS] = _POSIX_VDISABLE;
            changed = HOST_CALL(guest_tcsetattr(input, TCSAFLUSH | TCSASOFT, &silent)) == 0;
        }
        if (!(flags & RPP_STDIN)) {
            HOST_CALL(guest_write(output, prompt, strlen(prompt)));
        }
        char character;
        size_t length = 0;
        ssize_t count;
        while ((count = HOST_CALL(guest_read(input, &character, 1))) == 1 && character != '\n' && character != '\r') {
            if (length + 1 < size) {
                if (flags & RPP_SEVENBIT) {
                    character &= 0x7F;
                }
                if (flags & RPP_FORCELOWER) {
                    character = (char)tolower((unsigned char)character);
                }
                if (flags & RPP_FORCEUPPER) {
                    character = (char)toupper((unsigned char)character);
                }
                buffer[length++] = character;
            }
        }
        buffer[length] = '\0';
        if (changed) {
            if (!(silent.c_lflag & ECHO)) {
                HOST_CALL(guest_write(output, "\n", 1));
            }
            while (HOST_CALL(guest_tcsetattr(input, TCSAFLUSH | TCSASOFT, &original)) == -EINTR && !received[SIGTTOU]) {
            }
        }
        for (size_t index = 0; index < SIGNAL_COUNT; ++index) {
            HOST_CALL(guest_sigaction(signals[index], &previous[index], nullptr));
        }
        if (terminal >= 0) {
            HOST_CALL(shim_close(terminal));
        }
        bool restart = false;
        for (size_t index = 0; index < SIGNAL_COUNT; ++index) {
            int number = signals[index];
            if (received[number]) {
                HOST_CALL(guest_kill(worker_process.id, number));
                restart |= number == SIGTSTP || number == SIGTTIN || number == SIGTTOU;
            }
        }
        if (!restart) {
            if (count < 0) {
                errno = (int)-count;
                return nullptr;
            }
            return buffer;
        }
    }
}
WORKER_SHIM_AS(readpassphrase, read_passphrase)

static char *shim_getpass(const char *prompt) {
    char *buffer = worker_control->libc.password;
    if (!read_passphrase(prompt, buffer, sizeof(worker_control->libc.password), RPP_ECHO_OFF)) {
        *buffer = '\0';
    }
    return buffer;
}
WORKER_SHIM(getpass)
