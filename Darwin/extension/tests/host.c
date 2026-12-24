#include "extension/tests/host.h"

#include "signer/macho.h"

#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

int posix_spawnattr_set_registered_ports_np(posix_spawnattr_t *attributes, mach_port_t ports[], uint32_t count);
extern char **environ;

typedef struct host_async {
    host *owner;
    dispatch_queue_t queue;
    dispatch_group_t group;
    bool launching[HOST_WORKERS];
    bool killed[HOST_WORKERS];
    bool closing;
    struct host_async *next;
} host_async;

typedef struct {
    host_async *async;
    uint64_t worker;
    mach_port_t bootstrap;
    useconds_t delay;
} launch_task;

typedef struct {
    host_async *async;
    uint64_t worker;
} ended_task;

static pthread_mutex_t async_lock = PTHREAD_MUTEX_INITIALIZER;
static host_async *async_hosts;

static host_async *attach_async(host *owner) {
    host_async *async = calloc(1, sizeof(*async));
    async->owner = owner;
    async->queue = dispatch_queue_create("swipterm.darwin.test.host", DISPATCH_QUEUE_CONCURRENT);
    async->group = dispatch_group_create();
    pthread_mutex_lock(&async_lock);
    async->next = async_hosts;
    async_hosts = async;
    pthread_mutex_unlock(&async_lock);
    return async;
}

static host_async *detach_async(host *owner) {
    pthread_mutex_lock(&async_lock);
    host_async *found = nullptr;
    for (host_async **link = &async_hosts; *link; link = &(*link)->next) {
        if ((*link)->owner == owner) {
            found = *link;
            *link = found->next;
            break;
        }
    }
    pthread_mutex_unlock(&async_lock);
    return found;
}

static void run_launch(void *raw) {
    launch_task task = *(launch_task *)raw;
    free(raw);
    host_async *async = task.async;
    host *host = async->owner;
    uint64_t worker = task.worker;
    mach_port_t bootstrap = task.bootstrap;

    pthread_mutex_lock(&host->lock);
    if (task.delay) {
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        uint64_t nsec = (uint64_t)deadline.tv_nsec + (uint64_t)task.delay * 1000;
        deadline.tv_sec += (time_t)(nsec / 1000000000ULL);
        deadline.tv_nsec = (long)(nsec % 1000000000ULL);
        while (!async->closing && !async->killed[worker]) {
            if (pthread_cond_timedwait(&host->changed, &host->lock, &deadline) == ETIMEDOUT) {
                break;
            }
        }
    }
    bool cancelled = async->closing;
    if (cancelled) {
        async->launching[worker] = false;
        pthread_cond_broadcast(&host->changed);
    }
    pthread_mutex_unlock(&host->lock);
    if (cancelled) {
        mach_port_deallocate(mach_task_self(), bootstrap);
        return;
    }

    posix_spawnattr_t attributes;
    posix_spawnattr_init(&attributes);
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT);
    posix_spawnattr_set_registered_ports_np(&attributes, &bootstrap, 1);
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDWR, 0);
    posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_RDWR, 0);
    posix_spawn_file_actions_addinherit_np(&actions, STDERR_FILENO);
    char *const arguments[] = {host->worker_path, nullptr};
    pid_t process = 0;
    int error = posix_spawn(&process, host->worker_path, &actions, &attributes, arguments, environ);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attributes);
    mach_port_deallocate(mach_task_self(), bootstrap);
    if (error) {
        fprintf(stderr, "worker: %s\n", strerror(error));
        exit(1);
    }
    pthread_mutex_lock(&host->lock);
    host->workers[worker] = process;
    bool should_kill = async->killed[worker] || async->closing;
    async->launching[worker] = false;
    pthread_cond_broadcast(&host->changed);
    pthread_mutex_unlock(&host->lock);
    if (should_kill) {
        kill(process, SIGKILL);
    }
}

static void worker_launch(void *context, uint64_t worker, mach_port_t bootstrap) {
    host_async *async = context;
    host *host = async->owner;
    if (worker >= HOST_WORKERS) {
        fprintf(stderr, "worker: too many workers\n");
        exit(1);
    }
    pthread_mutex_lock(&host->lock);
    async->launching[worker] = true;
    useconds_t delay = host->launch_delay;
    ++host->launches;
    pthread_mutex_unlock(&host->lock);
    launch_task *task = malloc(sizeof(*task));
    *task = (launch_task){.async = async, .worker = worker, .bootstrap = bootstrap, .delay = delay};
    dispatch_group_async_f(async->group, async->queue, task, run_launch);
}

static void worker_kill(void *context, uint64_t worker) {
    if (worker >= HOST_WORKERS) {
        return;
    }
    host_async *async = context;
    host *host = async->owner;
    pthread_mutex_lock(&host->lock);
    async->killed[worker] = true;
    pid_t process = host->workers[worker];
    pthread_cond_broadcast(&host->changed);
    pthread_mutex_unlock(&host->lock);
    if (process > 0) {
        kill(process, SIGKILL);
    }
}

