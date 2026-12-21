#include "LibSwiptermDarwin.h"

#include <errno.h>
#include <libgen.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

int main(int argc, char **argv) {
    const char *user = "root";
    const char *working_directory = "/";
    // host:guest[:ro]
    char *mounts[16];
    int mount_count = 0;
    // name:uid[:password], an administrator
    char *users[4];
    int user_count = 0;
    static const char usage[] =
        "usage: darwin_run [-u user] [-d directory] [-m host:guest[:ro]] [-U name:uid[:password]] "
        "systems data path [argument ...]\n";
    int option;
    while ((option = getopt(argc, argv, "d:m:u:U:")) != -1) {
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
    char executable[PATH_MAX], folder[PATH_MAX], runner[PATH_MAX], archive[PATH_MAX], run[PATH_MAX];
    uint32_t size = sizeof(executable);
    if (_NSGetExecutablePath(executable, &size) != 0 || !realpath(dirname(executable), folder)) {
        perror("darwin_run");
        return 1;
    }
    snprintf(runner, sizeof(runner), "%s/swipterm-darwin-runner", folder);
    snprintf(archive, sizeof(archive), "%s/darwin-system.tar.zst", folder);
    snprintf(run, sizeof(run), "%s.run", argv[optind + 1]);
    char *error = nullptr;
    char *system_path = nullptr;
    if (swipterm_darwin_cleanup(run, &error) != 0 ||
        swipterm_darwin_system_install(archive, argv[optind], &system_path, &error) != 0) {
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
        if (swipterm_darwin_data_create_user(system_path, argv[optind + 1], name, name, (uid_t)atoi(uid), 20, home,
                                             "/bin/zsh", password, true, &error) != 0 ||
            swipterm_darwin_data_create_home(argv[optind + 1], home + 1, (uid_t)atoi(uid), 20, &error) != 0) {
            fprintf(stderr, "darwin_run: %s\n", error);
            return 1;
        }
    }
    swipterm_darwin_options options = {
        .system_path = system_path,
        .data_path = argv[optind + 1],
        .hostname = "darwin-run",
        .runner_path = runner,
        .run_path = run,
    };
    swipterm_darwin_container *container = nullptr;
    if (swipterm_darwin_create(&options, &container, &error) != 0) {
        fprintf(stderr, "darwin_run: %s\n", error);
        return 1;
    }
    free(system_path);
    for (int index = 0; index < mount_count; ++index) {
        char *host = mounts[index];
        char *guest = strchr(host, ':');
        if (guest == nullptr) {
            fprintf(stderr, "darwin_run: -m %s: expected host:guest[:ro]\n", host);
            swipterm_darwin_destroy(container);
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
            swipterm_darwin_destroy(container);
            return 1;
        }
    }
    const char *path = argv[optind + 2];
    const char **arguments = (const char **)&argv[optind + 2];
    static const char *environment[] = {"PATH=/usr/bin:/bin:/usr/sbin:/sbin", "TERM=xterm-256color", "LANG=C", nullptr};
    swipterm_darwin_spawn_options spawn = {
        .user = user,
        .path = path,
        .argv = arguments,
        .envp = environment,
        .working_directory = working_directory,
        .stdio = {0, 1, 2},
    };
    pid_t pid;
    if (swipterm_darwin_spawn(container, &spawn, &pid, &error) != 0) {
        fprintf(stderr, "darwin_run: %s\n", error);
        swipterm_darwin_destroy(container);
        return 1;
    }
    int status;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            perror("waitpid");
            swipterm_darwin_destroy(container);
            return 1;
        }
    }
    swipterm_darwin_destroy(container);
    if (WIFSIGNALED(status)) {
        fprintf(stderr, "darwin_run: terminated by signal %d\n", WTERMSIG(status));
        return 128 + WTERMSIG(status);
    }
    return WEXITSTATUS(status);
}
