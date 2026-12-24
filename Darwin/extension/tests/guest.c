// Runs inside a container.

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <pthread.h>
#include <mach/mach.h>
#include <mach-o/loader.h>
#include <regex.h>
#include <setjmp.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <util.h>
#include <wchar.h>

extern char **environ;

#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            dprintf(2, "%s:%d: %s (errno %d)\n", __func__, __LINE__, #condition, errno);                               \
            _exit(99);                                                                                                 \
        }                                                                                                              \
    } while (0)

static const char *self;

static int wait_for(pid_t process) {
    int status;
    pid_t found;
    while ((found = waitpid(process, &status, 0)) < 0 && errno == EINTR) {}
    CHECK(found == process);
    return status;
}

static void expect_exit(pid_t process, int code) {
    int status = wait_for(process);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != code) {
        dprintf(2, "status %#x\n", status);
        _exit(98);
    }
}

static size_t read_all(int fd, char *buffer, size_t capacity) {
    size_t size = 0;
    ssize_t count;
    while (size < capacity && (count = read(fd, buffer + size, capacity - size)) != 0) {
        CHECK(count > 0 || errno == EINTR);
        size += count > 0 ? (size_t)count : 0;
    }
    return size;
}

// MARK: - Forks

static int initialized = 41;

static void test_memory(void) {
    int local = 1;
    char *heap = malloc(3 << 20);
    memset(heap, 'p', 3 << 20);
    char *shared = mmap(nullptr, 65536, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
    char *private = mmap(nullptr, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    char *closed = mmap(nullptr, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    CHECK(shared != MAP_FAILED && private != MAP_FAILED && closed != MAP_FAILED);
    private[0] = closed[7] = 'p';
    CHECK(mprotect(closed, 65536, PROT_NONE) == 0);
    char *constant = mmap(nullptr, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    constant[3] = 'p';
    CHECK(mprotect(constant, 65536, PROT_READ) == 0);
    int file = open(self, O_RDONLY);
    char *mapped = mmap(nullptr, 16384, PROT_READ, MAP_PRIVATE, file, 0);
    CHECK(mapped != MAP_FAILED && close(file) == 0);
    char magic = mapped[0];
    pid_t parent = getpid(), child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        CHECK(constant[3] == 'p' && mapped[0] == magic);
        CHECK(mprotect(constant, 65536, PROT_READ | PROT_WRITE) == 0);
        CHECK(mprotect(mapped, 16384, PROT_READ | PROT_WRITE) == 0);
        constant[3] = 'c';
        ++mapped[0];
        CHECK(getppid() == parent && getpid() != parent);
        CHECK(local == 1 && initialized == 41 && heap[(3 << 20) - 1] == 'p' && private[0] == 'p');
        CHECK(mprotect(closed, 65536, PROT_READ) == 0 && closed[7] == 'p');
        local = 2;
        initialized = 7;
        memset(heap, 'c', 3 << 20);
        private[0] = shared[0] = 'c';
        free(heap);
        for (int index = 0; index < 10000; ++index) {
            char *block = malloc((size_t)index % 5000 + 1);
            block[0] = 'x';
            free(block);
        }
        munmap(private, 65536);
        exit(5);
    }
    expect_exit(child, 5);
    CHECK(local == 1 && initialized == 41 && heap[0] == 'p' && heap[(3 << 20) - 1] == 'p');
    CHECK(private[0] == 'p' && shared[0] == 'c' && constant[3] == 'p' && mapped[0] == magic);
    // The parent's pages stay writable.
    memset(heap, 'q', 3 << 20);
    CHECK(mprotect(closed, 65536, PROT_READ | PROT_WRITE) == 0 && closed[7] == 'p');
    pid_t nested = fork();
    if (nested == 0) {
        pid_t inner = fork();
        if (inner == 0) {
            _exit(heap[1] == 'q' ? 11 : 12);
        }
        expect_exit(inner, 11);
        _exit(13);
    }
    expect_exit(nested, 13);
}

static void test_stdio(void) {
    int fds[2];
    CHECK(pipe(fds) == 0);
    FILE *stream = fdopen(fds[1], "w");
    CHECK(stream);
    fprintf(stream, "both ");
    pid_t child = fork();
    if (child == 0) {
        fprintf(stream, "child ");
        exit(0);
    }
    expect_exit(child, 0);
    child = fork();
    if (child == 0) {
        fprintf(stream, "never ");
        _exit(0);
    }
    expect_exit(child, 0);
    fprintf(stream, "parent");
    CHECK(fclose(stream) == 0);
    char text[64] = {};
    read_all(fds[0], text, sizeof(text));
    CHECK(strcmp(text, "both child both parent") == 0);
    close(fds[0]);

    stream = tmpfile();
    CHECK(stream && fputs("one\ntwo\nthree\n", stream) >= 0);
    rewind(stream);
    size_t length;
    char *line = fgetln(stream, &length);
    CHECK(line && length == 4 && ungetc('X', stream) == 'X');
    child = fork();
    if (child == 0) {
        char buffer[16];
        CHECK(fgets(buffer, sizeof(buffer), stream) && strcmp(buffer, "Xtwo\n") == 0);
        CHECK((line = fgetln(stream, &length)) && length == 6 && memcmp(line, "three\n", 6) == 0);
        exit(3);
    }
    expect_exit(child, 3);
    char buffer[16];
    CHECK(fgets(buffer, sizeof(buffer), stream) && strcmp(buffer, "Xtwo\n") == 0);
    fclose(stream);

    stream = popen("read x; echo \"<$x>\"; exit 4", "r+");
    CHECK(stream && fputs("word\n", stream) >= 0 && fflush(stream) == 0);
    CHECK(fgets(buffer, sizeof(buffer), stream) && strcmp(buffer, "<word>\n") == 0);
    int status = pclose(stream);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 4);
    status = system("kill -TERM $$");
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);
}

static void test_jumps(void) {
    static jmp_buf plain;
    static sigjmp_buf masked;
    volatile int passes = 0;
    int value = setjmp(plain);
    if (value == 0) {
        ++passes;
        longjmp(plain, 0);
    }
    CHECK(value == 1 && passes == 1);
    volatile double kept = 1.5;
    value = sigsetjmp(masked, 1);
    if (value == 0) {
        pid_t child = fork();
        if (child == 0) {
            sigset_t set;
            sigemptyset(&set);
            sigaddset(&set, SIGUSR1);
            sigprocmask(SIG_BLOCK, &set, nullptr);
            siglongjmp(masked, 9);
        }
        expect_exit(child, 21);
        siglongjmp(masked, 4);
    }
    sigset_t set;
    sigprocmask(SIG_BLOCK, nullptr, &set);
    CHECK(!sigismember(&set, SIGUSR1) && kept == 1.5);
    if (value == 9) {
        _exit(21);
    }
    CHECK(value == 4);
}

static void test_descriptors(void) {
    char path[] = "/tmp/descriptors.XXXXXX";
    int fd = mkostemp(path, O_CLOEXEC);
    CHECK(fd >= 0 && write(fd, "abcdef", 6) == 6 && lseek(fd, 0, SEEK_SET) == 0);
    int high = fcntl(fd, F_DUPFD, 90);
    CHECK(high >= 90);
    pid_t child = fork();
    if (child == 0) {
        char two[2];
        CHECK(fcntl(fd, F_GETFD) == FD_CLOEXEC && fcntl(high, F_GETFD) == 0);
        CHECK(read(high, two, 2) == 2 && memcmp(two, "ab", 2) == 0);
        _exit(0);
    }
    expect_exit(child, 0);
    CHECK(lseek(fd, 0, SEEK_CUR) == 2);
    unlink(path);
    close(fd);
    close(high);

    // The worker of these tests keeps this one for itself.
    enum { HIDDEN = 3 };

    void (*close_from)(int) = dlsym(RTLD_DEFAULT, "closefrom");
    CHECK(close_from);
    close_from(HIDDEN);
    fd = open("/dev/null", O_RDWR);
    CHECK(fd > HIDDEN);
    CHECK(fcntl(HIDDEN, F_GETFD) == -1 && errno == EBADF);
    CHECK(dup2(fd, HIDDEN) == -1 && errno == EBADF);
    CHECK(close(HIDDEN) == -1 && errno == EBADF);
    DIR *directory = opendir("/dev/fd");
    CHECK(directory);
    for (struct dirent *entry; (entry = readdir(directory));) {
        CHECK(strcmp(entry->d_name, "3") != 0);
    }
    closedir(directory);
    close(fd);
}

static void test_devices(void) {
    static const struct {
        const char *path;
        dev_t device;
    } devices[] = {{"/dev/ptmx", makedev(15, 0)}, {"/dev/tty", makedev(2, 0)}};

    for (size_t index = 0; index < 2; ++index) {
        struct stat info, link;
        CHECK(stat(devices[index].path, &info) == 0 && lstat(devices[index].path, &link) == 0);
        CHECK(S_ISCHR(info.st_mode) && info.st_rdev == devices[index].device && info.st_ino != 0);
        CHECK(link.st_ino == info.st_ino && access(devices[index].path, R_OK | W_OK) == 0);
        DIR *directory = opendir("/dev");
        CHECK(directory);
        struct dirent *entry;
        while ((entry = readdir(directory)) && strcmp(entry->d_name, devices[index].path + 5) != 0) {}
        CHECK(entry && entry->d_type == DT_CHR && entry->d_ino == info.st_ino);
        closedir(directory);
    }
    int master = open("/dev/ptmx", O_RDWR | O_NOCTTY);
    CHECK(master >= 0 && grantpt(master) == 0 && unlockpt(master) == 0);
    const char *name = ptsname(master);
    struct stat info;
    CHECK(name && stat(name, &info) == 0 && S_ISCHR(info.st_mode) && info.st_ino != 0);
    close(master);
    CHECK(open("/dev/tty", O_RDWR) == -1 && errno == ENXIO);
}

static void test_sockets(void) {
    // Fits an address, unlike its path outside of the container.
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    snprintf(address.sun_path, sizeof(address.sun_path), "/tmp/%080d", 7);
    socklen_t length = (socklen_t)SUN_LEN(&address);
    unlink(address.sun_path);
    char before[PATH_MAX], after[PATH_MAX];
    CHECK(chdir("/usr") == 0 && getcwd(before, sizeof(before)));
    int server = socket(AF_UNIX, SOCK_STREAM, 0), client = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(bind(server, (struct sockaddr *)&address, length) == 0 && listen(server, 1) == 0);
    struct stat info;
    CHECK(stat(address.sun_path, &info) == 0 && S_ISSOCK(info.st_mode));
    CHECK(connect(client, (struct sockaddr *)&address, length) == 0);
    int peer = accept(server, nullptr, nullptr);
    char byte = 0;
    CHECK(peer >= 0 && write(client, "x", 1) == 1 && read(peer, &byte, 1) == 1 && byte == 'x');
    unlink(address.sun_path);

    int receiver = socket(AF_UNIX, SOCK_DGRAM, 0), sender = socket(AF_UNIX, SOCK_DGRAM, 0);
    CHECK(bind(receiver, (struct sockaddr *)&address, length) == 0);
    CHECK(sendto(sender, "y", 1, 0, (struct sockaddr *)&address, length) == 1);
    CHECK(read(receiver, &byte, 1) == 1 && byte == 'y');
    struct iovec vector = {.iov_base = "z", .iov_len = 1};
    struct msghdr message = {.msg_name = &address, .msg_namelen = length, .msg_iov = &vector, .msg_iovlen = 1};
    CHECK(sendmsg(sender, &message, 0) == 1 && read(receiver, &byte, 1) == 1 && byte == 'z');
    unlink(address.sun_path);
    client = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(connect(client, (struct sockaddr *)&address, length) == -1 && errno == ENOENT);
    CHECK(getcwd(after, sizeof(after)) && strcmp(before, after) == 0);
}

extern kern_return_t bootstrap_look_up(mach_port_t bootstrap, const char *name, mach_port_t *port);

static void test_services(void) {
    // Without a broker for services, those of the host remain.
    mach_port_t port = MACH_PORT_NULL;
    CHECK(bootstrap_look_up(bootstrap_port, "com.apple.system.notification_center", &port) == KERN_SUCCESS);
    CHECK(MACH_PORT_VALID(port));
    CHECK(bootstrap_look_up(bootstrap_port, "com.swipterm.missing", &port) != KERN_SUCCESS);
}

enum : size_t { STREAM_SIZE = 128 << 10 };

static void test_pipes(void) {
    enum { WRITERS = 6 };

    int fds[WRITERS][2];
    pid_t writers[WRITERS];
    for (int index = 0; index < WRITERS; ++index) {
        CHECK(pipe(fds[index]) == 0);
        writers[index] = fork();
        CHECK(writers[index] >= 0);
        if (writers[index] == 0) {
            char *block = malloc(STREAM_SIZE);
            memset(block, 'a' + index, STREAM_SIZE);
            for (size_t done = 0; done < STREAM_SIZE;) {
                ssize_t count = write(fds[index][1], block + done, STREAM_SIZE - done);
                CHECK(count > 0);
                done += (size_t)count;
            }
            exit(index);
        }
        close(fds[index][1]);
    }
    char *received = malloc(STREAM_SIZE + 1);
    for (int index = WRITERS - 1; index >= 0; --index) {
        CHECK(read_all(fds[index][0], received, STREAM_SIZE + 1) == STREAM_SIZE);
        for (size_t offset = 0; offset < STREAM_SIZE; ++offset) {
            CHECK(received[offset] == 'a' + index);
        }
        close(fds[index][0]);
    }
    for (int index = 0; index < WRITERS; ++index) {
        expect_exit(writers[index], index);
    }
}

static pthread_key_t key;

static void test_library(void) {
    CHECK(pthread_key_create(&key, nullptr) == 0 && pthread_setspecific(key, "value") == 0);
    regex_t expression;
    CHECK(regcomp(&expression, "^a(b+)c$", REG_EXTENDED) == 0);
    CHECK(setlocale(LC_ALL, "en_US.UTF-8"));
    CHECK(setenv("GUEST", "parent", 1) == 0);
    DIR *directory = opendir("/usr");
    CHECK(directory && readdir(directory));
    long position = telldir(directory);
    struct dirent *entry = readdir(directory);
    CHECK(entry);
    char name[256];
    strlcpy(name, entry->d_name, sizeof(name));
    seekdir(directory, position);
    srandom(5);
    long first = random();
    srandom(5);
    pid_t child = fork();
    if (child == 0) {
        regmatch_t matches[2];
        CHECK(strcmp(pthread_getspecific(key), "value") == 0);
        CHECK(regexec(&expression, "abbbc", 2, matches, 0) == 0 && matches[1].rm_eo == 4);
        CHECK(strcmp(setlocale(LC_CTYPE, nullptr), "en_US.UTF-8") == 0 && MB_CUR_MAX > 1);
        wchar_t wide;
        CHECK(mbrtowc(&wide, "\xe4\xb8\xad", 3, nullptr) == 3 && wide == 0x4e2d);
        CHECK(strcmp(getenv("GUEST"), "parent") == 0 && setenv("GUEST", "child", 1) == 0);
        CHECK((entry = readdir(directory)) && strcmp(entry->d_name, name) == 0);
        CHECK(random() == first);
        regfree(&expression);
        closedir(directory);
        exit(0);
    }
    expect_exit(child, 0);
    CHECK(strcmp(getenv("GUEST"), "parent") == 0 && random() == first);
    regfree(&expression);
    closedir(directory);
}

static void test_random(void) {
    CHECK(rand() == 16807);
    CHECK(random() == 1804289383);
    srand48(1);
    double value = drand48();
    CHECK(value > 0.0416303447 && value < 0.0416303448);
}

// MARK: - Replacing the program

static void ignore_signal(int) {}

static void quit(void) {
    dprintf(1, "atexit");
}

static void test_exec(void) {
    int fds[2];
    CHECK(pipe(fds) == 0);
    pid_t child = fork();
    if (child == 0) {
        int kept = fcntl(fds[1], F_DUPFD, 50), closed = fcntl(fds[1], F_DUPFD_CLOEXEC, 60);
        CHECK(kept == 50 && closed == 60);
        dup2(fds[1], 1);
        close(fds[0]);
        close(fds[1]);
        printf("unflushed");
        atexit(quit);
        setlocale(LC_ALL, "en_US.UTF-8");
        srandom(9);
        optind = 7;
        signal(SIGUSR1, SIG_IGN);
        signal(SIGUSR2, ignore_signal);
        sigset_t set;
        sigemptyset(&set);
        sigaddset(&set, SIGHUP);
        sigprocmask(SIG_BLOCK, &set, nullptr);
        raise(SIGHUP);
        alarm(100);
        umask(027);
        chdir("/usr");
        char pid[16];
        snprintf(pid, sizeof(pid), "%d", getpid());
        execl(self, self, "exec-target", pid, "", nullptr);
        _exit(97);
    }
    close(fds[1]);
    char text[128] = {};
    read_all(fds[0], text, sizeof(text) - 1);
    if (strcmp(text, "started") != 0) {
        dprintf(2, "exec wrote: %s\n", text);
        _exit(96);
    }
    expect_exit(child, 31);
    close(fds[0]);
    CHECK(execl("/nonexistent", "x", nullptr) < 0 && errno == ENOENT);
}

static int exec_target(char **arguments) {
    CHECK(getpid() == atoi(arguments[0]) && *arguments[1] == '\0');
    CHECK(fcntl(50, F_GETFD) == 0 && fcntl(60, F_GETFD) < 0);
    CHECK(strcmp(setlocale(LC_ALL, nullptr), "C") == 0 && random() == 1804289383 && optind == 1);
    struct sigaction action;
    CHECK(sigaction(SIGUSR1, nullptr, &action) == 0 && action.sa_handler == SIG_IGN);
    CHECK(sigaction(SIGUSR2, nullptr, &action) == 0 && action.sa_handler == SIG_DFL);
    sigset_t set;
    CHECK(sigprocmask(SIG_BLOCK, nullptr, &set) == 0 && sigismember(&set, SIGHUP));
    CHECK(sigpending(&set) == 0 && sigismember(&set, SIGHUP));
    unsigned left = alarm(0);
    CHECK(left > 90 && left <= 100);
    CHECK(umask(0) == 027);
    char directory[MAXPATHLEN];
    CHECK(getcwd(directory, sizeof(directory)) && strcmp(directory, "/usr") == 0);
    CHECK(strcmp(getenv("NODE_OPTIONS"), "--jitless") == 0);
    CHECK(write(1, "started", 7) == 7);
    return 31;
}

static void *idle_thread(void *) {
    pause();
    return nullptr;
}

static void test_threads_exec(void) {
    int fds[2];
    CHECK(pipe(fds) == 0);
    pid_t child = fork();
    if (child == 0) {
        pthread_t thread;
        CHECK(pthread_create(&thread, nullptr, idle_thread, nullptr) == 0);
        test_exec();
        CHECK(execl("/usr", "x", nullptr) < 0 && errno == EACCES);
        dup2(fds[1], 1);
        close(0);
        execl("/bin/sh", "sh", "-c", "[ -e /dev/fd/0 ] || echo moved", nullptr);
        _exit(97);
    }
    close(fds[1]);
    int queue = kqueue();
    struct kevent event;
    EV_SET(&event, child, EVFILT_PROC, EV_ADD, NOTE_EXEC | NOTE_EXIT | NOTE_EXITSTATUS, 0, nullptr);
    CHECK(kevent(queue, &event, 1, nullptr, 0, nullptr) == 0);
    char text[16] = {};
    read_all(fds[0], text, sizeof(text) - 1);
    CHECK(strcmp(text, "moved\n") == 0);
    uint32_t seen = 0;
    while (!(seen & NOTE_EXIT)) {
        CHECK(kevent(queue, nullptr, 0, &event, 1, nullptr) == 1 && event.ident == (uintptr_t)child);
        seen |= event.fflags;
    }
    CHECK((seen & NOTE_EXEC) && event.data == 0);
    expect_exit(child, 0);
    close(queue);
    close(fds[0]);
}

static void test_spawn(void) {
    int fds[2];
    CHECK(pipe(fds) == 0);
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, fds[1], 1);
    posix_spawn_file_actions_addclose(&actions, fds[0]);
    posix_spawnattr_t attributes;
    posix_spawnattr_init(&attributes);
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_CLOEXEC_DEFAULT);
    posix_spawnattr_setpgroup(&attributes, 0);
    pid_t child;
    char *const arguments[] = {"sh", "-c", "echo $$; ps -o pgid= -p $$; ls /dev/fd | wc -l", nullptr};
    CHECK(posix_spawn(&child, "/bin/sh", &actions, &attributes, arguments, environ) == 0);
    close(fds[1]);
    char text[128] = {};
    read_all(fds[0], text, sizeof(text) - 1);
    expect_exit(child, 0);
    int process, group;
    CHECK(sscanf(text, "%d %d", &process, &group) == 2 && process == child && group == child);
    CHECK(posix_spawn(&child, "/nonexistent", nullptr, nullptr, arguments, environ) == ENOENT);
    posix_spawnattr_destroy(&attributes);
    posix_spawn_file_actions_destroy(&actions);
    close(fds[0]);
}