static void run_ended(void *raw) {
    ended_task task = *(ended_task *)raw;
    free(raw);
    host_async *async = task.async;
    host *host = async->owner;
    uint64_t worker = task.worker;

    pthread_mutex_lock(&host->lock);
    while (async->launching[worker]) {
        pthread_cond_wait(&host->changed, &host->lock);
    }
    pid_t process = host->workers[worker];
    host->workers[worker] = 0;
    pthread_mutex_unlock(&host->lock);
    if (process <= 0) {
        return;
    }
    int status = 0;
    while (waitpid(process, &status, 0) < 0 && errno == EINTR) {}
    if (status && !(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL)) {
        fprintf(stderr, "worker %llu (%d): status %#x\n", worker, process, status);
    }
}

static void worker_ended(void *context, uint64_t worker) {
    if (worker >= HOST_WORKERS) {
        return;
    }
    host_async *async = context;
    ended_task *task = malloc(sizeof(*task));
    *task = (ended_task){.async = async, .worker = worker};
    dispatch_group_async_f(async->group, async->queue, task, run_ended);
}

static void process_exited(void *context, pid_t process, int status) {
    host *host = ((host_async *)context)->owner;
    pthread_mutex_lock(&host->lock);
    host->exited[host->exit_count] = process;
    host->statuses[host->exit_count++] = status;
    pthread_cond_broadcast(&host->changed);
    pthread_mutex_unlock(&host->lock);
}

static void terminal_changed(void *context, uint32_t, swipterm_darwin_terminal_event events) {
    host *host = ((host_async *)context)->owner;
    pthread_mutex_lock(&host->lock);
    host->events |= events;
    pthread_cond_broadcast(&host->changed);
    pthread_mutex_unlock(&host->lock);
}

static int run(char *const argv[]) {
    pid_t process;
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    int error = posix_spawnp(&process, argv[0], &actions, nullptr, argv, environ);
    posix_spawn_file_actions_destroy(&actions);
    int status;
    return !error && waitpid(process, &status, 0) == process && status == 0 ? 0 : EINVAL;
}

// Signs an ad hoc copy, as the kernel of a Mac refuses team identifiers that Apple did not issue.
static int sign_copy(int source, off_t offset, size_t size, int *fd_out, char path_out[PATH_MAX], char **error_message) {
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/extension-test.XXXXXX", getenv("TMPDIR") ?: "/tmp");
    int fd = mkstemp(path);
    if (fd < 0) {
        return errno;
    }
    static const size_t chunk = 1 << 20;
    char *buffer = malloc(chunk);
    int error = 0;
    for (size_t done = 0; done < size && !error;) {
        size_t wanted = size - done < chunk ? size - done : chunk;
        ssize_t count = pread(source, buffer, wanted, offset + (off_t)done);
        error = count <= 0 || write(fd, buffer, (size_t)count) != count ? EIO : 0;
        done += count > 0 ? (size_t)count : 0;
    }
    free(buffer);
    close(fd);
    if (!error) {
        error = run((char *const[]){"codesign", "--force", "--sign", "-", path, nullptr});
    }
    fd = error ? -1 : open(path, O_RDONLY | O_CLOEXEC);
    if (!error) {
        error = fd < 0 ? errno : darwin_macho_register(fd, error_message);
    }
    if (error) {
        if (fd >= 0) {
            close(fd);
        }
        unlink(path);
        return error;
    }
    // AppleSystemPolicy may reject PROT_EXEC mmap in another process if the signed file is unlinked beforehand.
    strlcpy(path_out, path, PATH_MAX);
    *fd_out = fd;
    return 0;
}

static int sign(void *context, int source, off_t offset, size_t size, int *fd_out, uint8_t digest_out[32],
                char **error_message) {
    host *host = ((host_async *)context)->owner;
    if (host->refuses) {
        *error_message = strdup("the host refuses to sign");
        return EPERM;
    }
    struct stat info;
    if (fstat(source, &info) != 0) {
        return errno;
    }
    int error = 0;
    pthread_mutex_lock(&host->signing);
    size_t index = 0;
    while (index < host->signature_count &&
           (host->signatures[index].device != info.st_dev || host->signatures[index].file != info.st_ino ||
            host->signatures[index].offset != offset)) {
        ++index;
    }
    if (index == host->signature_count) {
        int fd = -1;
        char path[PATH_MAX] = {};
        uint8_t digest[32] = {};
        error = index == sizeof(host->signatures) / sizeof(*host->signatures)
                    ? ENOSPC
                    : sign_copy(source, offset, size, &fd, path, error_message);
        if (!error) {
            error = darwin_hash_range(source, offset, size, digest);
            if (error) {
                close(fd);
                unlink(path);
            }
        }
        if (!error) {
            host->signatures[host->signature_count] =
                (typeof(*host->signatures)){.device = info.st_dev, .file = info.st_ino, .offset = offset, .fd = fd};
            strlcpy(host->signatures[host->signature_count].path, path,
                    sizeof(host->signatures[host->signature_count].path));
            memcpy(host->signatures[host->signature_count].digest, digest, sizeof(digest));
            ++host->signature_count;
        }
    }
    if (!error && (*fd_out = fcntl(host->signatures[index].fd, F_DUPFD_CLOEXEC, 0)) < 0) {
        error = errno;
    }
    if (!error && digest_out) {
        memcpy(digest_out, host->signatures[index].digest, 32);
    }
    pthread_mutex_unlock(&host->signing);
    return error;
}

