#ifndef DARWIN_PTY_H
#define DARWIN_PTY_H

#include "darwin_broker.h"

#include <stdatomic.h>
#include <sys/ioctl.h>
#include <termios.h>

// Of slave_in_avail: darwin_client_pty_available asks the broker.
enum : uint32_t { DARWIN_PTY_PENDING = UINT32_MAX };

typedef struct {
    _Atomic uint32_t sequence;
    _Atomic uint32_t input_flags;
    _Atomic uint32_t output_flags;
    _Atomic uint32_t control_flags;
    _Atomic uint32_t local_flags;
    _Atomic uint32_t input_speed;
    _Atomic uint32_t output_speed;
    _Atomic uint8_t characters[NCCS];
    _Atomic uint64_t window;

    _Atomic pid_t foreground;
    _Atomic pid_t session;
    _Atomic uint32_t slave_in_avail;
    _Atomic uint32_t master_out_avail;
    _Atomic uint32_t master_eof;
    _Atomic uint32_t master_closed;
    _Atomic uint32_t revoked_gen;
    _Atomic uint32_t slave_epoch;
    _Atomic uint32_t master_epoch;
    // The permissions of the slave device.
    _Atomic uint32_t mode;
    // How many seconds draining takes at most, or 0.
    _Atomic uint32_t drain_wait;
} darwin_pty_page;

// Host side of a terminal whose master is not a descriptor.

// NULL arguments select the defaults of the system.
int darwin_pty_create(darwin_broker *broker, const struct termios *termios, const struct winsize *size,
                      uint32_t *pty_out);
void darwin_pty_close(darwin_broker *broker, uint32_t pty);
// Returns a new open file description of the slave side, which the caller owns.
int darwin_pty_open_slave(darwin_broker *broker, uint32_t pty, int *fd_out);
// Returns the terminal that a descriptor from darwin_pty_open_slave belongs to, or 0.
uint32_t darwin_pty_of_slave(darwin_broker *broker, int fd);
// Returns 0 at end of file and -EAGAIN when there is no output. DARWIN_PTY_EVENT_OUTPUT is not repeated until then.
ssize_t darwin_pty_read(darwin_broker *broker, uint32_t pty, void *buffer, size_t size);
// Returns the number of bytes accepted, or -EAGAIN until DARWIN_PTY_EVENT_WRITABLE.
ssize_t darwin_pty_write(darwin_broker *broker, uint32_t pty, const void *buffer, size_t size);
int darwin_pty_set_size(darwin_broker *broker, uint32_t pty, const struct winsize *size);
int darwin_pty_get_termios(darwin_broker *broker, uint32_t pty, struct termios *termios);
int darwin_pty_set_termios(darwin_broker *broker, uint32_t pty, const struct termios *termios);

// The functions below are for workers. They return 0 or an errno value.

typedef struct {
    uint32_t pty;
    uint32_t endpoint;
    uint32_t revoked_gen;
    bool master;
} darwin_pty_endpoint;

typedef struct {
    darwin_pty_endpoint endpoint;
    const darwin_pty_page *page;
} darwin_pty_handle;

typedef enum : uint32_t {
    DARWIN_PTY_SET_TERMIOS,
    DARWIN_PTY_SET_WINDOW,
    DARWIN_PTY_SET_FOREGROUND,
    DARWIN_PTY_SET_CONTROLLING,
    DARWIN_PTY_DROP_CONTROLLING,
    DARWIN_PTY_DRAIN,
    DARWIN_PTY_FLUSH,
    DARWIN_PTY_FLOW,
    // Of TIOCSTI: the argument is a character that the slave gets as if it was typed.
    DARWIN_PTY_TYPE,
    // Of TIOCSIG: the argument is a signal for the foreground process group.
    DARWIN_PTY_SIGNAL,
    // Of TIOCEXCL and TIOCNXCL: the argument tells which.
    DARWIN_PTY_SET_EXCLUSIVE,
    // Of TIOCPKT, TIOCUCNTL, TIOCEXT and TIOCSDRAINWAIT: the argument is the value.
    DARWIN_PTY_SET_PACKET,
    DARWIN_PTY_SET_USER_CONTROL,
    DARWIN_PTY_SET_EXTERNAL,
    DARWIN_PTY_SET_DRAIN_WAIT,
    // Of UIOCCMD: the argument is the command.
    DARWIN_PTY_USER_COMMAND,
} darwin_pty_action;

typedef struct {
    darwin_pty_action action;
    // TCSANOW, TCSADRAIN or TCSAFLUSH; TCIFLUSH, TCOFLUSH or TCIOFLUSH; TCOOFF, TCOON, TCIOFF or TCION.
    int argument;
    pid_t group;
    struct winsize window;
    struct termios termios;
} darwin_pty_control;

void darwin_pty_page_termios(const darwin_pty_page *page, struct termios *termios);
void darwin_pty_page_window(const darwin_pty_page *page, struct winsize *size);

int darwin_client_pty_open_master(mach_port_t broker, const struct termios *termios, const struct winsize *size,
                                  int *fd_out, darwin_pty_handle *handle);
// Opens the controlling terminal when `pty` is 0.
// Only a privileged process opens a terminal that is in exclusive use.
int darwin_client_pty_open_slave(mach_port_t broker, uint32_t pty, bool no_controlling, bool privileged, int *fd_out,
                                 darwin_pty_handle *handle);
// Returns ENOTTY when `fd` is not a terminal.
int darwin_client_pty_identify(mach_port_t broker, int fd, darwin_pty_handle *handle);
// Returns the endpoint of the master, which no other terminal gets, or ENXIO when there is none.
int darwin_client_pty_find_master(mach_port_t broker, uint32_t pty, uint32_t *endpoint);
void darwin_client_pty_release(darwin_pty_handle *handle);
// `blocked` tells whether the calling thread blocks SIGTTIN, or SIGTTOU in the functions that follow.
int darwin_client_pty_read(mach_port_t broker, const darwin_pty_handle *handle, int fd, void *buffer, size_t size,
                           bool nonblocking, bool blocked, size_t *size_out);
// Must succeed before a worker writes to a slave descriptor. `group` is the process group of the caller.
int darwin_client_pty_prepare_write(mach_port_t broker, const darwin_pty_handle *handle, pid_t group, bool blocked);
int darwin_client_pty_control(mach_port_t broker, const darwin_pty_handle *handle, const darwin_pty_control *control,
                              bool blocked);
// Return ENOENT when the terminal does not exist.
int darwin_client_pty_get_mode(mach_port_t broker, uint32_t pty, mode_t *mode);
int darwin_client_pty_set_mode(mach_port_t broker, uint32_t pty, mode_t mode);
// Returns how many bytes a read would get.
uint32_t darwin_client_pty_available(mach_port_t broker, const darwin_pty_handle *handle);
// Tells whether a descriptor that polls as readable is, after it discards markers of input that is gone.
bool darwin_client_pty_readable(mach_port_t broker, const darwin_pty_handle *handle, int fd);

#endif
