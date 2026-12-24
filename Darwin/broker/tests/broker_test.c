#include "darwin_pty.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <poll.h>
#include <pthread.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

int posix_spawnattr_set_registered_ports_np(posix_spawnattr_t *attributes, mach_port_t ports[], uint32_t count);
int fileport_makeport(int fd, mach_port_t *port);
int fileport_makefd(mach_port_t port);
extern char **environ;

#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            fprintf(stderr, "%s:%d: %s (errno %d)\n", __func__, __LINE__, #condition, errno);                          \
            _exit(99);                                                                                                 \
        }                                                                                                              \
    } while (0)

enum { WAIT_SECONDS = 10 };

typedef struct {
    char program[32];
    int64_t argument;
    // The first ports of the payload are descriptors, the others memory entries.
    uint32_t descriptors;
} image;

// The worker side

static struct {
    mach_port_t broker;
    mach_port_t events;
    pid_t process;
    pid_t parent;
    int64_t argument;
    int fds[4];
    mach_port_t memory;
    bool clean;
    pthread_t main;
    _Atomic uint32_t caught;
    _Atomic uint32_t received;
} guest;

static void wake_handler(int) {}

static void *proxy(void *) {
    darwin_event event;
    while (!darwin_client_receive_event(guest.events, &event)) {
        if (event.kind != DARWIN_EVENT_SIGNAL) {
            continue;
        }
        int number = event.signal.number;
        if (number == SIGCONT) {
            while (thread_resume(pthread_mach_thread_np(guest.main)) == KERN_SUCCESS) {}
        }
        if (guest.caught & sigmask(number)) {
            atomic_fetch_or(&guest.received, sigmask(number));
            pthread_kill(guest.main, SIGUSR2);
        } else if (number == SIGSTOP) {
            thread_suspend(pthread_mach_thread_np(guest.main));
        } else if (number == SIGTSTP || number == SIGTTIN || number == SIGTTOU) {
            thread_suspend(pthread_mach_thread_np(guest.main));
            darwin_client_stopped(guest.broker, number, event.signal.sequence);
        } else if (number != SIGCHLD && number != SIGCONT && number != SIGWINCH && number != SIGINFO) {
            bool recycle;
            darwin_client_exit(guest.broker, number, false, &recycle);
            _exit(0);
        }
    }
    return nullptr;
}

static void catch_signal(int number) {
    atomic_fetch_or(&guest.caught, sigmask(number));
    darwin_signal_state state = {.caught = guest.caught};
    CHECK(!darwin_client_set_signal_state(guest.broker, &state));
}

static void await_signal(int number) {
    for (int count = 0; !(guest.received & sigmask(number)); ++count) {
        CHECK(count < WAIT_SECONDS * 1000);
        usleep(1000);
    }
    atomic_fetch_and(&guest.received, ~sigmask(number));
}

typedef struct {
    image image;
    mach_port_t ports[5];
    darwin_payload payload;
} launch;

static void prepare(launch *launch, const char *program, int64_t argument, const int *fds, size_t count,
                    mach_port_t memory) {
    memset(launch, 0, sizeof(*launch));
    strlcpy(launch->image.program, program, sizeof(launch->image.program));
    launch->image.argument = argument;
    launch->image.descriptors = (uint32_t)count;
    for (size_t index = 0; index < count; ++index) {
        CHECK(fileport_makeport(fds[index], &launch->ports[index]) == 0);
    }
    if (memory) {
        launch->ports[count] = memory;
    }
    launch->payload = (darwin_payload){.data = &launch->image,
                                       .size = sizeof(launch->image),
                                       .ports = launch->ports,
                                       .port_count = count + (memory != 0)};
}

static void finish(launch *launch) {
    for (size_t index = 0; index < launch->image.descriptors; ++index) {
        mach_port_deallocate(mach_task_self(), launch->ports[index]);
    }
}

static int start(const char *program, int64_t argument, const int *fds, size_t count, pid_t *process) {
    launch launch;
    prepare(&launch, program, argument, fds, count, MACH_PORT_NULL);
    int error = darwin_client_fork(guest.broker, &launch.payload, process);
    finish(&launch);
    return error;
}

static int wait_for(pid_t process, int options) {
    pid_t found;
    int status, error;
    while ((error = darwin_client_wait(guest.broker, process, options, &found, &status)) == EINTR) {}
    CHECK(!error && found == process);
    return status;
}

static int program_exit(void) {
    return (int)guest.argument;
}

static int program_tainted_exit(void) {
    guest.clean = false;
    return 0;
}

static int program_crash(void) {
    _exit(0);
}