void host_open(host *host, const char *worker, const char *system, const char *data, bool sign_code) {
    memset(host, 0, sizeof(*host));
    pthread_mutex_init(&host->lock, nullptr);
    pthread_mutex_init(&host->signing, nullptr);
    pthread_cond_init(&host->changed, nullptr);
    if (!realpath(worker, host->worker_path)) {
        perror(worker);
        exit(1);
    }
    char run_path[PATH_MAX];
    snprintf(run_path, sizeof(run_path), "%s.run", data);
    host_async *async = attach_async(host);
    swipterm_darwin_options options = {
        .system_path = system, .data_path = data, .run_path = run_path, .hostname = "extension-test"};
    swipterm_darwin_workers workers = {
        .idle_workers = 4,
        .max_processes = 64,
        .worker_launch = worker_launch,
        .worker_kill = worker_kill,
        .worker_ended = worker_ended,
        .process_exited = process_exited,
        .terminal_changed = terminal_changed,
        .sign = sign_code ? sign : nullptr,
        .context = async,
    };
    char *message = nullptr;
    if (swipterm_darwin_create_with_workers(&options, &workers, &host->container, &message) != 0) {
        fprintf(stderr, "%s\n", message);
        exit(1);
    }
}

void host_close(host *host) {
    host_async *async = detach_async(host);
    if (async) {
        pthread_mutex_lock(&host->lock);
        async->closing = true;
        pthread_cond_broadcast(&host->changed);
        pthread_mutex_unlock(&host->lock);
    }
    swipterm_darwin_destroy(host->container);
    if (async) {
        dispatch_group_wait(async->group, DISPATCH_TIME_FOREVER);
        dispatch_release(async->group);
        dispatch_release(async->queue);
        free(async);
    }
    for (size_t index = 0; index < HOST_WORKERS; ++index) {
        pid_t process = host->workers[index];
        if (process > 0) {
            kill(process, SIGKILL);
            while (waitpid(process, nullptr, 0) < 0 && errno == EINTR) {}
            host->workers[index] = 0;
        }
    }
    for (size_t index = 0; index < host->signature_count; ++index) {
        close(host->signatures[index].fd);
        if (host->signatures[index].path[0]) {
            unlink(host->signatures[index].path);
        }
    }
    pthread_cond_destroy(&host->changed);
    pthread_mutex_destroy(&host->signing);
    pthread_mutex_destroy(&host->lock);
}

pid_t host_spawn(host *host, const char *const *argv, const int stdio[3], bool session) {
    static const char *const environment[] = {"PATH=/usr/bin:/bin:/usr/sbin:/sbin", "TERM=xterm-256color", "LANG=C",
                                              nullptr};
    swipterm_darwin_spawn_options options = {
        .user = "root",
        .path = argv[0],
        .argv = argv,
        .envp = environment,
        .working_directory = "/",
        .stdio = {stdio[0], stdio[1], stdio[2]},
        .session = session,
    };
    pid_t process;
    char *message = nullptr;
    if (swipterm_darwin_spawn(host->container, &options, &process, &message) != 0) {
        fprintf(stderr, "%s\n", message);
        exit(1);
    }
    return process;
}

static struct timespec wait_limit(void) {
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 40;
    return deadline;
}

int host_wait(host *host, pid_t process) {
    const struct timespec deadline = wait_limit();
    pthread_mutex_lock(&host->lock);
    for (size_t seen = 0;;) {
        for (; seen < host->exit_count; ++seen) {
            if (host->exited[seen] == process) {
                int status = host->statuses[seen];
                pthread_mutex_unlock(&host->lock);
                return status;
            }
        }
        if (pthread_cond_timedwait(&host->changed, &host->lock, &deadline)) {
            pthread_mutex_unlock(&host->lock);
            return -1;
        }
    }
}

void host_wait_terminal(host *host, uint32_t events) {
    const struct timespec deadline = wait_limit();
    pthread_mutex_lock(&host->lock);
    while (!(host->events & events)) {
        if (pthread_cond_timedwait(&host->changed, &host->lock, &deadline)) {
            fprintf(stderr, "terminal: timed out\n");
            exit(1);
        }
    }
    host->events &= ~events;
    pthread_mutex_unlock(&host->lock);
}