// MARK: - Signals

static volatile sig_atomic_t caught;
static volatile pid_t sender;
static volatile pid_t forked;

static void count_signal(int, siginfo_t *info, void *) {
    ++caught;
    sender = info->si_pid;
}

static void fork_signal(int) {
    forked = fork();
    ++caught;
}

static void handle(int number, void (*handler)(int, siginfo_t *, void *), int flags) {
    struct sigaction action = {.sa_sigaction = handler, .sa_flags = SA_SIGINFO | flags};
    CHECK(sigaction(number, &action, nullptr) == 0);
}

static void test_signals(void) {
    int fds[2];
    CHECK(pipe(fds) == 0);
    handle(SIGUSR1, count_signal, 0);
    pid_t parent = getpid(), child = fork();
    if (child == 0) {
        usleep(50000);
        kill(parent, SIGUSR1);
        usleep(50000);
        kill(parent, SIGUSR2);
        usleep(50000);
        write(fds[1], "x", 1);
        kill(getpid(), SIGSTOP);
        pause();
    }
    char byte;
    CHECK(read(fds[0], &byte, 1) < 0 && errno == EINTR && caught == 1 && sender == child);
    handle(SIGUSR2, count_signal, SA_RESTART);
    CHECK(read(fds[0], &byte, 1) == 1 && byte == 'x' && caught == 2);

    int status;
    CHECK(waitpid(child, &status, WUNTRACED) == child && WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP);
    CHECK(kill(child, SIGCONT) == 0 && waitpid(child, &status, WCONTINUED) == child);
    CHECK(kill(child, SIGSTOP) == 0);
    CHECK(waitpid(child, &status, WUNTRACED) == child && WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP);
    CHECK(kill(child, SIGCONT) == 0);
    CHECK(waitpid(child, &status, WCONTINUED) == child && WIFCONTINUED(status));
    CHECK(waitpid(child, &status, WNOHANG) == 0);
    CHECK(kill(child, SIGTERM) == 0);
    status = wait_for(child);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);

    sigset_t blocked, previous;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGCHLD);
    sigprocmask(SIG_BLOCK, &blocked, &previous);
    handle(SIGCHLD, count_signal, 0);
    caught = 0;
    child = fork();
    if (child == 0) {
        _exit(0);
    }
    while (!caught) {
        CHECK(sigsuspend(&previous) < 0 && errno == EINTR);
    }
    CHECK(sender == child);
    expect_exit(child, 0);
    sigprocmask(SIG_SETMASK, &previous, nullptr);

    child = fork();
    if (child == 0) {
        *(volatile int *)8 = 1;
    }
    status = wait_for(child);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
    child = fork();
    if (child == 0) {
        abort();
    }
    status = wait_for(child);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
    child = fork();
    if (child == 0) {
        for (;;) {}
    }
    CHECK(kill(child, SIGKILL) == 0);
    status = wait_for(child);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    CHECK(kill(child, 0) < 0 && errno == ESRCH);

    caught = 0;
    handle(SIGALRM, count_signal, 0);
    ualarm(20000, 0);
    CHECK(pause() < 0 && errno == EINTR && caught == 1);
    close(fds[0]);
    close(fds[1]);
}