static int program_sleep(void) {
    sleep(WAIT_SECONDS * 2);
    return 0;
}

static int program_children(void) {
    pid_t child, found;
    int status;
    catch_signal(SIGCHLD);
    CHECK(darwin_client_wait(guest.broker, -1, WNOHANG, &found, &status) == ECHILD);
    CHECK(!start("exit", 7, nullptr, 0, &child));
    await_signal(SIGCHLD);
    CHECK(!darwin_client_wait(guest.broker, -1, WNOHANG, &found, &status));
    CHECK(found == child && WIFEXITED(status) && WEXITSTATUS(status) == 7);

    CHECK(!start("crash", 0, nullptr, 0, &child));
    status = wait_for(child, 0);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);

    CHECK(!start("sleep", 0, nullptr, 0, &child));
    CHECK(!darwin_client_wait(guest.broker, child, WNOHANG, &found, &status) && found == 0);
    CHECK(!darwin_client_kill(guest.broker, child, SIGSTOP));
    status = wait_for(child, WUNTRACED);
    CHECK(WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP);
    CHECK(!darwin_client_wait(guest.broker, child, WNOHANG | WUNTRACED, &found, &status) && found == 0);
    CHECK(!darwin_client_kill(guest.broker, child, SIGCONT));
    status = wait_for(child, WCONTINUED);
    CHECK(WIFCONTINUED(status));
    CHECK(!darwin_client_kill(guest.broker, child, SIGTERM));
    status = wait_for(child, 0);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);

    CHECK(!start("sleep", 0, nullptr, 0, &child));
    CHECK(!darwin_client_kill(guest.broker, child, SIGKILL));
    status = wait_for(child, 0);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    CHECK(darwin_client_kill(guest.broker, child, 0) == ESRCH);

    darwin_signal_state ignoring = {.no_child_wait = true};
    CHECK(!darwin_client_set_signal_state(guest.broker, &ignoring));
    CHECK(!start("exit", 1, nullptr, 0, &child));
    CHECK(darwin_client_wait(guest.broker, child, 0, &found, &status) == ECHILD);
    return 0;
}

static int program_grandchild(void) {
    darwin_process_info info;
    do {
        usleep(1000);
        CHECK(!darwin_client_process_info(guest.broker, 0, &info));
    } while (info.parent != 1);
    CHECK(write(guest.fds[0], &info.process, sizeof(info.process)) == sizeof(info.process));
    return 0;
}

static int program_leave_child(void) {
    pid_t child;
    CHECK(!start("grandchild", 0, guest.fds, 1, &child));
    return 0;
}

static int program_orphans(void) {
    int pipes[2];
    pid_t child, orphan;
    CHECK(pipe(pipes) == 0);
    CHECK(!start("leave_child", 0, &pipes[1], 1, &child));
    close(pipes[1]);
    CHECK(wait_for(child, 0) == 0);
    CHECK(read(pipes[0], &orphan, sizeof(orphan)) == sizeof(orphan) && orphan != child);
    CHECK(read(pipes[0], &orphan, sizeof(orphan)) == 0);
    int status;
    CHECK(darwin_client_wait(guest.broker, -1, 0, &child, &status) == ECHILD);
    return 0;
}

static int program_read_memory(void) {
    vm_address_t address = 0;
    CHECK(vm_map(mach_task_self(), &address, vm_page_size, 0, VM_FLAGS_ANYWHERE, guest.memory, 0, true, VM_PROT_DEFAULT,
                 VM_PROT_DEFAULT, VM_INHERIT_COPY) == KERN_SUCCESS);
    CHECK(strcmp((char *)address, "snapshot") == 0);
    return 0;
}

static int program_memory(void) {
    vm_address_t address;
    CHECK(vm_allocate(mach_task_self(), &address, vm_page_size, VM_FLAGS_ANYWHERE) == KERN_SUCCESS);
    strcpy((char *)address, "snapshot");
    memory_object_size_t size = vm_page_size;
    mach_port_t entry;
    CHECK(mach_make_memory_entry_64(mach_task_self(), &size, address, VM_PROT_DEFAULT | MAP_MEM_VM_COPY, &entry,
                                    MACH_PORT_NULL) == KERN_SUCCESS);
    strcpy((char *)address, "changed");
    launch launch;
    pid_t child;
    prepare(&launch, "read_memory", 0, nullptr, 0, entry);
    CHECK(!darwin_client_fork(guest.broker, &launch.payload, &child));
    CHECK(wait_for(child, 0) == 0);
    return 0;
}

