#include "darwin_xpc_service.h"

#include <dirent.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static char **bundles;
static size_t bundle_count;
static pthread_once_t bundle_once = PTHREAD_ONCE_INIT;

static void bundles_init(void) {
    const char *path = darwin_guest.path;
    const char *executable = strrchr(path, '/');
    static const char marker[] = "/Contents/MacOS";
    if (executable && executable - path > (ptrdiff_t)sizeof(marker) - 1 &&
        !strncmp(executable - sizeof(marker) + 1, marker, sizeof(marker) - 1)) {
        bundles = malloc(sizeof(char *));
        bundles[bundle_count++] = strndup(path, (size_t)(executable - path) - sizeof(marker) + 1);
    }
}

static void shim_xpc_init_services(void) {
    pthread_once(&bundle_once, bundles_init);
}
DARWIN_SHIM(xpc_init_services)

static void shim_xpc_add_bundle(const char *path, int flags) {
    (void)flags;
    shim_xpc_init_services();
    pthread_mutex_lock(&darwin_locks.bundles);
    bundles = realloc(bundles, (bundle_count + 1) * sizeof(char *));
    bundles[bundle_count++] = strdup(path);
    pthread_mutex_unlock(&darwin_locks.bundles);
}
DARWIN_SHIM(xpc_add_bundle)

xpc_object_t darwin_xpc_plist(const char *path) {
    int fd = darwin_namespace_open(&darwin_runtime, path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return nullptr;
    }
    struct stat stat;
    xpc_object_t result = nullptr;
    if (fstat(fd, &stat) == 0 && S_ISREG(stat.st_mode) && stat.st_size > 0) {
        size_t size = (size_t)stat.st_size;
        void *bytes = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (bytes != MAP_FAILED) {
            result = xpc_create_from_plist(bytes, size);
            munmap(bytes, size);
            if (result && xpc_get_type(result) != XPC_TYPE_DICTIONARY) {
                xpc_release(result);
                result = nullptr;
            }
        }
    }
    close(fd);
    return result;
}

typedef enum {
    PROCESS,
    USER,
    SYSTEM,
} job_domain;

typedef struct {
    const char *name;
    uid_t uid;
    ipc_packet *request;
} job_search;

static bool build_job(job_search *search, const char *path, xpc_object_t info, job_domain domain) {
    bool bundle = domain == PROCESS;
    const char *label = xpc_dictionary_get_string(info, bundle ? "CFBundleIdentifier" : "Label");
    if (!label) {
        return false;
    }
    xpc_object_t options = info;
    const char *version = nullptr;
    char executable[DARWIN_PATH_MAX];
    const char *program;
    xpc_object_t arguments = nullptr;
    if (bundle) {
        const char *file = xpc_dictionary_get_string(info, "CFBundleExecutable");
        if (!file || strcmp(search->name, label)) {
            return false;
        }
        snprintf(executable, sizeof(executable), "%s/Contents/MacOS/%s", path, file);
        program = executable;
        options = xpc_dictionary_get_dictionary(info, "XPCService");
        const char *type = options ? xpc_dictionary_get_string(options, "ServiceType") : nullptr;
        if (type && !strcmp(type, "User")) {
            domain = USER;
            version = xpc_dictionary_get_string(info, "CFBundleVersion");
        } else if (type && !strcmp(type, "System")) {
            domain = SYSTEM;
        }
    } else {
        xpc_object_t names = xpc_dictionary_get_dictionary(info, "MachServices");
        if (!names || !xpc_dictionary_get_value(names, search->name) || xpc_dictionary_get_bool(info, "Disabled")) {
            return false;
        }
        arguments = xpc_dictionary_get_array(info, "ProgramArguments");
        program = xpc_dictionary_get_string(info, "Program");
        if (!program && arguments && xpc_array_get_count(arguments)) {
            program = xpc_array_get_string(arguments, 0);
        }
        if (!program) {
            return false;
        }
    }
    uid_t uid = domain == SYSTEM ? 0 : search->uid;
    char username[256];
    const char *user = options ? xpc_dictionary_get_string(options, "UserName") : nullptr;
    if (user) {
        darwin_cred cred;
        if (!darwin_users_login(&darwin_runtime, user, &cred)) {
            return false;
        }
        uid = cred.uid;
    } else if (darwin_users_name(&darwin_runtime, uid, username, sizeof(username))) {
        user = username;
    } else {
        return false;
    }
    char key[DARWIN_PATH_MAX];
    switch (domain) {
    case PROCESS:
        snprintf(key, sizeof(key), "pid/%llu/%s", (unsigned long long)darwin_self->unique_id, label);
        break;
    case USER:
        snprintf(key, sizeof(key), "user/%u/%s", search->uid, label);
        break;
    case SYSTEM:
        snprintf(key, sizeof(key), "system/%s", label);
        break;
    }
    ipc_packet *request = search->request;
    ipc_add_string(request, search->name);
    ipc_add_string(request, key);
    ipc_add_string(request, label);
    ipc_add_string(request, user);
    ipc_add_string(request, version);
    ipc_add_string(request, program);
    const char *directory = options ? xpc_dictionary_get_string(options, "WorkingDirectory") : nullptr;
    ipc_add_string(request, directory ? directory : "/");
    static const char *const stdio[] = {"StandardInPath", "StandardOutPath", "StandardErrorPath"};
    for (size_t index = 0; index < 3; ++index) {
        ipc_add_string(request, options ? xpc_dictionary_get_string(options, stdio[index]) : nullptr);
    }
    uint32_t argc = arguments ? (uint32_t)xpc_array_get_count(arguments) : 0;
    if (!argc) {
        ipc_add_strings(request, (char *[]){(char *)program, nullptr});
    } else {
        ipc_append(request, &argc, sizeof(argc));
        for (uint32_t index = 0; index < argc; ++index) {
            ipc_add_string(request, xpc_array_get_string(arguments, index));
        }
    }
    xpc_object_t variables = options ? xpc_dictionary_get_dictionary(options, "EnvironmentVariables") : nullptr;
    char **environment = calloc(8 + (variables ? xpc_dictionary_get_count(variables) : 0), sizeof(char *));
    __block size_t count = 0;
    if (variables) {
        xpc_dictionary_apply(variables, ^bool(const char *key, xpc_object_t value) {
            if (xpc_get_type(value) == XPC_TYPE_STRING) {
                asprintf(&environment[count++], "%s=%s", key, xpc_string_get_string_ptr(value));
            }
            return true;
        });
    }
    environment[count++] = strdup("PATH=/usr/bin:/bin:/usr/sbin:/sbin");
    asprintf(&environment[count++], "USER=%s", user);
    asprintf(&environment[count++], "LOGNAME=%s", user);
    char home[DARWIN_PATH_MAX], shell[DARWIN_PATH_MAX];
    if (darwin_users_home(&darwin_runtime, uid, home, shell)) {
        asprintf(&environment[count++], "HOME=%s", home);
        asprintf(&environment[count++], "SHELL=%s", shell);
    }
    asprintf(&environment[count++], "XPC_SERVICE_NAME=%s", label);
    environment[count++] = strdup("XPC_FLAGS=0x0");
    ipc_add_strings(request, environment);
    for (size_t i = 0; i < count; ++i) {
        free(environment[i]);
    }
    free(environment);
    return true;
}

