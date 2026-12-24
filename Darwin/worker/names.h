#pragma once

// Included ahead of the sources that the runner and a worker share. It makes them act on the virtual process instead of
// the one that the kernel knows. Parentheses around a name select the function of the system.

#include "worker/events.h"
#include "worker/libc.h"
#include "worker/process.h"
#include "worker/signals.h"
#include "worker/terminal.h"

#include <crt_externs.h>
#include <dispatch/dispatch.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

[[noreturn]] void guest_exit(int status);
[[noreturn]] void guest_dispatch_main(void);

#define getpid() guest_getpid()
#define getppid() guest_getppid()
#define getpgrp() guest_getpgrp()
#define getpgid(process) guest_getpgid(process)
#define getsid(process) guest_getsid(process)
#define setsid() guest_setsid()
#define setpgid(process, group) guest_setpgid(process, group)
#define kill(process, signal) guest_kill(process, signal)
#define waitpid(process, status, options) guest_waitpid(process, status, options)
#define shim_waitpid(process, status, options) guest_waitpid(process, status, options)
#define exit(status) guest_exit(status)
#define _exit(status) worker_exit(status)
#define dispatch_main() guest_dispatch_main()

#define sigaction(number, action, old) guest_sigaction(number, action, old)
#define pthread_sigmask(how, set, old) guest_sigmask(how, set, old)

#define close(fd) guest_close(fd)
#define dup2(fd, target) guest_dup2(fd, target)
#define read(fd, buffer, size) guest_read(fd, buffer, size)
#define write(fd, buffer, size) guest_write(fd, buffer, size)
#define isatty(fd) guest_isatty(fd)
#define ioctl(...) guest_ioctl(__VA_ARGS__)
#define tcgetattr(fd, termios) guest_tcgetattr(fd, termios)
#define tcsetattr(fd, action, termios) guest_tcsetattr(fd, action, termios)
#define kevent(...) guest_kevent(__VA_ARGS__)

#define getenv(name) guest_getenv(name)