static int program_after_exec(void) {
    darwin_process_info info;
    CHECK(!darwin_client_process_info(guest.broker, 0, &info));
    CHECK(info.process == guest.argument && info.parent == guest.parent);
    catch_signal(SIGALRM);
    await_signal(SIGALRM);
    return 42;
}

static int program_exec(void) {
    uint64_t value, interval;
    char byte;
    CHECK(read(guest.fds[0], &byte, 1) == 0);
    CHECK(!darwin_client_set_timer(guest.broker, 300000, 0, &value, &interval) && value == 0);
    launch launch;
    prepare(&launch, "after_exec", guest.process, nullptr, 0, MACH_PORT_NULL);
    CHECK(!darwin_client_exec_prepare(guest.broker, &launch.payload));
    CHECK(!darwin_client_exec_commit(guest.broker));
    _exit(0);
}

static darwin_event next_event(mach_port_t port) {
    darwin_event event;
    CHECK(!darwin_client_receive_event(port, &event) && event.kind == DARWIN_EVENT_WATCH);
    return event;
}

static int program_handoff(void) {
    int pipes[2];
    pid_t child;
    CHECK(pipe(pipes) == 0);
    CHECK(!start("exec", 0, pipes, 1, &child));
    mach_port_t port;
    CHECK(mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port) == KERN_SUCCESS);
    mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND);
    CHECK(darwin_client_watch_process(guest.broker, 99999, NOTE_EXIT, 1, port) == ESRCH);
    CHECK(!darwin_client_watch_process(guest.broker, child, NOTE_EXEC | NOTE_EXIT | NOTE_EXITSTATUS, 5, port));
    close(pipes[1]);
    darwin_event event = next_event(port);
    CHECK(event.watch.id == 5 && event.watch.process == child && event.watch.flags == NOTE_EXEC);
    event = next_event(port);
    CHECK(event.watch.flags == (NOTE_EXIT | NOTE_EXITSTATUS));
    CHECK(WIFEXITED(event.watch.data) && WEXITSTATUS(event.watch.data) == 42);
    CHECK(!darwin_client_watch_process(guest.broker, child, NOTE_EXIT, 6, port));
    event = next_event(port);
    CHECK(event.watch.id == 6 && event.watch.flags == NOTE_EXIT);
    CHECK(wait_for(child, 0) == W_EXITCODE(42, 0));
    return 0;
}

static int program_repeat(void) {
    for (int count = 0; count < 20; ++count) {
        pid_t child;
        CHECK(!start(guest.argument ? "tainted_exit" : "exit", 0, nullptr, 0, &child));
        CHECK(wait_for(child, 0) == 0);
    }
    return 0;
}

static int program_limit(void) {
    pid_t children[2], refused;
    CHECK(!start("sleep", 0, nullptr, 0, &children[0]) && !start("sleep", 0, nullptr, 0, &children[1]));
    CHECK(start("exit", 0, nullptr, 0, &refused) == EAGAIN);
    for (int index = 0; index < 2; ++index) {
        CHECK(!darwin_client_kill(guest.broker, children[index], SIGKILL));
        wait_for(children[index], 0);
    }
    CHECK(!start("exit", 0, nullptr, 0, &children[0]));
    CHECK(wait_for(children[0], 0) == 0);
    return 0;
}

static darwin_pty_handle terminal;

static size_t read_terminal(char *text, size_t size) {
    size_t count = 0;
    CHECK(!darwin_client_pty_read(guest.broker, &terminal, guest.fds[0], text, size, false, false, &count));
    return count;
}

static void expect_line(const char *expected) {
    char text[256] = {};
    size_t size = read_terminal(text, sizeof(text));
    if (size != strlen(expected) || memcmp(text, expected, size) != 0) {
        fprintf(stderr, "expected \"%s\", got \"%s\"\n", expected, text);
        _exit(98);
    }
}

static void say(const char *text) {
    CHECK(!darwin_client_pty_prepare_write(guest.broker, &terminal, guest.process, false));
    CHECK(write(guest.fds[0], text, strlen(text)) == (ssize_t)strlen(text));
}

static bool kernel_readable(int fd, int timeout) {
    struct pollfd entry = {.fd = fd, .events = POLLIN};
    return poll(&entry, 1, timeout) == 1;
}

static void control_terminal(darwin_pty_control control) {
    CHECK(!darwin_client_pty_control(guest.broker, &terminal, &control, true));
}

static int program_background_read(void) {
    CHECK(!darwin_client_pty_identify(guest.broker, guest.fds[0], &terminal));
    expect_line("job\n");
    return 5;
}

