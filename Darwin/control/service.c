#include "control/backend.h"
#include "control/files.h"
#include "control/launchd.h"
#include "shared/directory.h"
#include "shared/log.h"
#include "shared/metadata.h"
#include "shared/namespace.h"
#include "shared/usage.h"

#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <fcntl.h>
#include <paths.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *plist_string(xpc_object_t plist, const char *key) {
    const char *value = xpc_dictionary_get_string(plist, key);
    return value && *value ? value : nullptr;
}

void darwin_strings_free(const char **strings) {
    for (size_t i = 0; strings && strings[i]; ++i) {
        free((char *)strings[i]);
    }
    free(strings);
}

static const char **environment_strings(xpc_object_t variables) {
    const char **strings = calloc(xpc_dictionary_get_count(variables) + 1, sizeof(*strings));
    __block size_t count = 0;
    xpc_dictionary_apply(variables, ^bool(const char *key, xpc_object_t value) {
        const char *string = xpc_string_get_string_ptr(value);
        char *entry;
        if (string && asprintf(&entry, "%s=%s", key, string) >= 0) {
            strings[count++] = entry;
        }
        return true;
    });
    return strings;
}

static void add_variables(xpc_object_t environment, xpc_object_t variables) {
    if (variables) {
        xpc_dictionary_apply(variables, ^bool(const char *key, xpc_object_t value) {
            if (xpc_get_type(value) == XPC_TYPE_STRING) {
                xpc_dictionary_set_value(environment, key, value);
            }
            return true;
        });
    }
}

const char **darwin_launch_session(darwin_container *container, uid_t uid, const char *const *environment) {
    darwin_services *server = container->services;
    __block const char **result = nullptr;
    dispatch_sync(server->queue, ^{
        for (launch_domain *domain = server->domains; domain; domain = domain->next) {
            if (domain->uid != uid || !xpc_dictionary_get_count(domain->environment)) {
                continue;
            }
            xpc_object_t variables = xpc_dictionary_create_empty();
            for (size_t i = 0; environment[i]; ++i) {
                const char *value = strchr(environment[i], '=');
                char *key = strndup(environment[i], (size_t)(value - environment[i]));
                xpc_dictionary_set_string(variables, key, value + 1);
                free(key);
            }
            add_variables(variables, domain->environment);
            result = environment_strings(variables);
            xpc_release(variables);
        }
    });
    return result;
}

static void add_time_zone(xpc_object_t environment) {
    CFTimeZoneRef zone = CFTimeZoneCopyDefault();
    char name[256];
    if (CFStringGetCString(CFTimeZoneGetName(zone), name, sizeof(name), kCFStringEncodingUTF8)) {
        xpc_dictionary_set_string(environment, "TZ", name);
    }
    CFRelease(zone);
}

static const char **service_environment(darwin_container *container, const service_options *options, const char *user,
                                        uid_t uid) {
    xpc_object_t environment = xpc_dictionary_create_empty();
    xpc_dictionary_set_string(environment, "PATH", _PATH_STDPATH);
    xpc_dictionary_set_string(environment, "USER", user);
    xpc_dictionary_set_string(environment, "LOGNAME", user);
    char home[DARWIN_PATH_MAX], shell[DARWIN_PATH_MAX];
    if (darwin_users_home(container, uid, home, shell)) {
        xpc_dictionary_set_string(environment, "HOME", home);
        xpc_dictionary_set_string(environment, "SHELL", shell);
    }
    add_time_zone(environment);
    add_variables(environment, options->environment);
    add_variables(environment, xpc_dictionary_get_dictionary(options->plist, "EnvironmentVariables"));
    xpc_dictionary_set_string(environment, "XPC_SERVICE_NAME", options->label);
    xpc_dictionary_set_string(environment, "XPC_FLAGS", "0x0");
    if (options->instance) {
        xpc_dictionary_set_string(environment, "XPC_SERVICE_INSTANCE", options->instance);
    }
    const char **strings = environment_strings(environment);
    xpc_release(environment);
    return strings;
}