static void test_signal_fork(void) {
    signal(SIGUSR1, fork_signal);
    register uint64_t integer __asm__("x25") = 0x1234;
    register double floating __asm__("d9") = 2.25;
    __asm__ volatile("" : "+r"(integer), "+w"(floating));
    for (int round = 0; round < 5; ++round) {
        caught = 0;
        CHECK(kill(getpid(), SIGUSR1) == 0);
        CHECK(caught == 1);
        __asm__ volatile("" : "+r"(integer), "+w"(floating));
        CHECK(integer == 0x1234 && floating == 2.25);
        sigset_t set;
        CHECK(sigprocmask(SIG_BLOCK, nullptr, &set) == 0 && !sigismember(&set, SIGUSR1) && !sigismember(&set, SIGUSR2));
        if (forked == 0) {
            caught = 0;
            handle(SIGUSR2, count_signal, 0);
            raise(SIGUSR2);
            _exit(caught == 1 ? 17 : 18);
        }
        expect_exit(forked, 17);
    }
}

static pid_t callback_child = -1;

static int fork_callback(const struct dirent *) {
    if (callback_child < 0) {
        callback_child = fork();
        CHECK(callback_child >= 0);
    }
    return 1;
}

static int compare_fork(const void *left, const void *right) {
    fork_callback(nullptr);
    return *(const int *)left - *(const int *)right;
}