static int program_background_write(void) {
    CHECK(!darwin_client_set_group(guest.broker, 0, 0));
    CHECK(!darwin_client_pty_identify(guest.broker, guest.fds[0], &terminal));
    CHECK(!darwin_client_pty_prepare_write(guest.broker, &terminal, guest.process, false));
    return 0;
}

static int program_survivor(void) {
    CHECK(!darwin_client_pty_identify(guest.broker, guest.fds[0], &terminal));
    catch_signal(SIGHUP);
    for (int count = 0; darwin_client_pty_prepare_write(guest.broker, &terminal, guest.process, false) != EIO;
         ++count) {
        CHECK(count < WAIT_SECONDS * 1000);
        usleep(1000);
    }
    char text[8];
    CHECK(read_terminal(text, sizeof(text)) == 0);
    CHECK(write(guest.fds[1], "ok", 2) == 2);
    return 0;
}

static int program_terminal(void) {
    char text[64];
    size_t size;
    CHECK(!darwin_client_pty_identify(guest.broker, guest.fds[0], &terminal));
    say("line?\n");
    expect_line("ac\n");
    CHECK(read_terminal(text, sizeof(text)) == 0);
    CHECK(!darwin_client_pty_readable(guest.broker, &terminal, guest.fds[0]));

    catch_signal(SIGALRM);
    uint64_t value, interval;
    CHECK(!darwin_client_set_timer(guest.broker, 50000, 0, &value, &interval));
    CHECK(darwin_client_pty_read(guest.broker, &terminal, guest.fds[0], text, sizeof(text), false, false, &size) ==
          EINTR);
    CHECK(darwin_client_pty_read(guest.broker, &terminal, guest.fds[0], text, sizeof(text), true, false, &size) ==
          EAGAIN);
    say("interrupted\n");
    expect_line("hello\n");

    pid_t child;
    CHECK(!start("background_read", 0, guest.fds, 1, &child));
    CHECK(!darwin_client_set_group(guest.broker, child, child));
    int status = wait_for(child, WUNTRACED);
    CHECK(WIFSTOPPED(status) && WSTOPSIG(status) == SIGTTIN);
    say("job?\n");
    while (!kernel_readable(guest.fds[0], 100)) {}
    CHECK(darwin_client_pty_readable(guest.broker, &terminal, guest.fds[0]));
    control_terminal((darwin_pty_control){.action = DARWIN_PTY_SET_FOREGROUND, .group = child});
    CHECK(!darwin_client_kill(guest.broker, -child, SIGCONT));
    CHECK(wait_for(child, 0) == W_EXITCODE(5, 0));

    CHECK(!start("sleep", 0, nullptr, 0, &child));
    CHECK(!darwin_client_set_group(guest.broker, child, child));
    control_terminal((darwin_pty_control){.action = DARWIN_PTY_SET_FOREGROUND, .group = child});
    say("break?\n");
    status = wait_for(child, 0);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGINT);
    control_terminal((darwin_pty_control){.action = DARWIN_PTY_SET_FOREGROUND, .group = guest.process});
    CHECK(kernel_readable(guest.fds[0], 1000));
    CHECK(!darwin_client_pty_readable(guest.broker, &terminal, guest.fds[0]));
    CHECK(!kernel_readable(guest.fds[0], 0));

    struct termios termios;
    darwin_pty_page_termios(terminal.page, &termios);
    termios.c_lflag |= TOSTOP;
    control_terminal((darwin_pty_control){.action = DARWIN_PTY_SET_TERMIOS, .argument = TCSANOW, .termios = termios});
    CHECK(!start("background_write", 0, guest.fds, 1, &child));
    CHECK(!darwin_client_set_group(guest.broker, child, child));
    status = wait_for(child, WUNTRACED);
    CHECK(WIFSTOPPED(status) && WSTOPSIG(status) == SIGTTOU);
    CHECK(!darwin_client_kill(guest.broker, child, SIGKILL));
    wait_for(child, 0);
    CHECK(!start("survivor", 0, guest.fds, 2, &child));
    CHECK(!darwin_client_set_group(guest.broker, child, child));
    return 0;
}

static int program_writer(void) {
    CHECK(!darwin_client_pty_identify(guest.broker, guest.fds[0], &terminal));
    static char bytes[1 << 20];
    memset(bytes, 'x', sizeof(bytes));
    for (size_t offset = 0; offset < sizeof(bytes);) {
        ssize_t size = write(guest.fds[0], bytes + offset, sizeof(bytes) - offset);
        CHECK(size > 0);
        offset += (size_t)size;
    }
    return 0;
}

static size_t read_master(const darwin_pty_handle *master, int fd, char *text, size_t size) {
    size_t count = 0;
    CHECK(!darwin_client_pty_read(guest.broker, master, fd, text, size, false, false, &count));
    return count;
}