static bool service_program(darwin_container *container, const char *name, char path[DARWIN_PATH_MAX]) {
    if (*name == '/') {
        return strlcpy(path, name, DARWIN_PATH_MAX) < DARWIN_PATH_MAX;
    }
    char directories[] = _PATH_STDPATH, *cursor = directories;
    for (const char *directory; (directory = strsep(&cursor, ":"));) {
        DARWIN_NODE(node);
        if (snprintf(path, DARWIN_PATH_MAX, "%s/%s", directory, name) < DARWIN_PATH_MAX &&
            darwin_namespace_resolve(container, path, true, &node) && node.exists) {
            return true;
        }
    }
    return false;
}

static mode_t service_umask(xpc_object_t plist) {
    const char *string = xpc_dictionary_get_string(plist, "Umask");
    if (string) {
        return (mode_t)strtoul(string, nullptr, 0) & ACCESSPERMS;
    }
    xpc_object_t value = xpc_dictionary_get_value(plist, "Umask");
    return value ? (mode_t)xpc_int64_get_value(value) & ACCESSPERMS : 022;
}

static darwin_program_attributes service_attributes(xpc_object_t plist) {
    darwin_program_attributes attributes = {
        .present = true,
        .umask = service_umask(plist),
        .priority = (int)xpc_dictionary_get_int64(plist, "Nice"),
    };

    // XNU counts all processes of the user of the host against RLIMIT_NPROC.
    static const struct {
        const char *name;
        int resource;
    } resources[] = {
        {"CPU", RLIMIT_CPU},
        {"Core", RLIMIT_CORE},
        {"Data", RLIMIT_DATA},
        {"FileSize", RLIMIT_FSIZE},
        {"MemoryLock", RLIMIT_MEMLOCK},
        {"NumberOfFiles", RLIMIT_NOFILE},
        {"ResidentSetSize", RLIMIT_RSS},
    };

    xpc_object_t soft = xpc_dictionary_get_dictionary(plist, "SoftResourceLimits");
    xpc_object_t hard = xpc_dictionary_get_dictionary(plist, "HardResourceLimits");
    for (size_t i = 0; i < sizeof(resources) / sizeof(*resources); ++i) {
        int resource = resources[i].resource;
        if (soft && xpc_dictionary_get_value(soft, resources[i].name)) {
            attributes.soft |= 1u << resource;
            attributes.limits[resource].rlim_cur = (rlim_t)xpc_dictionary_get_int64(soft, resources[i].name);
        }
        if (hard && xpc_dictionary_get_value(hard, resources[i].name)) {
            attributes.hard |= 1u << resource;
            attributes.limits[resource].rlim_max = (rlim_t)xpc_dictionary_get_int64(hard, resources[i].name);
        }
    }
    return attributes;
}

static int open_output(darwin_container *container, const char *path, const darwin_cred *cred, mode_t mask) {
    DARWIN_NODE(node);
    if (!darwin_namespace_resolve(container, path, true, &node)) {
        return -1;
    }
    if (!node.exists) {
        mode_t mode = S_IFREG | (DEFFILEMODE & ~mask);
        int error = node.mount->options.flags & MNT_RDONLY
                        ? EROFS
                        : darwin_file_provide(node.mount->fd, node.rel, "", 0, darwin_meta_host_mode(mode));
        if (error) {
            errno = error;
            return -1;
        }
        darwin_attr attr = {.uid = cred->uid, .gid = cred->groups[0], .mode = mode};
        if (fstatat(node.mount->fd, node.rel, &node.host, AT_SYMLINK_NOFOLLOW) == 0) {
            darwin_meta_set(node.mount, -1, node.rel, &node.host, &attr);
        }
    }
    return darwin_namespace_open(container, path, O_WRONLY | O_APPEND | O_CLOEXEC);
}

