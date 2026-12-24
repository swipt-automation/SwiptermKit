#include "extension/tests/host.h"

#include <copyfile.h>
#include <errno.h>
#include <fcntl.h>
#include <removefile.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;

static void report(const char *name, bool passed) {
    printf("%s %s\n", passed ? "ok  " : "FAIL", name);
    failures += !passed;
}

static double now(void) {
    return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
}

static int open_output(void) {
    FILE *file = tmpfile();
    int fd = fcntl(fileno(file), F_DUPFD_CLOEXEC, 0);
    fclose(file);
    return fd;
}

static size_t read_output(int fd, char *text, size_t size) {
    ssize_t count = pread(fd, text, size - 1, 0);
    text[count > 0 ? count : 0] = '\0';
    close(fd);
    return strlen(text);
}

static bool succeeded(int status) {
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static void test_programs(host *host, const char *kind) {
    static const char *const names[] = {"memory",   "stdio",       "jumps",     "descriptors", "pipes",
                                        "library",  "random",      "exec",      "spawn",       "threads-exec",
                                        "signals",  "signal-fork", "callbacks", "events",      "signal-events",
                                        "terminal", "devices",     "sockets",   "services"};

    enum { COUNT = sizeof(names) / sizeof(*names) };

    pid_t processes[COUNT];
    int outputs[COUNT];
    for (int index = 0; index < COUNT; ++index) {
        outputs[index] = open_output();
        processes[index] = host_spawn(host, (const char *const[]){"/opt/guest", names[index], nullptr},
                                      (int[]){-1, outputs[index], outputs[index]}, false);
    }
    for (int index = 0; index < COUNT; ++index) {
        int status = host_wait(host, processes[index]);
        char text[1024], name[64];
        snprintf(name, sizeof(name), "%s/%s", kind, names[index]);
        report(name, succeeded(status));
        if (read_output(outputs[index], text, sizeof(text)) || !succeeded(status)) {
            printf("     status %#x\n%s", status, text);
        }
    }
}

static void test_file_mount(host *host) {
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/swipterm-file.XXXXXX", getenv("TMPDIR") ?: "/tmp");
    int fd = mkstemp(path);
    char *message = nullptr;
    if (fd < 0 || write(fd, "mounted\n", 8) != 8 ||
        swipterm_darwin_mount(host->container, path, "/opt/file", true, 0, 0, &message) != 0) {
        report("file mount", false);
        printf("     %s\n", message ?: "");
        return;
    }
    close(fd);
    int output = open_output();
    static const char script[] = "cat /opt/file; ls /opt; cd /opt && cat ./file; echo no 2>/dev/null >file || echo $?";
    int status = host_wait(host, host_spawn(host, (const char *const[]){"/bin/sh", "-c", script, nullptr},
                                            (int[]){-1, output, output}, false));
    char text[256];
    read_output(output, text, sizeof(text));
    bool passed = succeeded(status) && strcmp(text, "mounted\nfile\nguest\nlibrary.dylib\nmounted\n1\n") == 0 &&
                  swipterm_darwin_unmount(host->container, "/opt/file") == 0;
    report("file mount", passed);
    if (!passed) {
        printf("     status %#x\n%s", status, text);
    }
    unlink(path);
    int error = swipterm_darwin_mount(host->container, path, "/opt/file", true, 0, 0, &message);
    report("missing mount", error == ENOENT && message && strstr(message, path));
    free(message);
}

static void test_shell(host *host) {
    static const char script[] = "set -e; test \"$(echo a | cat)$(echo b)\" = ab; cat <(seq 3) | wc -l; "
                                 "(exit 3) || echo $?; wait; exec /bin/sh -c 'echo done'";
    int output = open_output();
    int status = host_wait(host, host_spawn(host, (const char *const[]){"/bin/bash", "-c", script, nullptr},
                                            (int[]){-1, output, output}, false));
    char text[256];
    read_output(output, text, sizeof(text));
    report("shell", succeeded(status) && strcmp(text, "       3\n3\ndone\n") == 0);
}

// Clean processes return their workers, so that hardly any are launched.
static void test_recycling(host *host) {
    enum { PROCESSES = 300 };

    // As long as an app extension takes, or the pool would be full before a process ends.
    host->launch_delay = 83000;
    size_t launches = host->launches;
    double start = now();
    char script[128];
    snprintf(script, sizeof(script), "i=0; while [ $i -lt %d ]; do /bin/echo x; i=$((i+1)); done", PROCESSES);
    int output = open_output();
    int status = host_wait(host, host_spawn(host, (const char *const[]){"/bin/bash", "-c", script, nullptr},
                                            (int[]){-1, output, output}, false));
    char text[2 * PROCESSES + 2];
    size_t size = read_output(output, text, sizeof(text));
    launches = host->launches - launches;
    printf("     %d processes, %zu launches, %.2f ms each\n", PROCESSES, launches, (now() - start) * 1000 / PROCESSES);
    report("recycling", succeeded(status) && size == 2 * PROCESSES && launches <= 8);
}

static void test_kill(host *host) {
    pid_t process = host_spawn(host, (const char *const[]){"/bin/sleep", "100", nullptr}, (int[]){-1, -1, -1}, false);
    bool sent = swipterm_darwin_kill(host->container, process, SIGTERM) == 0;
    int status = host_wait(host, process);
    report("kill", sent && WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);
}

static void test_terminal(host *host) {
    static const char input[] = "word\n";
    uint32_t terminal;
    int slave;
    if (swipterm_darwin_terminal_create(host->container, 90, 30, &terminal, &slave) != 0) {
        report("terminal", false);
        return;
    }
    const char *const arguments[] = {"/bin/sh", "-c", "stty size; read x; echo \"<$x>\"; stty size", nullptr};
    pid_t process = host_spawn(host, arguments, (int[]){slave, slave, slave}, true);
    close(slave);
    char text[256] = {};
    size_t size = 0;
    bool written = false;
    for (;;) {
        ssize_t count = swipterm_darwin_terminal_read(host->container, terminal, text + size, sizeof(text) - 1 - size);
        if (count == 0) {
            break;
        }
        if (count == -EAGAIN) {
            host_wait_terminal(host, SWIPTERM_DARWIN_TERMINAL_OUTPUT | SWIPTERM_DARWIN_TERMINAL_EOF);
        } else if (count > 0) {
            size += (size_t)count;
        } else {
            break;
        }
        if (!written && strchr(text, '\n')) {
            written = swipterm_darwin_terminal_resize(host->container, terminal, 100, 40) == 0 &&
                      swipterm_darwin_terminal_write(host->container, terminal, input, sizeof(input) - 1) ==
                          sizeof(input) - 1;
        }
    }
    int status = host_wait(host, process);
    swipterm_darwin_terminal_close(host->container, terminal);
    bool passed = succeeded(status) && strcmp(text, "30 90\r\nword\r\n<word>\r\n40 100\r\n") == 0;
    report("terminal", passed);
    if (!passed) {
        printf("     status %#x\n%s", status, text);
    }
}

// Workers that cannot open a mount are not launched over and over, and a process that needs one learns why.
static void test_broken_mount(host *host) {
    char directory[PATH_MAX];
    snprintf(directory, sizeof(directory), "%s/swipterm-mount.XXXXXX", getenv("TMPDIR") ?: "/tmp");
    if (!mkdtemp(directory) ||
        swipterm_darwin_mount(host->container, directory, "/opt/broken", false, 0, 0, nullptr) != 0) {
        report("broken mount", false);
        return;
    }
    rmdir(directory);
    host->launch_delay = 0;
    size_t launches = host->launches;
    pthread_mutex_lock(&host->lock);
    for (size_t index = 0; index < HOST_WORKERS; ++index) {
        if (host->workers[index]) {
            kill(host->workers[index], SIGKILL);
        }
    }
    pthread_mutex_unlock(&host->lock);
    usleep(300000);
    swipterm_darwin_spawn_options options = {
        .user = "root",
        .path = "/bin/echo",
        .argv = (const char *const[]){"/bin/echo", nullptr},
        .envp = (const char *const[]){nullptr},
        .stdio = {-1, -1, -1},
    };
    pid_t process;
    char *message = nullptr;
    int error = swipterm_darwin_spawn(host->container, &options, &process, &message);
    usleep(300000);
    launches = host->launches - launches;
    size_t settled = host->launches;
    usleep(300000);
    bool passed =
        error == ENOENT && launches <= 16 && settled == host->launches && message && strstr(message, directory);
    report("broken mount", passed);
    if (!passed) {
        printf("     error %d (%s), %zu launches\n", error, message ?: "", launches);
    }
    free(message);
}

static void test_signed(host *host) {
    test_programs(host, "signed");
    report("signatures", host->signature_count > 0);
    host->refuses = true;
    int output = open_output();
    int status = host_wait(
        host, host_spawn(host, (const char *const[]){"/bin/echo", nullptr}, (int[]){-1, output, output}, false));
    char text[512];
    read_output(output, text, sizeof(text));
    bool passed = WIFEXITED(status) && WEXITSTATUS(status) == 126 && strstr(text, "the host refuses to sign");
    report("refused signature", passed);
    if (!passed) {
        printf("     status %#x\n%s", status, text);
    }
}

static void test_guest(host *host) {
    test_programs(host, "guest");
}

static void test_host(host *host) {
    test_file_mount(host);
    test_shell(host);
    test_kill(host);
    test_terminal(host);
    test_recycling(host);
    test_broken_mount(host);
}

static const struct {
    const char *name;
    void (*run)(host *host);
    bool sign;
} parts[] = {
    {"guest", test_guest, false},
    {"host", test_host, false},
    {"signed", test_signed, true},
};

static bool prepare_data(const char *data, char **files) {
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/opt", data);
    char *message = nullptr;
    if (swipterm_darwin_data_create(data, &message) != 0) {
        fprintf(stderr, "%s\n", message);
        return false;
    }
    if (mkdir(path, 0755) != 0) {
        return false;
    }
    for (; *files; ++files) {
        const char *name = strrchr(*files, '/');
        snprintf(path, sizeof(path), "%s/opt/%s", data, name ? name + 1 : *files);
        if (copyfile(*files, path, nullptr, COPYFILE_ALL) != 0) {
            return false;
        }
    }
    return true;
}

// usage: test part worker system guest-file ...
int main(int argc, char **argv) {
    if (argc < 5) {
        return 64;
    }
    setvbuf(stdout, nullptr, _IOLBF, 0);
    char directory[PATH_MAX], data[PATH_MAX];
    snprintf(directory, sizeof(directory), "%s/swipterm-extension.XXXXXX", getenv("TMPDIR") ?: "/tmp");
    if (!mkdtemp(directory)) {
        perror(directory);
        return 1;
    }
    snprintf(data, sizeof(data), "%s/data", directory);
    if (!prepare_data(data, argv + 4)) {
        perror(data);
        return 1;
    }
    for (size_t index = 0; index < sizeof(parts) / sizeof(*parts); ++index) {
        if (strcmp(parts[index].name, argv[1]) == 0) {
            static host host;
            host_open(&host, argv[2], argv[3], data, parts[index].sign);
            parts[index].run(&host);
            host_close(&host);
        }
    }
    removefile(directory, nullptr, REMOVEFILE_RECURSIVE);
    return failures != 0;
}