static int program_openpty(void) {
    darwin_pty_handle master, first, second, found;
    int master_fd, first_fd, second_fd;
    char text[BUFSIZ];
    size_t size;
    pid_t session;
    CHECK(!darwin_client_pty_open_master(guest.broker, nullptr, nullptr, &master_fd, &master));
    CHECK(darwin_client_pty_read(guest.broker, &master, master_fd, text, sizeof(text), true, false, &size) == EAGAIN);
    CHECK(darwin_client_pty_open_slave(guest.broker, 0, true, &first_fd, &first) == ENXIO);
    CHECK(!darwin_client_pty_open_slave(guest.broker, master.endpoint.pty, true, &first_fd, &first));
    CHECK(!darwin_client_pty_open_slave(guest.broker, master.endpoint.pty, true, &second_fd, &second));
    CHECK(first.endpoint.endpoint != second.endpoint.endpoint);
    int copy = dup(first_fd);
    CHECK(!darwin_client_pty_identify(guest.broker, copy, &found) &&
          found.endpoint.endpoint == first.endpoint.endpoint);
    close(copy);
    CHECK(darwin_client_pty_identify(guest.broker, STDERR_FILENO, &found) == ENOTTY);
    CHECK(vm_protect(mach_task_self(), (vm_address_t)first.page, vm_page_size, false, VM_PROT_DEFAULT) != KERN_SUCCESS);

    CHECK(write(first_fd, "hi\n", 3) == 3);
    CHECK(kernel_readable(master_fd, 1000) && darwin_client_pty_readable(guest.broker, &master, master_fd));
    CHECK(read_master(&master, master_fd, text, sizeof(text)) == 4 && memcmp(text, "hi\r\n", 4) == 0);
    CHECK(!darwin_client_pty_readable(guest.broker, &master, master_fd) && !kernel_readable(master_fd, 0));

    close(second_fd);
    close(first_fd);
    CHECK(kernel_readable(master_fd, 1000));
    CHECK(read_master(&master, master_fd, text, sizeof(text)) == 0);
    CHECK(!darwin_client_pty_open_slave(guest.broker, master.endpoint.pty, true, &first_fd, &first));
    CHECK(!darwin_client_pty_readable(guest.broker, &master, master_fd));

    pid_t child;
    CHECK(!start("writer", 0, &first_fd, 1, &child));
    size_t total = 0;
    while (total < 1 << 20) {
        total += read_master(&master, master_fd, text, sizeof(text));
    }
    CHECK(total == 1 << 20 && wait_for(child, 0) == 0);

    struct winsize window = {.ws_row = 40, .ws_col = 100};
    darwin_pty_control control = {.action = DARWIN_PTY_SET_WINDOW, .window = window};
    CHECK(!darwin_client_pty_control(guest.broker, &master, &control, false));
    struct winsize current;
    darwin_pty_page_window(first.page, &current);
    CHECK(memcmp(&window, &current, sizeof(window)) == 0);

    struct termios termios;
    darwin_pty_page_termios(first.page, &termios);
    cfmakeraw(&termios);
    control = (darwin_pty_control){.action = DARWIN_PTY_SET_TERMIOS, .argument = TCSAFLUSH, .termios = termios};
    CHECK(!darwin_client_pty_control(guest.broker, &first, &control, false));
    CHECK(write(master_fd, "\x03\r", 2) == 2);
    CHECK(kernel_readable(first_fd, 1000) && darwin_client_pty_readable(guest.broker, &first, first_fd));
    CHECK(!darwin_client_pty_read(guest.broker, &first, first_fd, text, sizeof(text), false, false, &size));
    CHECK(size == 2 && memcmp(text, "\x03\r", 2) == 0);

    close(master_fd);
    CHECK(kernel_readable(first_fd, 1000));
    CHECK(!darwin_client_pty_read(guest.broker, &first, first_fd, text, sizeof(text), false, false, &size));
    CHECK(size == 0);
    CHECK(darwin_client_pty_prepare_write(guest.broker, &first, guest.process, false) == EIO);
    CHECK(darwin_client_set_session(guest.broker, &session) == EPERM);
    return 0;
}

static const char sign_error[] = "the slice is unknown";
static const char start_error[] = "the module is missing";