static int service_spawn(darwin_container *container, const service_options *options, uid_t *uid, pid_t *pid,
                         char **error_message) {
    xpc_object_t plist = options->plist;
    char user[256], path[DARWIN_PATH_MAX];
    const char *name = options->uid == LAUNCH_SYSTEM ? plist_string(plist, "UserName") : nullptr;
    if (name) {
        strlcpy(user, name, sizeof(user));
    } else if (!darwin_users_name(container, options->uid == LAUNCH_SYSTEM ? 0 : options->uid, user, sizeof(user))) {
        return ENOENT;
    }
    darwin_cred cred;
    if (!darwin_users_login(container, user, &cred)) {
        return darwin_error(error_message, "find the user", user, ENOENT);
    }
    *uid = cred.uid;
    const char *group = options->uid == LAUNCH_SYSTEM ? plist_string(plist, "GroupName") : nullptr;
    if (group) {
        const group_entry *entry = darwin_group_by_name(darwin_directory_lock(container), group);
        if (entry) {
            cred.rgid = cred.svgid = cred.groups[0] = entry->gid;
        }
        darwin_directory_unlock(container);
        if (!entry) {
            return darwin_error(error_message, "find the group", group, ENOENT);
        }
    }
    xpc_object_t arguments = xpc_dictionary_get_array(plist, "ProgramArguments");
    size_t count = arguments ? xpc_array_get_count(arguments) : 0;
    const char *program = plist_string(plist, "Program") ?: count ? xpc_array_get_string(arguments, 0) : nullptr;
    if (!program || !service_program(container, program, path)) {
        return darwin_error(error_message, "find", program ?: options->label, ENOENT);
    }
    const char **argv = calloc(count + 2, sizeof(*argv));
    argv[0] = program;
    for (size_t i = 0; i < count; ++i) {
        argv[i] = xpc_array_get_string(arguments, i) ?: "";
    }
    darwin_program_attributes attributes = service_attributes(plist);
    const char *directory = plist_string(plist, "WorkingDirectory");
    swipterm_darwin_spawn_options spawn = {
        .user = user,
        .path = path,
        .argv = argv,
        .envp = service_environment(container, options, user, cred.uid),
        .working_directory = directory,
        .stdio = {options->socket, options->socket, options->socket},
    };
    static const char *const descriptors[] = {"_StandardInFd", "_StandardOutFd", "_StandardErrorFd"};
    static const char *const files[] = {"StandardInPath", "StandardOutPath", "StandardErrorPath"};
    int error = 0;
    for (int i = 0; !error && i < 3; ++i) {
        int fd = xpc_dictionary_dup_fd(plist, descriptors[i]);
        if (fd >= 0) {
            fcntl(fd, F_SETFD, FD_CLOEXEC);
            spawn.stdio[i] = fd;
            continue;
        }
        const char *file = plist_string(plist, files[i]);
        if (!file) {
            continue;
        }
        spawn.stdio[i] = i ? open_output(container, file, &cred, attributes.umask)
                           : darwin_namespace_open(container, file, O_RDONLY | O_CLOEXEC);
        if (spawn.stdio[i] < 0 && (i || errno != ENOENT)) {
            error = darwin_error(error_message, "open", file, errno);
        }
    }
    if (!error) {
        error = darwin_spawn_service(container, &spawn, &cred, &attributes, pid, error_message);
    }
    for (int i = 0; i < 3; ++i) {
        if (spawn.stdio[i] >= 0 && spawn.stdio[i] != options->socket) {
            close(spawn.stdio[i]);
        }
    }
    darwin_strings_free((const char **)spawn.envp);
    free(argv);
    return error;
}

static void source_free(dispatch_source_t source) {
    if (source) {
        dispatch_source_cancel(source);
        dispatch_release(source);
    }
}

static void service_free(service_process *process) {
    source_free(process->exit);
    source_free(process->owner);
    source_free(process->deadline);
    free(process->key);
    free(process->label);
    free(process->version);
    free(process->instance);
    free(process);
}

int darwin_service_kill(const service_process *process, int signal) {
    darwin_container *container = process->server->container;
    if (container->backend) {
        return container->backend->kill(container, process->pid, signal);
    }
    return kill(process->pid, signal) == 0 ? 0 : errno;
}

