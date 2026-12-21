#include "darwin_internal.h"

#include <crt_externs.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

extern int spawn_addfchdir(posix_spawn_file_actions_t *, int) __asm__("_posix_spawn_file_actions_addfchdir_np");

bool swipterm_darwin_supported(const char *runner_path) {
    char *argv[] = {(char *)runner_path, "--self-test", nullptr};
    pid_t child;
    posix_spawnattr_t attributes;
    posix_spawnattr_init(&attributes);
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT);
    int code = posix_spawn(&child, runner_path, nullptr, &attributes, argv, *_NSGetEnviron());
    posix_spawnattr_destroy(&attributes);
    if (code != 0) {
        return false;
    }
    int status;
    pid_t pid;
    do {
        pid = waitpid(child, &status, 0);
    } while (pid < 0 && errno == EINTR);
    return pid == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static bool kill_members(darwin_registry *registry) {
    bool running = false;
    const darwin_slot *slot = nullptr;
    pid_t pid;
    while (darwin_member_next(registry, &slot, &pid)) {
        kill(pid, SIGKILL);
        running = true;
    }
    return running;
}

static int socket_directory(darwin_container *container) {
    char path[sizeof(container->registry->socket_dir)];
    uint64_t nonce;
    arc4random_buf(&nonce, sizeof(nonce));
    snprintf(path, sizeof(path), P_tmpdir "swipterm-%016llx", (unsigned long long)nonce);
    if (symlink(container->run_path, path) != 0) {
        return errno;
    }
    strcpy(container->registry->socket_dir, path);
    return 0;
}

static void release_registry(darwin_container *container) {
    if (*container->registry->socket_dir) {
        unlink(container->registry->socket_dir);
    }
    munmap(container->registry, sizeof(*container->registry));
}

static void stop_container(darwin_container *container) {
    // Close the guest side of any pending IPC before draining the service queue.
    // A fork or service launch in progress can publish another member while it drains.
    kill_members(container->registry);
    darwin_services_stop(container);
    while (kill_members(container->registry)) {
        usleep(1000);
    }
    release_registry(container);
}

int swipterm_darwin_cleanup(const char *run_path, char **error_message) {
    int lock = open(run_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_EXLOCK | O_NONBLOCK);
    if (lock < 0) {
        int code = errno;
        if (code == ENOENT) {
            return 0;
        }
        darwin_set_error(error_message, "%s: %s", run_path, strerror(code));
        return code;
    }
    char resolved[PATH_MAX];
    darwin_container stale = {.run_path = realpath(run_path, resolved) ?: run_path};
    int code = darwin_registry_map(&stale, false);
    if (!code) {
        stop_container(&stale);
    }
    if (!code || code == ENOENT || code == EINVAL) {
        code = darwin_remove_tree(run_path);
    }
    close(lock);
    if (code != 0) {
        darwin_set_error(error_message, "%s: %s", run_path, strerror(code));
    }
    return code;
}

int swipterm_darwin_create(const swipterm_darwin_options *options, darwin_container **out, char **error_message) {
    int code = swipterm_darwin_cleanup(options->run_path, error_message);
    if (code != 0) {
        return code;
    }
    int data = darwin_data_lock(options->data_path);
    if (data < 0) {
        code = errno;
        darwin_set_error(error_message, "%s: %s", options->data_path, strerror(code));
        return code;
    }
    code = mkpath_np(options->run_path, 0700);
    if (code != 0) {
        close(data);
        darwin_set_error(error_message, "%s: %s", options->run_path, strerror(code));
        return code;
    }
    darwin_container *container = calloc(1, sizeof(*container));
    container->data_lock = data;
    container->run_path = realpath(options->run_path, nullptr);
    container->callbacks = options->callbacks;
    container->run_lock = open(options->run_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_EXLOCK | O_NONBLOCK);
    if (container->run_lock < 0 || !container->run_path) {
        code = errno;
        goto failed;
    }
    if (mkdirat(container->run_lock, "proc", 0700) != 0) {
        code = errno;
        goto failed;
    }
    code = darwin_registry_map(container, true);
    if (code != 0) {
        goto failed;
    }
    darwin_registry *registry = container->registry;
    const char *paths[] = {options->runner_path, options->system_path, options->data_path};
    char *resolved[] = {registry->runner_path, registry->system_path, registry->data_path};
    for (size_t i = 0; i < sizeof(paths) / sizeof(*paths); i++) {
        if (!realpath(paths[i], resolved[i])) {
            code = errno;
            darwin_set_error(error_message, "%s: %s", paths[i], strerror(code));
            goto failed;
        }
    }
    strlcpy(registry->hostname, options->hostname, sizeof(registry->hostname));
    clock_gettime(CLOCK_REALTIME, &registry->boot_time);
    registry->jetsam_band = 100;
    code = socket_directory(container);
    if (!code) {
        code = darwin_mounts_init(container);
    }
    if (code != 0) {
        goto failed;
    }
    darwin_users_init(container);
    code = darwin_system_mount(container, error_message);
    if (code == 0) {
        code = darwin_utmpx_boot(container);
    }
    if (code == 0) {
        code = darwin_services_start(container);
    }
    if (!code) {
        *out = container;
        return 0;
    }
    darwin_users_free(container);
    darwin_mounts_free(container);
failed:
    if (container->registry) {
        release_registry(container);
    }
    if (container->run_lock >= 0) {
        darwin_remove_tree(options->run_path);
        close(container->run_lock);
    }
    if (error_message && !*error_message) {
        darwin_set_error(error_message, "%s: %s", options->run_path, strerror(code));
    }
    close(data);
    free((char *)container->run_path);
    free(container);
    return code;
}