static int program_sign(void) {
    struct stat source, copy;
    int fd = open("/bin/ls", O_RDONLY);
    darwin_prepared_image prepared = {};
    darwin_prepared_image rejected = {};
    char *message = nullptr;
    CHECK(fd >= 0 && !darwin_client_sign_prepare(guest.broker, fd, 64, 128, 16384, &prepared, &message) && !message);
    CHECK(prepared.fd >= 0 && prepared.image_id != 0 && prepared.slot_base != 0 && prepared.slot_size >= 16384);
    CHECK(!fstat(fd, &source) && !fstat(prepared.fd, &copy) && source.st_ino == copy.st_ino);
    CHECK(darwin_client_sign_prepare(guest.broker, fd, 0, 0, 16384, &rejected, &message) == EINVAL);
    CHECK(message && !strcmp(message, sign_error));
    free(message);
    close(prepared.fd);
    close(fd);
    return 0;
}

static const struct {
    const char *name;
    int (*run)(void);
} programs[] = {
    {"sign", program_sign},
    {"exit", program_exit},
    {"tainted_exit", program_tainted_exit},
    {"crash", program_crash},
    {"sleep", program_sleep},
    {"children", program_children},
    {"grandchild", program_grandchild},
    {"leave_child", program_leave_child},
    {"orphans", program_orphans},
    {"read_memory", program_read_memory},
    {"memory", program_memory},
    {"after_exec", program_after_exec},
    {"exec", program_exec},
    {"handoff", program_handoff},
    {"repeat", program_repeat},
    {"limit", program_limit},
    {"background_read", program_background_read},
    {"background_write", program_background_write},
    {"survivor", program_survivor},
    {"terminal", program_terminal},
    {"writer", program_writer},
    {"openpty", program_openpty},
};

static const char worker_data[] = "/run";

static void *follow_host(void *) {
    int queue = kqueue();
    struct kevent event;
    EV_SET(&event, getppid(), EVFILT_PROC, EV_ADD, NOTE_EXIT, 0, nullptr);
    kevent(queue, &event, 1, &event, 1, nullptr);
    _exit(0);
}

static int run_worker(bool broken) {
    pthread_t follower;
    CHECK(!pthread_create(&follower, nullptr, follow_host, nullptr));
    mach_port_t *ports;
    mach_msg_type_number_t count;
    CHECK(mach_ports_lookup(mach_task_self(), &ports, &count) == KERN_SUCCESS && count > 0);
    mach_port_t bootstrap = ports[0], control;
    darwin_worker_identity identity = {.pid = getpid()};
    char data[sizeof(worker_data)];
    CHECK(!darwin_client_hello(bootstrap, &identity, &control, data, sizeof(data)));
    CHECK(strcmp(data, worker_data) == 0);
    if (broken) {
        return darwin_client_start_failed(bootstrap, ENOEXEC, start_error);
    }
    struct sigaction action = {.sa_handler = wake_handler};
    sigaction(SIGUSR2, &action, nullptr);
    guest.main = pthread_self();
    for (;;) {
        CHECK(!darwin_client_idle(bootstrap));
        darwin_assignment assignment;
        if (darwin_client_receive_assignment(control, &assignment)) {
            return 0;
        }
        const image *image = assignment.data;
        guest.broker = assignment.broker;
        guest.process = assignment.process;
        guest.parent = assignment.parent;
        guest.argument = image->argument;
        guest.clean = true;
        guest.caught = guest.received = 0;
        for (size_t index = 0; index < image->descriptors; ++index) {
            guest.fds[index] = fileport_makefd(assignment.ports[index]);
            CHECK(guest.fds[index] >= 0);
        }
        if (assignment.port_count > image->descriptors) {
            guest.memory = assignment.ports[image->descriptors];
            assignment.ports[image->descriptors] = MACH_PORT_NULL;
        }
        uint32_t descriptors = image->descriptors;
        int (*run)(void) = nullptr;
        for (size_t index = 0; index < sizeof(programs) / sizeof(*programs); ++index) {
            if (strcmp(programs[index].name, image->program) == 0) {
                run = programs[index].run;
            }
        }
        darwin_client_assignment_dispose(&assignment);
        CHECK(run);
        if (darwin_client_ready(guest.broker, &guest.events)) {
            _exit(0);
        }
        pthread_t thread;
        CHECK(!pthread_create(&thread, nullptr, proxy, nullptr));
        int status = run();
        for (uint32_t index = 0; index < descriptors; ++index) {
            close(guest.fds[index]);
        }
        bool recycle;
        CHECK(!darwin_client_exit(guest.broker, W_EXITCODE(status, 0), guest.clean, &recycle));
        if (!recycle) {
            _exit(0);
        }
        mach_port_mod_refs(mach_task_self(), guest.events, MACH_PORT_RIGHT_RECEIVE, -1);
        pthread_join(thread, nullptr);
        mach_port_deallocate(mach_task_self(), guest.broker);
    }
}