void darwin_service_stop(service_process *process, int64_t timeout) {
    darwin_service_kill(process, SIGTERM);
    if (process->deadline || timeout <= 0) {
        return;
    }
    process->deadline = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, process->server->queue);
    dispatch_source_set_timer(process->deadline, dispatch_time(DISPATCH_TIME_NOW, timeout * (int64_t)NSEC_PER_SEC),
                              DISPATCH_TIME_FOREVER, 0);
    dispatch_source_set_event_handler(process->deadline, ^{ darwin_service_kill(process, SIGKILL); });
    dispatch_activate(process->deadline);
}

// launchd ends what remains of the process group of a job, unless its definition declines that.
static void kill_group(const service_process *process) {
    if (!process->job || xpc_dictionary_get_bool(process->job->plist, "AbandonProcessGroup")) {
        return;
    }
    darwin_container *container = process->server->container;
    if (container->backend) {
        container->backend->kill(container, -process->pid, SIGTERM);
    } else {
        kill(-process->pid, SIGTERM);
    }
}

static void service_ended(service_process *process, int status) {
    darwin_services *server = process->server;
    launch_job *job = process->job;
    bool main = job && job->process == process;
    service_process **link = &server->processes;
    while (*link != process) {
        link = &(*link)->next;
    }
    *link = process->next;
    if (main) {
        job->process = nullptr;
    }
    darwin_broker_service_ended(server, process);
    service_free(process);
    if (job) {
        darwin_launch_ended(job, main, status);
    }
}

static dispatch_source_t watch_exit(darwin_services *server, pid_t pid, dispatch_block_t handler) {
    dispatch_source_t source =
        dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC, (uintptr_t)pid, DISPATCH_PROC_EXIT, server->queue);
    dispatch_source_set_event_handler(source, handler);
    dispatch_activate(source);
    return source;
}

service_process *darwin_service_start(darwin_services *server, const service_options *options) {
    uid_t uid;
    pid_t pid;
    char *message = nullptr;
    int error = service_spawn(server->container, options, &uid, &pid, &message);
    if (error) {
        darwin_log("launchd: %s: %s\n", options->label, message ?: strerror(error));
        free(message);
        return nullptr;
    }
    service_process *process = calloc(1, sizeof(*process));
    process->server = server;
    process->key = options->key ? strdup(options->key) : nullptr;
    process->label = strdup(options->label);
    process->version = options->version ? strdup(options->version) : nullptr;
    process->instance = options->instance ? strdup(options->instance) : nullptr;
    process->job = options->job;
    process->uid = uid;
    process->pid = pid;
    process->owner_pid = options->owner_pid;
    process->next = server->processes;
    server->processes = process;
    if (!server->container->backend) {
        process->exit = watch_exit(server, pid, ^{
            kill_group(process);
            darwin_usage_count(server->container->registry, pid);
            int status = 0;
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            service_ended(process, status);
        });
        if (process->owner_pid) {
            process->owner = watch_exit(server, process->owner_pid, ^{ kill(pid, SIGKILL); });
        }
    }
    return process;
}

void darwin_service_exited(darwin_services *server, pid_t pid, int status) {
    if (!server) {
        return;
    }
    dispatch_async(server->queue, ^{
        for (service_process *process = server->processes; process; process = process->next) {
            if (process->pid == pid) {
                kill_group(process);
                service_ended(process, status);
                return;
            }
        }
    });
}

void darwin_service_owner_ended(darwin_services *server, pid_t pid) {
    if (!server) {
        return;
    }
    dispatch_async(server->queue, ^{
        for (service_process *process = server->processes; process; process = process->next) {
            if (process->owner_pid == pid) {
                darwin_service_kill(process, SIGKILL);
            }
        }
    });
}

void darwin_services_kill(darwin_services *server) {
    while (server->processes) {
        service_process *process = server->processes;
        server->processes = process->next;
        darwin_service_kill(process, SIGKILL);
        if (!server->container->backend) {
            while (waitpid(process->pid, nullptr, 0) < 0 && errno == EINTR) {}
        }
        service_free(process);
    }
}