static bool search_jobs(job_search *search, const char *directory, job_domain domain) {
    int fd = darwin_namespace_open(&darwin_runtime, directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    DIR *listing = fdopendir(fd);
    if (!listing) {
        close(fd);
        return false;
    }
    bool found = false;
    const char *suffix = domain == PROCESS ? ".xpc" : ".plist";
    size_t length = strlen(suffix);
    for (struct dirent *entry; !found && (entry = readdir(listing));) {
        if (entry->d_name[0] == '.' || entry->d_namlen <= length || strcmp(entry->d_name + entry->d_namlen - length, suffix)) {
            continue;
        }
        char path[DARWIN_PATH_MAX], plist[DARWIN_PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s", directory, entry->d_name);
        snprintf(plist, sizeof(plist), "%s%s", path, domain == PROCESS ? "/Contents/Info.plist" : "");
        xpc_object_t info = darwin_xpc_plist(plist);
        if (info) {
            found = build_job(search, path, info, domain);
            xpc_release(info);
        }
    }
    closedir(listing);
    return found;
}

bool darwin_xpc_job(ipc_packet *request, const char *name, uid_t uid, bool bundle, bool privileged) {
    job_search search = {name, uid, request};
    if (!privileged) {
        shim_xpc_init_services();
        pthread_mutex_lock(&darwin_locks.bundles);
        bool found = false;
        for (size_t i = bundle_count; !found && i > 0; --i) {
            char directory[DARWIN_PATH_MAX];
            snprintf(directory, sizeof(directory), "%s/Contents/XPCServices", bundles[i - 1]);
            found = search_jobs(&search, directory, PROCESS);
            if (!found) {
                snprintf(directory, sizeof(directory), "%s/XPCServices", bundles[i - 1]);
                found = search_jobs(&search, directory, PROCESS);
            }
        }
        pthread_mutex_unlock(&darwin_locks.bundles);
        if (found || bundle) {
            return found;
        }
        char home[DARWIN_PATH_MAX];
        if (darwin_users_home(&darwin_runtime, uid, home, nullptr)) {
            char agents[DARWIN_PATH_MAX];
            snprintf(agents, sizeof(agents), "%s/Library/LaunchAgents", home);
            if (search_jobs(&search, agents, USER)) {
                return true;
            }
        }
        if (search_jobs(&search, "/Library/LaunchAgents", USER) ||
            search_jobs(&search, "/System/Library/LaunchAgents", USER)) {
            return true;
        }
    }
    return search_jobs(&search, "/Library/LaunchDaemons", SYSTEM) ||
           search_jobs(&search, "/System/Library/LaunchDaemons", SYSTEM);
}

char *darwin_xpc_request(int fd, ipc_packet *request) {
    ipc_packet reply;
    if (!ipc_send(fd, request) || !ipc_receive(fd, &reply)) {
        return nullptr;
    }
    const char *value = reply.header.kind == request->header.kind ? ipc_string(&reply) : nullptr;
    char *result = value ? strdup(value) : nullptr;
    ipc_dispose(&reply);
    return result;
}

static char *shim_launch_version_for_user_service_4coresim(const char *name) {
    int fd = ipc_socket(&darwin_runtime, "control.sock", false);
    if (fd < 0) {
        return nullptr;
    }
    ipc_packet request = {.header.kind = IPC_VERSION};
    ipc_add_string(&request, name);
    char *version = darwin_xpc_request(fd, &request);
    ipc_dispose(&request);
    close(fd);
    return version;
}
DARWIN_SHIM(launch_version_for_user_service_4coresim)