// Forks below frames of the runner and of the system.
static void test_callbacks(void) {
    struct dirent **entries;
    int count = scandir("/usr", &entries, fork_callback, alphasort);
    CHECK(count > 2);
    if (callback_child == 0) {
        _exit(count > 2 ? 14 : 15);
    }
    expect_exit(callback_child, 14);
    callback_child = -1;
    int numbers[] = {3, 1, 2};
    qsort(numbers, 3, sizeof(int), compare_fork);
    CHECK(numbers[0] == 1 && numbers[2] == 3);
    if (callback_child == 0) {
        _exit(15);
    }
    expect_exit(callback_child, 15);

    // The library runs its constructor while the loader holds its lock.
    void *library = dlopen("/opt/library.dylib", RTLD_NOW);
    CHECK(library);
    pid_t *child = dlsym(library, "constructor_child");
    CHECK(child && *child >= 0);
    if (*child == 0) {
        CHECK(dlopen("/usr/lib/libz.1.dylib", RTLD_NOW));
        _exit(16);
    }
    expect_exit(*child, 16);
}

static void test_events(void) {
    int queue = kqueue(), fds[2];
    CHECK(queue >= 0 && pipe(fds) == 0);
    pid_t child = fork();
    if (child == 0) {
        CHECK(fcntl(queue, F_GETFD) < 0);
        char byte;
        CHECK(read(fds[0], &byte, 1) == 1);
        _exit(6);
    }
    struct kevent changes[3], events[4];
    signal(SIGUSR1, SIG_IGN);
    EV_SET(&changes[0], child, EVFILT_PROC, EV_ADD, NOTE_EXIT | NOTE_EXITSTATUS, 0, &queue);
    EV_SET(&changes[1], SIGUSR1, EVFILT_SIGNAL, EV_ADD, 0, 0, nullptr);
    EV_SET(&changes[2], 1, EVFILT_TIMER, EV_ADD | EV_ONESHOT, 0, 10000, nullptr);
    CHECK(kevent(queue, changes, 3, nullptr, 0, nullptr) == 0);
    struct timespec none = {};
    CHECK(kevent(queue, nullptr, 0, events, 4, &none) == 0);
    kill(getpid(), SIGUSR1);
    CHECK(kevent(queue, nullptr, 0, events, 4, nullptr) == 1 && events[0].filter == EVFILT_SIGNAL &&
          events[0].data == 1);
    CHECK(write(fds[1], "x", 1) == 1);
    CHECK(kevent(queue, nullptr, 0, events, 4, nullptr) == 1 && events[0].filter == EVFILT_PROC);
    CHECK(events[0].ident == (uintptr_t)child && events[0].udata == &queue && (events[0].fflags & NOTE_EXIT));
    CHECK(events[0].data == 6 << 8);
    expect_exit(child, 6);
    EV_SET(&changes[0], child, EVFILT_PROC, EV_ADD, NOTE_EXIT, 0, nullptr);
    CHECK(kevent(queue, changes, 1, nullptr, 0, nullptr) < 0 && errno == ESRCH);
    close(queue);
    close(fds[0]);
    close(fds[1]);
}

