#include "darwin_internal.h"

#include <TargetConditionals.h>
#include <crt_externs.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

darwin_container darwin_runtime;
darwin_slot *darwin_self;
darwin_program darwin_guest;
char **darwin_host_env;

static bool self_test(void) {
    unsigned long size;
    const void *image = getsectiondata(&_mh_execute_header, "__TEXT", "__probe", &size);
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/swipterm-probe.XXXXXX", getenv("TMPDIR") ?: P_tmpdir);
    int fd = mkostemp(path, O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    int error = darwin_write_all(fd, image, size);
    close(fd);
    bool supported = !error && darwin_loader_supported(path);
    unlink(path);
    return supported;
}

static int start(const char *run_path, unsigned index) {
    if (index >= DARWIN_SLOT_COUNT) {
        return EINVAL;
    }
    darwin_runtime.run_path = run_path;
    int code = darwin_registry_map(&darwin_runtime, false);
    if (code) {
        return code;
    }
    darwin_self = &darwin_runtime.registry->slots[index];
    darwin_cred_init();
    const char *digest = strrchr(darwin_runtime.system_path, '/');
    if (!digest || strcmp(digest + 1, DARWIN_SYSTEM_DIGEST)) {
        return EINVAL;
    }
    code = darwin_program_read(&darwin_runtime, darwin_self, &darwin_guest);
    if (code) {
        return code;
    }
#if TARGET_OS_IPHONE
    extern int memorystatus_control(uint32_t, int32_t, uint32_t, void *, size_t);
    struct {
        int32_t band;
        uint64_t data;
    } priority = {.band = darwin_runtime.registry->jetsam_band};
    if (memorystatus_control(2, getpid(), 0, &priority, sizeof(priority)) != 0) {
        return errno;
    }
#endif
    if (darwin_guest.session) {
        for (int fd = 0; fd < 3; ++fd) {
            if (isatty(fd)) {
                if (ioctl(fd, TIOCSCTTY, 0) != 0) {
                    return errno;
                }
                break;
            }
        }
    }
    if ((code = darwin_fd_init()) || (code = darwin_mounts_init(&darwin_runtime))) {
        return code;
    }
    darwin_users_init(&darwin_runtime);
    if (darwin_guest.sandbox && (code = darwin_sandbox_load(darwin_guest.sandbox))) {
        return code;
    }
    if (!darwin_guest.prepared && (code = darwin_process_prepare(&darwin_guest))) {
        return code;
    }
    code = darwin_fd_enter();
    return code ?: darwin_process_init();
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--self-test")) {
        return self_test() ? 0 : 1;
    }
    if (argc != 3) {
        return 64;
    }
    int code = start(argv[1], (unsigned)strtoul(argv[2], nullptr, 10));
    if (code) {
        darwin_log("%s: %s\n", darwin_guest.path ?: argv[0], strerror(code));
        return code == ENOENT ? 127 : 126;
    }
    int count = 0;
    while (darwin_guest.argv[count]) {
        ++count;
    }
    size_t variables = 0;
    while (darwin_guest.envp[variables]) {
        ++variables;
    }
    if (asprintf(&darwin_guest.envp[variables + 1], "executable_path=%s", darwin_guest.path) < 0) {
        return 126;
    }
    darwin_host_env = *_NSGetEnviron();
    *_NSGetEnviron() = darwin_guest.envp;
    *_NSGetArgc() = count;
    *_NSGetArgv() = darwin_guest.argv;
    char *name = strrchr(darwin_guest.path, '/');
    *_NSGetProgname() = name ? name + 1 : darwin_guest.path;
    if (darwin_guest.proxy) {
        darwin_command_proxy();
    }
    return darwin_loader_run(count, darwin_guest.argv, darwin_guest.envp);
}