void swipterm_darwin_destroy(darwin_container *container) {
    stop_container(container);
    darwin_users_free(container);
    darwin_mounts_free(container);
    darwin_remove_tree(container->run_path);
    close(container->run_lock);
    close(container->data_lock);
    free((char *)container->run_path);
    free(container);
}

static int spawn_runner(darwin_container *container, const swipterm_darwin_spawn_options *options, darwin_slot *slot,
                        pid_t *pid_out) {
    int cwd = darwin_namespace_open(container, options->working_directory ?: "/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (cwd < 0) {
        return errno;
    }
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    int code = spawn_addfchdir(&actions, cwd);
    int sources[3] = {-1, -1, -1};
    for (int i = 0; !code && i < 3; ++i) {
        int fd = options->stdio[i];
        if (fd < 0) {
            code = posix_spawn_file_actions_addopen(&actions, i, "/dev/null", i == 0 ? O_RDONLY : O_WRONLY, 0);
        } else {
            sources[i] = fcntl(fd, F_DUPFD_CLOEXEC, 3);
            code = sources[i] < 0 ? errno : posix_spawn_file_actions_adddup2(&actions, sources[i], i);
        }
    }
    if (!code) {
        char index[16];
        snprintf(index, sizeof(index), "%d", darwin_slot_index(container, slot));
        char *argv[] = {(char *)container->runner_path, (char *)container->run_path, index, nullptr};
        posix_spawnattr_t attributes;
        posix_spawnattr_init(&attributes);
        sigset_t mask = 0, defaults;
        sigfillset(&defaults);
        posix_spawnattr_setsigdefault(&attributes, &defaults);
        posix_spawnattr_setsigmask(&attributes, &mask);
        // The first instruction in a guest can request a service. The broker
        // must already be able to identify the sender by the time it runs.
        posix_spawnattr_setflags(&attributes, POSIX_SPAWN_START_SUSPENDED | POSIX_SPAWN_SETSID |
                                                  POSIX_SPAWN_CLOEXEC_DEFAULT | POSIX_SPAWN_SETSIGMASK |
                                                  POSIX_SPAWN_SETSIGDEF);
        code = posix_spawn(pid_out, argv[0], &actions, &attributes, argv, *_NSGetEnviron());
        posix_spawnattr_destroy(&attributes);
        if (!code) {
            code = darwin_slot_publish(slot, *pid_out);
            if (!code && options->session) {
                code = darwin_login_start(container, options, *pid_out);
            }
            if (!code && kill(*pid_out, SIGCONT) != 0) {
                code = errno;
            }
            if (code) {
                kill(*pid_out, SIGKILL);
                waitpid(*pid_out, nullptr, 0);
            }
        }
    }
    posix_spawn_file_actions_destroy(&actions);
    for (int i = 0; i < 3; ++i) {
        if (sources[i] >= 0) {
            close(sources[i]);
        }
    }
    close(cwd);
    return code;
}

int swipterm_darwin_spawn(darwin_container *container, const swipterm_darwin_spawn_options *options,
                          pid_t *pid_out, char **error_message) {
    darwin_cred cred;
    if (!darwin_users_login(container, options->user, &cred)) {
        darwin_set_error(error_message, "%s: no such user", options->user);
        return ENOENT;
    }
    darwin_slot *slot = darwin_slot_claim(container, &cred);
    darwin_program program = {
        .path = (char *)options->path,
        .argv = (char **)options->argv,
        .envp = (char **)options->envp,
        .session = options->session,
    };
    int code = slot ? darwin_program_write(container, slot, &program) : EAGAIN;
    if (!code) {
        code = spawn_runner(container, options, slot, pid_out);
    }
    if (code) {
        if (slot) {
            darwin_slot_release(slot);
        }
        darwin_set_error(error_message, "%s: %s", options->path, strerror(code));
    }
    return code;
}