// The host side

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    darwin_broker *broker;
    char executable[PATH_MAX];
    pid_t workers[1024];
    bool broken;
    int launches;
    int start_error;
    pid_t exited;
    int status;
    bool eof;
} host;

static void worker_launch(void *context, uint64_t worker, mach_port_t bootstrap) {
    host *host = context;
    posix_spawnattr_t attributes;
    posix_spawnattr_init(&attributes);
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT);
    posix_spawnattr_set_registered_ports_np(&attributes, &bootstrap, 1);
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addinherit_np(&actions, STDERR_FILENO);
    char *const arguments[] = {host->executable, host->broken ? "broken-worker" : "worker", nullptr};
    pid_t process;
    CHECK(posix_spawn(&process, host->executable, &actions, &attributes, arguments, environ) == 0);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attributes);
    mach_port_deallocate(mach_task_self(), bootstrap);
    pthread_mutex_lock(&host->lock);
    host->workers[worker] = process;
    ++host->launches;
    pthread_mutex_unlock(&host->lock);
}

static void worker_kill(void *context, uint64_t worker) {
    kill(((host *)context)->workers[worker], SIGKILL);
}

static void worker_ended(void *context, uint64_t worker) {
    int status;
    waitpid(((host *)context)->workers[worker], &status, 0);
}

static void process_started(void *context, pid_t, int error, const char *message) {
    host *host = context;
    CHECK(!error || (host->broken && message && strstr(message, start_error)));
    pthread_mutex_lock(&host->lock);
    host->start_error = error;
    pthread_cond_broadcast(&host->changed);
    pthread_mutex_unlock(&host->lock);
}

static void process_ended(void *, pid_t) {}

static void process_used(void *, const char *, uint64_t, uint64_t) {}

static void process_exited(void *context, pid_t process, int status) {
    host *host = context;
    pthread_mutex_lock(&host->lock);
    host->exited = process;
    host->status = status;
    pthread_cond_broadcast(&host->changed);
    pthread_mutex_unlock(&host->lock);
}

static void pty_changed(void *context, uint32_t, darwin_pty_event events) {
    host *host = context;
    pthread_mutex_lock(&host->lock);
    host->eof |= !!(events & DARWIN_PTY_EVENT_EOF);
    pthread_cond_broadcast(&host->changed);
    pthread_mutex_unlock(&host->lock);
}

static int sign(void *, int source_fd, off_t slice_offset, size_t slice_size, int *fd_out, uint8_t digest_out[32],
                char **error_message) {
    if (slice_offset != 64 || slice_size != 128) {
        *error_message = strdup(sign_error);
        return EINVAL;
    }
    if (digest_out) {
        memset(digest_out, 0x42, 32);
    }
    *fd_out = dup(source_fd);
    return *fd_out < 0 ? errno : 0;
}

static void open_host(host *host, size_t idle, size_t maximum, bool broken) {
    memset(host, 0, sizeof(*host));
    host->broken = broken;
    pthread_mutex_init(&host->lock, nullptr);
    pthread_cond_init(&host->changed, nullptr);
    uint32_t size = sizeof(host->executable);
    CHECK(_NSGetExecutablePath(host->executable, &size) == 0);
    darwin_broker_options options = {
        .idle_workers = idle,
        .max_processes = maximum,
        .callbacks = {worker_launch, worker_kill, worker_ended, process_started, process_ended, process_exited,
                      pty_changed},
        .sign = sign,
        .process_used = process_used,
        .context = host,
        .worker_data = worker_data,
        .worker_data_size = sizeof(worker_data),
    };
    CHECK(!darwin_broker_create(&options, &host->broker));
}

static pid_t spawn(host *host, const char *program, int64_t argument, uint32_t pty, const int *fds, size_t count) {
    launch launch;
    pid_t process;
    prepare(&launch, program, argument, fds, count, MACH_PORT_NULL);
    CHECK(!darwin_broker_spawn(host->broker, &launch.payload, pty, &process));
    finish(&launch);
    return process;
}

static void expect_success(host *host, const char *name, pid_t process) {
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += WAIT_SECONDS;
    pthread_mutex_lock(&host->lock);
    while (host->exited != process) {
        if (pthread_cond_timedwait(&host->changed, &host->lock, &deadline)) {
            fprintf(stderr, "%s: timed out\n", name);
            exit(1);
        }
    }
    int status = host->status;
    pthread_mutex_unlock(&host->lock);
    if (status) {
        fprintf(stderr, "%s: status %#x\n", name, status);
        exit(1);
    }
    printf("ok %s\n", name);
}