static void expect_signals(int queue, int number, int count) {
    struct kevent event;
    struct timespec limit = {.tv_sec = count ? 5 : 0};
    int result = kevent(queue, nullptr, 0, &event, 1, &limit);
    CHECK(result == (count != 0));
    if (count) {
        CHECK(event.ident == (uintptr_t)number && event.filter == EVFILT_SIGNAL && event.data == count);
    }
}

static void test_signal_events(void) {
    int queue = kqueue(), other = kqueue();
    CHECK(queue >= 0 && other >= 0);
    struct kevent change;
    sigset_t blocked, pending;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGUSR2);
    CHECK(sigprocmask(SIG_BLOCK, &blocked, nullptr) == 0);
    handle(SIGUSR1, count_signal, 0);
    signal(SIGHUP, SIG_IGN);
    static const int numbers[] = {SIGUSR1, SIGUSR2, SIGHUP, SIGWINCH};
    for (size_t index = 0; index < 4; ++index) {
        EV_SET(&change, numbers[index], EVFILT_SIGNAL, EV_ADD | EV_DISABLE, 0, 0, nullptr);
        CHECK(kevent(queue, &change, 1, nullptr, 0, nullptr) == 0);
        pid_t child = fork();
        if (child == 0) {
            _exit(kill(getppid(), numbers[index]));
        }
        expect_exit(child, 0);
        CHECK(kill(getpid(), numbers[index]) == 0);
        expect_signals(queue, numbers[index], 0);
        EV_SET(&change, numbers[index], EVFILT_SIGNAL, EV_ENABLE, 0, 0, nullptr);
        CHECK(kevent(queue, &change, 1, nullptr, 0, nullptr) == 0);
        expect_signals(queue, numbers[index], 2);
    }
    CHECK(caught == 2 && sigpending(&pending) == 0 && pending == blocked);

    EV_SET(&change, SIGWINCH, EVFILT_SIGNAL, EV_ADD | EV_ONESHOT, 0, 0, nullptr);
    CHECK(kevent(other, &change, 1, nullptr, 0, nullptr) == 0);
    kill(getpid(), SIGWINCH);
    expect_signals(other, SIGWINCH, 1);
    expect_signals(queue, SIGWINCH, 1);
    kill(getpid(), SIGWINCH);
    expect_signals(other, SIGWINCH, 0);
    expect_signals(queue, SIGWINCH, 1);
    EV_SET(&change, SIGWINCH, EVFILT_SIGNAL, EV_DELETE, 0, 0, nullptr);
    CHECK(kevent(queue, &change, 1, nullptr, 0, nullptr) == 0);
    CHECK(kevent(queue, &change, 1, nullptr, 0, nullptr) < 0 && errno == ENOENT);
    kill(getpid(), SIGWINCH);
    expect_signals(queue, SIGWINCH, 0);
    close(queue);
    close(other);
}

