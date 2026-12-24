#include "runner/system/usb.h"

#include "runner/runtime.h"
#include "runner/sandbox/sandbox.h"
#include "runner/shim.h"
#include "shared/ipc.h"
#include "shared/usb_protocol.h"
#ifdef DARWIN_WORKER
#include "worker/control.h"
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

enum {
    SLAVE_MAJOR = 16,
};

// From <IOKit/serial/ioss.h>, which the iOS SDK lacks.
#define XNU_IOSSDATALAT _IOW('T', 0, unsigned long)
#define XNU_IOSSPREEMPT _IOW('T', 1, int)
#define XNU_IOSSIOSPEED _IOW('T', 2, speed_t)

// The programs of a container reach their USB devices through this.
static int connect_usb(void) {
#ifdef DARWIN_WORKER
    worker_taint();
#endif
    return ipc_socket(&darwin_runtime, "usb.sock", false);
}
DARWIN_SHIM_AS(swipterm_usb_connect, connect_usb)

static bool transfer(int fd, void *data, size_t size, bool sending) {
    uint8_t *bytes = data;
    while (size) {
        ssize_t count = sending ? (write)(fd, bytes, size) : (read)(fd, bytes, size);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            return false;
        }
        bytes += count;
        size -= (size_t)count;
    }
    return true;
}

static bool call(int fd, usb_message_kind kind, void *request, uint32_t request_size, void *reply,
                 uint32_t reply_size) {
    usb_message message = {.kind = kind, .size = request_size};
    return transfer(fd, &message, sizeof(message), true) && transfer(fd, request, request_size, true) &&
           transfer(fd, &message, sizeof(message), false) && message.size == reply_size &&
           transfer(fd, reply, reply_size, false);
}

// MARK: - Serial ports

bool darwin_serial_port(uint32_t terminal) {
    const darwin_registry *registry = darwin_runtime.registry;
    return registry->serial_port_count && terminal < DARWIN_MAX_TERMINALS && registry->serial_ports[terminal];
}

bool darwin_serial_open(const struct stat *info, int *connection) {
    *connection = -1;
    if (!S_ISCHR(info->st_mode) || major(info->st_rdev) != SLAVE_MAJOR || !darwin_serial_port(minor(info->st_rdev))) {
        return true;
    }
    int fd = ipc_socket(&darwin_runtime, "usb.sock", false);
    if (fd < 0) {
        return false;
    }
    uint32_t terminal = minor(info->st_rdev);
    int32_t error;
    if (!call(fd, USB_SERIAL_OPEN, &terminal, sizeof(terminal), &error, sizeof(error))) {
        error = ENXIO;
    }
    if (error) {
        (close)(fd);
        errno = error;
        return false;
    }
    *connection = fd;
    return true;
}

void darwin_serial_opened(int connection) {
    if (connection >= 0) {
        int saved = errno;
        (close)(connection);
        errno = saved;
    }
}

static int control(uint32_t terminal, usb_serial_action action, uint32_t set, uint32_t clear, int *lines) {
    int fd = ipc_socket(&darwin_runtime, "usb.sock", false);
    if (fd < 0) {
        return -1;
    }
    usb_serial_control request = {terminal, action, set, clear};
    usb_serial_state state;
    if (!call(fd, USB_SERIAL_CONTROL, &request, sizeof(request), &state, sizeof(state))) {
        state.error = ENXIO;
    }
    (close)(fd);
    if (state.error) {
        return shim_fail(state.error);
    }
    if (lines) {
        *lines = (int)state.lines;
    }
    return 0;
}

static int set_attributes(uint32_t terminal, const struct termios *attributes,
                          int (^perform)(unsigned long request, void *argument)) {
    return perform(TIOCSETA, (void *)attributes) == 0 ? control(terminal, USB_SERIAL_ATTRIBUTES, 0, 0, nullptr) : -1;
}

