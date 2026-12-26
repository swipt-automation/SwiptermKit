#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/mounts.h"
#include "runner/filesystem/root.h"
#include "runner/loader/loader.h"
#include "runner/process/credentials.h"
#include "runner/process/process.h"
#include "runner/runtime.h"
#include "runner/sandbox/sandbox.h"
#include "runner/services/command.h"
#include "runner/system/environment.h"
#include "runner/system/ports.h"
#include "shared/directory.h"
#include "shared/log.h"

#include <crt_externs.h>
#include <errno.h>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <paths.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

darwin_container darwin_runtime;
darwin_slot *darwin_self;
darwin_program darwin_guest;
char **darwin_host_env;
char darwin_host_temporary[PATH_MAX];

static bool self_test(void) {
    void *page = mmap(nullptr, DARWIN_PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (page == MAP_FAILED) {
        return false;
    }
    uint32_t *code = page;
    code[0] = 0x52800540; // mov w0, #42
    code[1] = 0xd65f03c0; // ret
    sys_icache_invalidate(page, 2 * sizeof(*code));
    bool supported = false;
    if (mprotect(page, DARWIN_PAGE_SIZE, PROT_READ | PROT_EXEC) == 0) {
        int (*entry)(void) = page;
        supported = entry() == 42;
    }
    munmap(page, DARWIN_PAGE_SIZE);
    return supported;
}

static int start(const char *run_path, unsigned index, char **error_message) {
    if (index >= DARWIN_SLOT_COUNT) {
        return EINVAL;
    }
    darwin_runtime.run_path = run_path;
    int code = darwin_registry_map(&darwin_runtime, false, error_message);
    if (code) {
        return code;
    }
    darwin_self = &darwin_runtime.registry->slots[index];
    darwin_self->dyld_info = 0;
    darwin_cred_init();
    code = darwin_program_read(&darwin_runtime, darwin_self, &darwin_guest);
    if (code) {
        return code;
    }
    code = darwin_memory_init();
    if (code) {
        return code;
    }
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
    if ((code = darwin_fd_init()) || (code = darwin_mounts_attach(error_message))) {
        return code;
    }
    darwin_users_init(&darwin_runtime);
    if (darwin_guest.root && (code = darwin_root_set(darwin_guest.root))) {
        return code;
    }
    if (darwin_guest.sandbox && (code = darwin_sandbox_load(darwin_guest.sandbox))) {
        return code;
    }
    if (!darwin_guest.prepared && (code = darwin_process_prepare(&darwin_guest))) {
        return code;
    }
    if (darwin_guest.proxy) {
        darwin_command_proxy();
    }
    code = darwin_fd_enter() ?: darwin_process_apply(&darwin_guest.attributes);
    darwin_ports_start();
    return code ?: darwin_fork_init();
}

extern char *_PathLocale;

static void set_locale_path(void) {
    const char *guest = darwin_cred_current()->sugid ? nullptr : getenv("PATH_LOCALE");
    if (guest == nullptr || *guest == '\0') {
        guest = _PATH_LOCALE;
    }
    DARWIN_NODE(node);
    char host[PATH_MAX];
    // Libc appends the names of the encoding and the category to it in a buffer of PATH_MAX.
    if (darwin_node_resolve_at(AT_FDCWD, guest, true, &node) && node.exists &&
        darwin_node_host_path(&node, host) == 0 && strlen(host) + 64 < sizeof(host)) {
        _PathLocale = strdup(host);
    }
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--self-test")) {
        return self_test() ? 0 : 1;
    }
    if (argc != 3) {
        return 64;
    }
    char *message = nullptr;
    int code = start(argv[1], (unsigned)strtoul(argv[2], nullptr, 10), &message);
    if (code) {
        darwin_log("%s: %s\n", darwin_guest.path ?: argv[0], message ?: strerror(code));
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
    if (asprintf(&darwin_guest.envp[variables + 1], "executable_path=%s", darwin_guest.exec_path) < 0) {
        return 126;
    }
    // macOS dyld's getMainUnrealPath strips a single leading "./" and preserves symlinks and internal components.
    if (*darwin_guest.exec_path != '/') {
        static char absolute[DARWIN_PATH_MAX];
        if (strncmp(darwin_guest.exec_path, "./", 2) == 0) {
            darwin_guest.exec_path += 2;
        }
        if (shim_getcwd(absolute, sizeof(absolute))) {
            strlcat(absolute, "/", sizeof(absolute));
            strlcat(absolute, darwin_guest.exec_path, sizeof(absolute));
            darwin_guest.exec_path = absolute;
        }
    }
    darwin_host_env = *_NSGetEnviron();
    darwin_host_temporary_init();
    *_NSGetEnviron() = darwin_guest.envp;
    darwin_environment();
    set_locale_path();
    *_NSGetArgc() = count;
    *_NSGetArgv() = darwin_guest.argv;
    char *name = strrchr(darwin_guest.exec_path, '/');
    *_NSGetProgname() = name ? name + 1 : darwin_guest.exec_path;
    return darwin_loader_run(count, darwin_guest.argv, darwin_guest.envp);
}