static void run(host *host, const char *program, int64_t argument) {
    expect_success(host, program, spawn(host, program, argument, 0, nullptr, 0));
}

static void expect_output(host *host, uint32_t pty, const char *expected) {
    char text[256] = {};
    size_t size = 0;
    for (int count = 0; size < strlen(expected); ++count) {
        ssize_t result = darwin_pty_read(host->broker, pty, text + size, strlen(expected) - size);
        if (result == -EAGAIN) {
            CHECK(count < WAIT_SECONDS * 1000);
            usleep(1000);
            continue;
        }
        CHECK(result > 0);
        size += (size_t)result;
    }
    if (strcmp(text, expected) != 0) {
        fprintf(stderr, "expected \"%s\", got \"%s\"\n", expected, text);
        exit(1);
    }
}

static void type(host *host, uint32_t pty, const char *text) {
    CHECK(darwin_pty_write(host->broker, pty, text, strlen(text)) == (ssize_t)strlen(text));
}

static void run_terminal(host *host) {
    uint32_t pty;
    int fds[2], pipes[2];
    CHECK(!darwin_pty_create(host->broker, nullptr, nullptr, &pty));
    CHECK(!darwin_pty_open_slave(host->broker, pty, &fds[0]));
    CHECK(pipe(pipes) == 0);
    fds[1] = pipes[1];
    pid_t process = spawn(host, "terminal", 0, pty, fds, 2);
    close(fds[0]);
    close(fds[1]);
    expect_output(host, pty, "line?\r\n");
    type(host, pty,
         "ab\x7f"
         "c\n\x04");
    expect_output(host, pty, "ab\b \bc\r\n^D\b\b");
    expect_output(host, pty, "interrupted\r\n");
    type(host, pty, "hello\n");
    expect_output(host, pty, "hello\r\njob?\r\n");
    type(host, pty, "job\n");
    expect_output(host, pty, "job\r\nbreak?\r\n");
    type(host, pty, "gone\n");
    usleep(20000);
    type(host, pty, "\x03");
    expect_success(host, "terminal", process);
    char text[256];
    ssize_t size;
    for (int count = 0; (size = darwin_pty_read(host->broker, pty, text, sizeof(text))) != 0; ++count) {
        CHECK(count < WAIT_SECONDS * 1000);
        if (size < 0) {
            usleep(1000);
        }
    }
    CHECK(host->eof);
    CHECK(read(pipes[0], text, 2) == 2 && memcmp(text, "ok", 2) == 0);
    printf("ok revoke\n");
    darwin_pty_close(host->broker, pty);
}

static int count_launches(host *host) {
    pthread_mutex_lock(&host->lock);
    int launches = host->launches;
    pthread_mutex_unlock(&host->lock);
    return launches;
}

// Workers that cannot start are not launched over and over, and a process that needs one learns why.
static void run_broken(void) {
    static host host;
    open_host(&host, 4, 32, true);
    for (int attempt = 0; attempt < 2; ++attempt) {
        spawn(&host, "children", 0, 0, nullptr, 0);
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += WAIT_SECONDS;
        pthread_mutex_lock(&host.lock);
        while (!host.start_error) {
            CHECK(!pthread_cond_timedwait(&host.changed, &host.lock, &deadline));
        }
        CHECK(host.start_error == ENOEXEC);
        host.start_error = 0;
        pthread_mutex_unlock(&host.lock);
        usleep(200000);
        int launches = count_launches(&host);
        CHECK(launches <= 4 + 5 * (attempt + 1));
        usleep(200000);
        CHECK(count_launches(&host) == launches);
    }
    darwin_broker_destroy(host.broker);
    printf("ok broken workers\n");
}

int main(int argc, char **argv) {
    if (argc > 1 && strstr(argv[1], "worker")) {
        return run_worker(strcmp(argv[1], "broken-worker") == 0);
    }
    setvbuf(stdout, nullptr, _IOLBF, 0);
    static host host;
    open_host(&host, 4, 32, false);
    run(&host, "children", 0);
    run(&host, "orphans", 0);
    run(&host, "memory", 0);
    run(&host, "handoff", 0);
    run(&host, "sign", 0);
    int before = host.launches;
    run(&host, "repeat", 0);
    CHECK(host.launches < before + 5);
    before = host.launches;
    run(&host, "repeat", 1);
    CHECK(host.launches >= before + 15);
    run(&host, "openpty", 0);
    run_terminal(&host);
    darwin_broker_destroy(host.broker);
    open_host(&host, 1, 3, false);
    run(&host, "limit", 0);
    darwin_broker_destroy(host.broker);
    run_broken();
    printf("all passed\n");
    return 0;
}
