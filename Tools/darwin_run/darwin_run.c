#include "LibSwiptermDarwin.h"
#include "swipterm.h"

#include <TargetConditionals.h>
#include <errno.h>
#include <limits.h>
#include <mach/mach.h>
#include <pthread.h>
#include <signal.h>
#include <malloc/malloc.h>
#include <spawn.h>
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

// The app provides these through LibSwipterm; without a debugger-prepared region the runtime maps its own memory.
int swipterm_jit_request_region(size_t size) {
    (void)size;
    return -ENOSPC;
}

bool swipterm_jit_region(int index, void **rx_out, void **rw_out, size_t *size_out) {
    (void)index;
    (void)rx_out;
    (void)rw_out;
    (void)size_out;
    return false;
}

static uint64_t footprint(void) {
    task_vm_info_data_t info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) != KERN_SUCCESS) {
        return 0;
    }
    return info.phys_footprint;
}

static void print_stats(swipterm_darwin_container *container, const char *label) {
    swipterm_darwin_stats stats;
    swipterm_darwin_get_stats(container, &stats);
    malloc_statistics_t heap;
    malloc_zone_statistics(nullptr, &heap);
    fprintf(stderr, "[%s] processes=%u domains=%u zombies=%u code=%zu KiB malloc=%zu KiB footprint=%llu KiB\n",
            label, stats.processes, stats.domains, stats.zombies, stats.code_bytes >> 10, heap.size_in_use >> 10,
            (unsigned long long)(footprint() >> 10));
}

#if TARGET_OS_IPHONE
int ptrace(int request, pid_t pid, void *address, int data);
int csops(pid_t pid, unsigned int operation, void *user_address, size_t user_size);

enum {
    PTRACE_TRACE_ME = 0,
    PTRACE_DETACH = 11,
    CSOPS_STATUS = 0,
    CS_DEBUGGED_FLAG = 0x10000000,
};

// The app provides this through LibSwipterm once it made executable memory; here a debugger marked the process.
bool swipterm_jit_is_prepared(void) {
    uint32_t flags = 0;
    return csops(getpid(), CSOPS_STATUS, &flags, sizeof(flags)) == 0 && (flags & CS_DEBUGGED_FLAG) != 0;
}

// On iOS before 26, a child calling ptrace(PT_TRACE_ME) makes XNU mark the parent CS_DEBUGGED as well.
static void enable_jit(char *executable) {
    if (swipterm_jit_is_prepared()) {
        return;
    }
    char *arguments[] = {executable, "--jit-child", nullptr};
    pid_t pid;
    if (posix_spawn(&pid, executable, nullptr, nullptr, arguments, environ) != 0) {
        return;
    }
    int status = 0;
    if (waitpid(pid, &status, WUNTRACED) == pid && WIFSTOPPED(status)) {
        ptrace(PTRACE_DETACH, pid, nullptr, 0);
        kill(pid, SIGTERM);
        waitpid(pid, nullptr, 0);
    }
    fprintf(stderr, "darwin_run: CS_DEBUGGED=%d\n", swipterm_jit_is_prepared());
}
#endif

void darwin_debug_dump_threads(void);

// DARWIN_RUN_DUMP_AFTER=seconds logs the frames of every guest thread once that long has passed, for finding hangs.
static void *dump_after(void *argument) {
    struct timespec delay = {.tv_sec = (time_t)(intptr_t)argument};
    nanosleep(&delay, nullptr);
    darwin_debug_dump_threads();
    return nullptr;
}

