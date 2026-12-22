#include "runner/process/executable.h"

#include "runner/filesystem/nodes.h"
#include "runner/loader/macho.h"
#include "runner/process/credentials.h"
#include "runner/process/process.h"
#include "runner/services/command.h"

#include <errno.h>
#include <fcntl.h>
#include <stdalign.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int script_arguments(darwin_launch *request, const char *path, bool shebang) {
    char *argument = nullptr;
    char *interpreter = "/bin/sh";
    if (shebang) {
        char *line = request->line + 2;
        line[strcspn(line, "\r\n")] = 0;
        interpreter = line + strspn(line, " \t");
        if (!*interpreter) {
            return ENOEXEC;
        }
        char *end = interpreter + strcspn(interpreter, " \t");
        if (*end) {
            *end++ = 0;
            end += strspn(end, " \t");
            size_t n = strlen(end);
            while (n && (end[n - 1] == ' ' || end[n - 1] == '\t')) {
                end[--n] = 0;
            }
            if (n) {
                argument = end;
            }
        }
    }
    char **argv = request->program.argv;
    size_t count = 0;
    while (argv && argv[count]) {
        count++;
    }
    char **args = calloc(count + 4, sizeof(char *));
    if (!args) {
        return ENOMEM;
    }
    size_t i = 0;
    args[i++] = interpreter;
    if (argument) {
        args[i++] = argument;
    }
    strlcpy(request->script, path, sizeof(request->script));
    args[i++] = request->script;
    if (count > 1) {
        memcpy(&args[i], &argv[1], (count - 1) * sizeof(char *));
    }
    request->arguments = request->program.argv = args;
    return 0;
}

static int executable_at(darwin_launch *request, int dirfd, const char *path, bool shell) {
    if (*path == '\0') {
        return ENOENT;
    }
    DARWIN_NODE(node);
    for (;;) {
        if (!darwin_node_resolve_at(dirfd, path, true, &node)) {
            return errno;
        }
        struct stat status;
        if (darwin_node_stat(&node, &status) != 0) {
            return errno;
        }
        darwin_attr attr = darwin_attr_from(&status);
        if (!S_ISREG(attr.mode) || !darwin_cred_permits(&request->cred, &attr, X_OK, true)) {
            return EACCES;
        }
        if (node.mount->options.flags & MNT_NOSUID) {
            attr.mode &= ~(S_ISUID | S_ISGID);
        }
        bool proxy;
        int error = darwin_command_lookup(node.guest, &proxy);
        if (error) {
            return error;
        }
        if (!proxy) {
            int fd = darwin_node_open_host(&node, O_RDONLY | O_CLOEXEC);
            if (fd < 0) {
                return errno;
            }
            alignas(8) char page[DARWIN_PAGE_SIZE];
            ssize_t length = pread(fd, page, sizeof(page), 0);
            if (length < 0) {
                error = errno;
                close(fd);
                return error;
            }
            bool shebang = !request->arguments && length >= 2 && page[0] == '#' && page[1] == '!';
            error = shebang ? 0 : darwin_check_executable(fd, page, length, status.st_size);
            close(fd);
            if (shebang || (shell && !request->arguments && error == ENOEXEC && !memchr(page, 0, length))) {
                size_t size = (size_t)length < sizeof(request->line) ? (size_t)length : sizeof(request->line) - 1;
                memcpy(request->line, page, size);
                request->line[size] = 0;
                error = script_arguments(request, path, shebang);
                if (error) {
                    return error;
                }
                path = request->arguments[0];
                continue;
            }
            if (error) {
                return error;
            }
        }
        strlcpy(request->executable, node.guest, sizeof(request->executable));
        request->program.path = request->executable;
        request->program.exec_path = (char *)path;
        request->program.proxy = proxy;
        request->program.prepared = true;
        darwin_cred_exec(&request->cred, &attr);
        return 0;
    }
}

int darwin_executable_find(darwin_launch *request, int dirfd, const char *file, const char *path) {
    if (!path || strchr(file, '/') || !*file) {
        return executable_at(request, dirfd, file, path != nullptr);
    }
    int failure = ENOENT;
    for (;;) {
        size_t length = strcspn(path, ":");
        if (length < sizeof(request->candidate) &&
            snprintf(request->candidate, sizeof(request->candidate), "%.*s%s%s", (int)length, path, length ? "/" : "",
                     file) < (int)sizeof(request->candidate)) {
            int error = executable_at(request, dirfd, request->candidate, true);
            if (request->arguments || (error != ENOENT && error != ENOTDIR && error != EACCES)) {
                return error;
            }
            if (error == EACCES) {
                failure = EACCES;
            }
        }
        if (path[length] == 0) {
            return failure;
        }
        path += length + 1;
    }
}

int darwin_process_prepare(darwin_program *program) {
    darwin_launch request = {.cred = *darwin_cred_current(), .program = *program};
    int error = executable_at(&request, AT_FDCWD, program->path, false);
    if (!error) {
        error = darwin_program_write(&darwin_runtime, darwin_self, &request.program);
    }
    if (!error) {
        darwin_cred_set(&request.cred);
        darwin_program_free(program);
        error = darwin_program_read(&darwin_runtime, darwin_self, program);
    }
    free(request.arguments);
    return error;
}
