#include "runner/process/executable.h"

#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/nodes.h"
#include "runner/filesystem/vfd.h"
#include "runner/loader/macho.h"
#include "runner/process/credentials.h"
#include "runner/process/process.h"
#include "runner/services/command.h"
#include "shared/allocation.h"
#include "shared/volume.h"

#include <errno.h>
#include <fcntl.h>
#include <stdalign.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int interpret(darwin_launch *request, const char *path, char *const words[], size_t word_count) {
    char **argv = request->program.argv;
    size_t count = 0;
    while (argv && argv[count]) {
        count++;
    }
    char **args = runtime_calloc(word_count + count + 2, sizeof(char *));
    if (!args) {
        return ENOMEM;
    }
    memcpy(args, words, word_count * sizeof(char *));
    strlcpy(request->script, path, sizeof(request->script));
    args[word_count] = request->script;
    if (count > 1) {
        memcpy(&args[word_count + 1], &argv[1], (count - 1) * sizeof(char *));
    }
    request->arguments = request->program.argv = args;
    return 0;
}

// Like XNU, ends the line at a number sign as well and passes each word on as an argument.
static int interpret_line(darwin_launch *request, const char *path, const char *page, size_t length) {
    size_t size = length - 2 < sizeof(request->line) ? length - 2 : sizeof(request->line) - 1;
    memcpy(request->line, page + 2, size);
    request->line[size] = 0;
    char *line = request->line;
    char *end = strpbrk(line, "#\n");
    if (!end) {
        return ENOEXEC;
    }
    *end = 0;
    char *words[sizeof(request->line) / 2 + 1];
    size_t count = 0;
    for (char *word; (word = strsep(&line, " \t"));) {
        if (*word) {
            words[count++] = word;
        }
    }
    return count ? interpret(request, path, words, count) : ENOEXEC;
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
            int fd = darwin_node_open(&node, O_RDONLY | O_CLOEXEC);
            if (fd < 0) {
                return errno;
            }
            alignas(8) char page[DARWIN_PAGE_SIZE];
            ssize_t length = darwin_fd_pread(fd, page, sizeof(page), 0);
            if (length < 0) {
                error = errno;
                shim_close(fd);
                return error;
            }
            bool nested = request->arguments;
            error = !nested && length > 2 && page[0] == '#' && page[1] == '!'
                        ? interpret_line(request, path, page, (size_t)length)
                        : darwin_check_executable(fd, page, length, status.st_size, &request->program.jit);
            shim_close(fd);
            if (error == ENOEXEC && shell && !nested && !memchr(page, 0, length)) {
                error = interpret(request, path, (char *[]){"/bin/sh"}, 1);
            }
            if (!nested && request->arguments) {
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
    runtime_free(request.arguments);
    return error;
}
