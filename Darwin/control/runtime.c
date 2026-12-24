#include "control/backend.h"
#include "control/data.h"
#include "control/files.h"
#include "control/launchd.h"
#include "control/server.h"
#include "control/system.h"
#include "control/usb.h"
#include "shared/directory.h"
#include "shared/log.h"
#include "shared/namespace.h"
#include "shared/program.h"

#include <crt_externs.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

extern int spawn_addfchdir(posix_spawn_file_actions_t *, int) __asm__("_posix_spawn_file_actions_addfchdir_np");

static int runner_spawn(pid_t *pid, const posix_spawn_file_actions_t *actions, const posix_spawnattr_t *attributes,
                        char *const argv[]) {
    char **environment = *_NSGetEnviron();
    size_t count = 0;
    while (environment[count]) {
        ++count;
    }
    char *variables[count + 2];
    memcpy(variables, environment, count * sizeof(*variables));
    // Dopamine loads the tweak injector into the process and into its children, which inherit this, otherwise.
    variables[count] = "DISABLE_TWEAKS=1";
    variables[count + 1] = nullptr;
    return posix_spawn(pid, argv[0], actions, attributes, argv, variables);
}

bool swipterm_darwin_supported(const char *runner_path) {
    char *argv[] = {(char *)runner_path, "--self-test", nullptr};
    pid_t child;
    posix_spawnattr_t attributes;
    posix_spawnattr_init(&attributes);
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT);
    int code = runner_spawn(&child, nullptr, &attributes, argv);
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

static void stop_members(darwin_container *container) {
    if (container->backend) {
        container->backend->kill_all(container);
        darwin_usb_stop(container);
        darwin_services_shutdown(container);
        container->backend->destroy(container);
        darwin_usb_free(container);
        darwin_services_free(container);
        return;
    }
    kill_members(container->registry);
    darwin_usb_stop(container);
    darwin_usb_free(container);
    darwin_services_stop(container);
    while (kill_members(container->registry)) {
        usleep(1000);
    }
}

int swipterm_darwin_cleanup(const char *run_path, char **error_message) {
    int lock = open(run_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_EXLOCK | O_NONBLOCK);
    if (lock < 0) {
        return errno == ENOENT ? 0 : darwin_error(error_message, "lock", run_path, errno);
    }
    char resolved[PATH_MAX];
    darwin_container stale = {.run_path = realpath(run_path, resolved) ?: run_path};
    int code = darwin_registry_map(&stale, false, nullptr);
    if (code == 0) {
        if (!stale.registry->virtual_processes) {
            stop_members(&stale);
        }
        release_registry(&stale);
    }
    if (code == 0 || code == ENOENT || code == EINVAL) {
        code = darwin_remove_tree(run_path);
    }
    close(lock);
    return darwin_error(error_message, "clean up", run_path, code);
}

static int start(darwin_container *container, const swipterm_darwin_options *options, char **error_message) {
    container->run_path = realpath(options->run_path, nullptr);
    if (container->run_path == nullptr) {
        return darwin_error(error_message, "resolve", options->run_path, errno);
    }
    container->run_lock = open(options->run_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_EXLOCK | O_NONBLOCK);
    if (container->run_lock < 0) {
        return darwin_error(error_message, "lock", options->run_path, errno);
    }
    if (mkdirat(container->run_lock, "proc", 0700) != 0) {
        return darwin_error(error_message, "create proc in", options->run_path, errno);
    }
    int code = darwin_registry_map(container, true, error_message);
    if (code != 0) {
        return code;
    }
    darwin_registry *registry = container->registry;
    const char *paths[] = {options->runner_path, options->system_path, options->data_path};
    char *resolved[] = {registry->runner_path, registry->system_path, registry->data_path};
    for (size_t i = container->backend ? 1 : 0; i < sizeof(paths) / sizeof(*paths); ++i) {
        if (realpath(paths[i], resolved[i]) == nullptr) {
            return darwin_error(error_message, "resolve", paths[i], errno);
        }
    }
    strlcpy(registry->hostname, options->hostname, sizeof(registry->hostname));
    clock_gettime(CLOCK_REALTIME, &registry->boot_time);
    registry->jetsam_band = 100;
    code = container->backend ? 0 : socket_directory(container);
    if (code != 0) {
        return darwin_error(error_message, "link to", container->run_path, code);
    }
    code = darwin_mounts_init(container, error_message);
    if (code != 0) {
        return code;
    }
    darwin_users_init(container);
    return darwin_system_mount(container, error_message) ?: darwin_utmpx_boot(container, error_message)
                                                               ?: darwin_services_start(container, error_message)
                                                               ?: darwin_usb_start(container, error_message);
}