int main(int argc, char **argv) {
    const char *dump = getenv("DARWIN_RUN_DUMP_AFTER");
    if (dump != nullptr) {
        pthread_t dumper;
        pthread_create(&dumper, nullptr, dump_after, (void *)(intptr_t)atoi(dump));
        pthread_detach(dumper);
    }
#if TARGET_OS_IPHONE
    if (argc == 2 && strcmp(argv[1], "--jit-child") == 0) {
        _exit(ptrace(PTRACE_TRACE_ME, 0, nullptr, 0) == 0 ? 0 : 1);
    }
    enable_jit(argv[0]);
#endif
    int repeat = 1;
    bool stats = false;
    swipterm_darwin_execution_mode execution_mode = SWIPTERM_DARWIN_EXECUTION_AUTOMATIC;
    const char *user = "root";
    const char *working_directory = "/";
    // host:guest[:ro]
    char *mounts[16];
    int mount_count = 0;
    // name:uid[:password], an administrator
    char *users[4];
    int user_count = 0;
    static const char usage[] = "usage: darwin_run [-i | -j] [-s] [-n count] [-u user] [-d directory] [-m host:guest[:ro]] "
                                "[-U name:uid[:password]] systems data path [argument ...]\n";
    int option;
    while ((option = getopt(argc, argv, "d:ijm:n:su:U:")) != -1) {
        switch (option) {
        case 'U':
            if (user_count < 4) {
                users[user_count++] = optarg;
            }
            break;
        case 'm':
            if (mount_count < 16) {
                mounts[mount_count++] = optarg;
            }
            break;
        case 'n':
            repeat = atoi(optarg);
            break;
        case 's':
            stats = true;
            break;
        case 'i':
            execution_mode = SWIPTERM_DARWIN_EXECUTION_INTERPRETER;
            break;
        case 'j':
            execution_mode = SWIPTERM_DARWIN_EXECUTION_JIT;
            break;
        case 'd':
            working_directory = optarg;
            break;
        case 'u':
            user = optarg;
            break;
        default:
            fprintf(stderr, "%s", usage);
            return 2;
        }
    }
    if (argc - optind < 3) {
        fprintf(stderr, "%s", usage);
        return 2;
    }
    char *error = nullptr;
    char *system_path = nullptr;
    if (swipterm_darwin_system_install(argv[optind], &system_path, &error) != 0) {
        fprintf(stderr, "darwin_run: %s\n", error);
        return 1;
    }
    for (int index = 0; index < user_count; ++index) {
        char *name = users[index];
        char *uid = strchr(name, ':');
        if (uid == nullptr) {
            fprintf(stderr, "%s", usage);
            return 2;
        }
        *uid++ = '\0';
        char *password = strchr(uid, ':');
        if (password != nullptr) {
            *password++ = '\0';
        }
        char home[PATH_MAX];
        snprintf(home, sizeof(home), "/Users/%s", name);
        if (swipterm_darwin_data_prepare(system_path, argv[optind + 1], &error) != 0 ||
            swipterm_darwin_data_create_home(argv[optind + 1], home + 1, (uid_t)atoi(uid), 20, &error) != 0 ||
            swipterm_darwin_data_create_user(argv[optind + 1], name, name, (uid_t)atoi(uid), 20, home, "/bin/zsh",
                                             password, true, &error) != 0) {
            fprintf(stderr, "darwin_run: %s\n", error);
            return 1;
        }
    }
    swipterm_darwin_options options = {
        .system_path = system_path,
        .data_path = argv[optind + 1],
        .hostname = "darwin-run",
        .execution_mode = execution_mode,
    };
    swipterm_darwin_container *container = nullptr;
    if (swipterm_darwin_create(&options, &container, &error) != 0) {
        fprintf(stderr, "darwin_run: %s\n", error);
        return 1;
    }
    for (int index = 0; index < mount_count; ++index) {
        char *host = mounts[index];
        char *guest = strchr(host, ':');
        if (guest == nullptr) {
            fprintf(stderr, "darwin_run: -m %s: expected host:guest[:ro]\n", host);
            return 2;
        }
        *guest++ = '\0';
        char *flags = strchr(guest, ':');
        if (flags != nullptr) {
            *flags++ = '\0';
        }
        int mount_error =
            swipterm_darwin_mount(container, host, guest, flags != nullptr && strcmp(flags, "ro") == 0, 0, 0);
        if (mount_error != 0) {
            fprintf(stderr, "darwin_run: mount %s: %s\n", guest, strerror(mount_error));
            return 1;
        }
    }
    const char *path = argv[optind + 2];
    const char **arguments = (const char **)&argv[optind + 2];
    const char *environment[] = {"PATH=/usr/bin:/bin:/usr/sbin:/sbin", "TERM=xterm-256color", "LANG=C", nullptr};
    swipterm_darwin_spawn_options spawn = {
        .user = user,
        .path = path,
        .argv = arguments,
        .envp = environment,
        .working_directory = working_directory,
        .stdio = {{.kind = SWIPTERM_DARWIN_STDIO_FD, .fd = 0},
                  {.kind = SWIPTERM_DARWIN_STDIO_FD, .fd = 1},
                  {.kind = SWIPTERM_DARWIN_STDIO_FD, .fd = 2}},
    };
    int status = 0;
    if (stats) {
        print_stats(container, "start");
    }
    for (int iteration = 0; iteration < repeat; ++iteration) {
        pid_t pid = 0;
        if (swipterm_darwin_spawn(container, &spawn, &pid, &error) != 0) {
            fprintf(stderr, "darwin_run: %s\n", error);
            return 1;
        }
        swipterm_darwin_wait(container, pid, &status);
        if (stats && (iteration + 1 == repeat || (iteration + 1) % 10 == 0)) {
            char label[32];
            snprintf(label, sizeof(label), "run %d", iteration + 1);
            print_stats(container, label);
        }
    }
    swipterm_darwin_destroy(container);
    free(system_path);
    if (getenv("DARWIN_RUN_PAUSE") != nullptr) {
        fprintf(stderr, "paused: pid %d\n", getpid());
        pause();
    }
    if (WIFSIGNALED(status)) {
        fprintf(stderr, "darwin_run: terminated by signal %d\n", WTERMSIG(status));
        return 128 + WTERMSIG(status);
    }
    return WEXITSTATUS(status);
}