int darwin_serial_ioctl(uint32_t terminal, unsigned long request, void *argument,
                        int (^perform)(unsigned long request, void *argument)) {
    const int lines = TIOCM_DTR | TIOCM_RTS;
    int value;
    switch (request) {
    case TIOCSETAF:
    case TIOCSETAW:
        if (control(terminal, USB_SERIAL_DRAIN, 0, 0, nullptr) != 0) {
            return -1;
        }
        if (request == TIOCSETAF) {
            value = FREAD;
            if (perform(TIOCFLUSH, &value) != 0 || control(terminal, USB_SERIAL_FLUSH, FREAD, 0, nullptr) != 0) {
                return -1;
            }
        }
        [[fallthrough]];
    case TIOCSETA:
        return set_attributes(terminal, argument, perform);
    case XNU_IOSSIOSPEED: {
        struct termios attributes;
        if (perform(TIOCGETA, &attributes) != 0) {
            return -1;
        }
        attributes.c_ispeed = attributes.c_ospeed = *(const speed_t *)argument;
        return set_attributes(terminal, &attributes, perform);
    }
    case XNU_IOSSDATALAT:
    case XNU_IOSSPREEMPT:
        return 0;
    case TIOCMGET:
        return control(terminal, USB_SERIAL_STATE, 0, 0, argument);
    case TIOCMSET:
        value = *(const int *)argument;
        return control(terminal, USB_SERIAL_LINES, (uint32_t)(value & lines), (uint32_t)(~value & lines), nullptr);
    case TIOCMBIS:
        return control(terminal, USB_SERIAL_LINES, (uint32_t)(*(const int *)argument & lines), 0, nullptr);
    case TIOCMBIC:
        return control(terminal, USB_SERIAL_LINES, 0, (uint32_t)(*(const int *)argument & lines), nullptr);
    case TIOCSDTR:
        return control(terminal, USB_SERIAL_LINES, TIOCM_DTR, 0, nullptr);
    case TIOCCDTR:
        return control(terminal, USB_SERIAL_LINES, 0, TIOCM_DTR, nullptr);
    case TIOCSBRK:
        return control(terminal, USB_SERIAL_BREAK, true, 0, nullptr);
    case TIOCCBRK:
        return control(terminal, USB_SERIAL_BREAK, false, 0, nullptr);
    case TIOCDRAIN:
        return control(terminal, USB_SERIAL_DRAIN, 0, 0, nullptr);
    case TIOCFLUSH:
        value = argument && *(const int *)argument ? *(const int *)argument : FREAD | FWRITE;
        return perform(TIOCFLUSH, &value) == 0 ? control(terminal, USB_SERIAL_FLUSH, (uint32_t)value, 0, nullptr) : -1;
    default:
        return perform(request, argument);
    }
}

int darwin_serial_send_break(uint32_t terminal) {
    enum { BREAK_TIME = 400000 };

    if (control(terminal, USB_SERIAL_BREAK, true, 0, nullptr) != 0) {
        return -1;
    }
    usleep(BREAK_TIME);
    return control(terminal, USB_SERIAL_BREAK, false, 0, nullptr);
}

// A worker has terminals of its own, whose functions do the same.
#ifndef DARWIN_WORKER
static bool serial_port(int fd, uint32_t *terminal) {
    struct stat info;
    if (!darwin_runtime.registry->serial_port_count) {
        return false;
    }
    int saved = errno;
    if (fstat(fd, &info) != 0 || !S_ISCHR(info.st_mode) || major(info.st_rdev) != SLAVE_MAJOR) {
        errno = saved;
        return false;
    }
    *terminal = minor(info.st_rdev);
    return darwin_serial_port(*terminal);
}

static int shim_ioctl(int fd, unsigned long request, ...) {
    va_list arguments;
    va_start(arguments, request);
    void *argument = va_arg(arguments, void *);
    va_end(arguments);
    uint32_t terminal;
    if (!serial_port(fd, &terminal)) {
        int result = ioctl(fd, request, argument);
        if (result == 0 && request == TIOCPTYGRANT) {
            darwin_terminal_granted(fd);
        }
        return result;
    }
    return darwin_serial_ioctl(terminal, request, argument,
                               ^(unsigned long number, void *value) { return ioctl(fd, number, value); });
}
DARWIN_SHIM(ioctl)

static int shim_tcsetattr(int fd, int action, const struct termios *attributes) {
    uint32_t terminal;
    if (!serial_port(fd, &terminal)) {
        return tcsetattr(fd, action, attributes);
    }
    switch (action & ~TCSASOFT) {
    case TCSANOW:
        return shim_ioctl(fd, TIOCSETA, attributes);
    case TCSADRAIN:
        return shim_ioctl(fd, TIOCSETAW, attributes);
    case TCSAFLUSH:
        return shim_ioctl(fd, TIOCSETAF, attributes);
    default:
        return shim_fail(EINVAL);
    }
}
DARWIN_SHIM(tcsetattr)

static int shim_tcdrain(int fd) {
    return shim_ioctl(fd, TIOCDRAIN, nullptr);
}
DARWIN_SHIM(tcdrain)

static int shim_tcflush(int fd, int queue) {
    uint32_t terminal;
    if (!serial_port(fd, &terminal)) {
        return tcflush(fd, queue);
    }
    int which = queue == TCIFLUSH ? FREAD : queue == TCOFLUSH ? FWRITE : FREAD | FWRITE;
    return shim_ioctl(fd, TIOCFLUSH, &which);
}
DARWIN_SHIM(tcflush)

static int shim_tcsendbreak(int fd, int duration) {
    uint32_t terminal;
    return serial_port(fd, &terminal) ? darwin_serial_send_break(terminal) : tcsendbreak(fd, duration);
}
DARWIN_SHIM(tcsendbreak)
#endif