// MARK: - Terminals

static void expect_text(int fd, const char *expected) {
    char text[256] = {};
    size_t size = 0, wanted = strlen(expected);
    while (size < wanted) {
        fd_set set;
        FD_ZERO(&set);
        FD_SET(fd, &set);
        struct timeval timeout = {.tv_sec = 5};
        CHECK(select(fd + 1, &set, nullptr, nullptr, &timeout) == 1);
        ssize_t count = read(fd, text + size, wanted - size);
        CHECK(count > 0);
        size += (size_t)count;
    }
    if (strcmp(text, expected) != 0) {
        dprintf(2, "expected \"%s\", got \"%s\"\n", expected, text);
        _exit(95);
    }
}

static void test_terminal(void) {
    int master;
    char name[128];
    struct winsize size = {.ws_row = 33, .ws_col = 77};
    pid_t child = forkpty(&master, name, nullptr, &size);
    CHECK(child >= 0);
    if (child == 0) {
        struct winsize current;
        CHECK(isatty(0) && isatty(1) && ttyname(0) && getsid(0) == getpid() && tcgetpgrp(0) == getpid());
        CHECK(ioctl(0, TIOCGWINSZ, &current) == 0 && current.ws_row == 33 && current.ws_col == 77);
        printf("%s\n", ttyname(0));
        char line[32];
        CHECK(fgets(line, sizeof(line), stdin));
        printf("<%s", line);
        fflush(stdout);
        int terminal = open("/dev/tty", O_RDWR);
        CHECK(terminal >= 0);
        CHECK(write(terminal, "tty\n", 4) == 4);
        struct termios attributes;
        CHECK(tcgetattr(terminal, &attributes) == 0);
        cfmakeraw(&attributes);
        CHECK(tcsetattr(terminal, TCSANOW, &attributes) == 0);
        CHECK(write(1, "raw\n", 4) == 4);
        char key;
        CHECK(read(0, &key, 1) == 1 && key == '\x03');
        tcgetattr(terminal, &attributes);
        attributes.c_lflag |= ISIG | ICANON;
        CHECK(tcsetattr(terminal, TCSANOW, &attributes) == 0);
        CHECK(write(1, "wait", 4) == 4);
        pause();
        _exit(1);
    }
    char expected[160];
    snprintf(expected, sizeof(expected), "%s\r\n", name);
    expect_text(master, expected);
    CHECK(write(master, "typed\n", 6) == 6);
    expect_text(master, "typed\r\n<typed\r\ntty\r\nraw\n");
    CHECK(write(master, "\x03", 1) == 1);
    expect_text(master, "wait");
    CHECK(write(master, "\x03", 1) == 1);
    int status = wait_for(child);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGINT);
    close(master);

    int slave;
    CHECK(openpty(&master, &slave, nullptr, nullptr, nullptr) == 0);
    child = fork();
    if (child == 0) {
        close(master);
        CHECK(login_tty(slave) == 0);
        execl("/bin/sh", "sh", "-c", "tty; stty size; exit 8", nullptr);
        _exit(97);
    }
    close(slave);
    char text[256] = {};
    read_all(master, text, sizeof(text) - 1);
    CHECK(strncmp(text, "/dev/ttys", 9) == 0 && strstr(text, "0 0\r\n"));
    expect_exit(child, 8);
    close(master);
}

static const struct {
    const char *name;
    void (*run)(void);
} tests[] = {
    {"memory", test_memory},
    {"stdio", test_stdio},
    {"jumps", test_jumps},
    {"descriptors", test_descriptors},
    {"pipes", test_pipes},
    {"library", test_library},
    {"random", test_random},
    {"exec", test_exec},
    {"spawn", test_spawn},
    {"threads-exec", test_threads_exec},
    {"signals", test_signals},
    {"signal-fork", test_signal_fork},
    {"callbacks", test_callbacks},
    {"events", test_events},
    {"signal-events", test_signal_events},
    {"terminal", test_terminal},
    {"devices", test_devices},
    {"sockets", test_sockets},
    {"services", test_services},
};

int main(int argc, char **argv) {
    self = argv[0];
    CHECK(argc > 1);
    if (strcmp(argv[1], "exec-target") == 0) {
        return exec_target(argv + 2);
    }
    for (size_t index = 0; index < sizeof(tests) / sizeof(*tests); ++index) {
        if (strcmp(tests[index].name, argv[1]) == 0) {
            tests[index].run();
            return 0;
        }
    }
    return 64;
}