static void container_free(darwin_container *container) {
    darwin_users_free(container);
    darwin_mounts_free(container);
    if (container->registry != nullptr) {
        release_registry(container);
    }
    if (container->run_lock >= 0) {
        darwin_remove_tree(container->run_path);
        close(container->run_lock);
    }
    close(container->data_lock);
    free((char *)container->run_path);
    free(container);
}

int darwin_container_create(const swipterm_darwin_options *options, const darwin_backend *backend,
                            darwin_container **out, char **error_message) {
    int code = swipterm_darwin_cleanup(options->run_path, error_message);
    if (code != 0) {
        return code;
    }
    int data = darwin_data_lock(options->data_path);
    if (data < 0) {
        return darwin_error(error_message, "lock", options->data_path, errno);
    }
    code = mkpath_np(options->run_path, 0700);
    if (code != 0) {
        close(data);
        return darwin_error(error_message, "create", options->run_path, code);
    }
    darwin_container *container = calloc(1, sizeof(*container));
    container->callbacks = options->callbacks;
    container->backend = backend;
    container->data_lock = data;
    container->run_lock = -1;
    code = start(container, options, error_message);
    if (code != 0) {
        container_free(container);
        return code;
    }
    *out = container;
    return 0;
}

int swipterm_darwin_create(const swipterm_darwin_options *options, darwin_container **out, char **error_message) {
    return darwin_container_create(options, nullptr, out, error_message);
}

void swipterm_darwin_destroy(darwin_container *container) {
    stop_members(container);
    container_free(container);
}

static int spawn_runner(darwin_container *container, const swipterm_darwin_spawn_options *options, darwin_slot *slot,
                        pid_t *pid_out, char **error_message) {
    const char *directory = options->working_directory ?: "/";
    int cwd = darwin_namespace_open(container, directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (cwd < 0) {
        return darwin_error(error_message, "open the working directory", directory, errno);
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
        posix_spawnattr_setflags(&attributes, POSIX_SPAWN_START_SUSPENDED | POSIX_SPAWN_SETSID |
                                                  POSIX_SPAWN_CLOEXEC_DEFAULT | POSIX_SPAWN_SETSIGMASK |
                                                  POSIX_SPAWN_SETSIGDEF);
        code = darwin_error(error_message, "launch", container->runner_path,
                            runner_spawn(pid_out, &actions, &attributes, argv));
        posix_spawnattr_destroy(&attributes);
        if (!code) {
            code = darwin_slot_publish(slot, *pid_out);
            if (!code && options->session) {
                code = darwin_error(error_message, "record the login of", options->user,
                                    darwin_login_start(container, options, *pid_out));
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

static int spawn_container(darwin_container *container, const swipterm_darwin_spawn_options *options,
                           const darwin_cred *cred, const darwin_program_attributes *attributes, pid_t *pid_out,
                           char **error_message) {
    darwin_slot *slot = darwin_slot_claim(container, cred);
    darwin_program program = {
        .path = (char *)options->path,
        .argv = (char **)options->argv,
        .envp = (char **)options->envp,
        .session = options->session,
    };
    if (attributes) {
        program.attributes = *attributes;
    }
    if (slot) {
        slot->service = attributes != nullptr;
    }
    int code = slot ? darwin_program_write(container, slot, &program) : EAGAIN;
    if (!code) {
        if (container->backend) {
            code = attributes ? container->backend->spawn_service(container, options, slot, pid_out, error_message)
                              : container->backend->spawn(container, options, slot, pid_out, error_message);
        } else {
            code = spawn_runner(container, options, slot, pid_out, error_message);
        }
    }
    if (code && slot) {
        darwin_slot_release(slot);
    }
    return darwin_error(error_message, "run", options->path, code);
}

int swipterm_darwin_spawn(darwin_container *container, const swipterm_darwin_spawn_options *options, pid_t *pid_out,
                          char **error_message) {
    darwin_cred cred;
    if (!darwin_users_login(container, options->user, &cred)) {
        darwin_set_error(error_message, "%s: no such user", options->user);
        return ENOENT;
    }
    swipterm_darwin_spawn_options session = *options;
    const char **environment = options->session ? darwin_launch_session(container, cred.uid, options->envp) : nullptr;
    if (environment) {
        session.envp = environment;
    }
    int error = spawn_container(container, &session, &cred, nullptr, pid_out, error_message);
    darwin_strings_free(environment);
    return error;
}

int darwin_spawn_service(darwin_container *container, const swipterm_darwin_spawn_options *options,
                         const darwin_cred *cred, const darwin_program_attributes *attributes, pid_t *pid_out,
                         char **error_message) {
    return spawn_container(container, options, cred, attributes, pid_out, error_message);
}
