#include "shared/program.h"

#include "shared/container.h"
#include "shared/files.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    uint32_t argc;
    uint32_t envc;
    bool session;
    bool proxy;
    bool prepared;
} program_header;

static void program_path(darwin_container *container, const darwin_slot *slot, char path[PATH_MAX]) {
    snprintf(path, PATH_MAX, "%s/proc/%d", container->run_path, darwin_slot_index(container, slot));
}

static size_t vector_size(char **values, uint32_t *count) {
    size_t size = 0;
    for (; values && *values; ++values) {
        size += strlen(*values) + 1;
        ++*count;
    }
    return size;
}

int darwin_program_write(darwin_container *container, const darwin_slot *slot, const darwin_program *program) {
    program_header header = {.session = program->session, .proxy = program->proxy, .prepared = program->prepared};
    const char *exec_path = program->exec_path ?: "";
    const char *sandbox = program->sandbox ?: "";
    size_t size = sizeof(header) + vector_size(program->argv, &header.argc) + vector_size(program->envp, &header.envc);
    size += strlen(program->path) + strlen(exec_path) + strlen(sandbox) + 3;
    char *buffer = malloc(size);
    if (!buffer) {
        return ENOMEM;
    }
    memcpy(buffer, &header, sizeof(header));
    char *cursor = buffer + sizeof(header);
    cursor = stpcpy(cursor, program->path) + 1;
    cursor = stpcpy(cursor, exec_path) + 1;
    cursor = stpcpy(cursor, sandbox) + 1;
    for (uint32_t i = 0; i < header.argc; ++i) {
        cursor = stpcpy(cursor, program->argv[i]) + 1;
    }
    for (uint32_t i = 0; i < header.envc; ++i) {
        cursor = stpcpy(cursor, program->envp[i]) + 1;
    }
    char path[PATH_MAX], temp[PATH_MAX];
    program_path(container, slot, path);
    snprintf(temp, sizeof(temp), "%s.XXXXXX", path);
    int fd = mkostemp(temp, O_CLOEXEC);
    int code = fd < 0 || fchmod(fd, 0600) != 0 ? errno : darwin_write_all(fd, buffer, size);
    free(buffer);
    if (fd >= 0) {
        close(fd);
        if (code == 0 && rename(temp, path) != 0) {
            code = errno;
        }
        if (code != 0) {
            unlink(temp);
        }
    }
    return code;
}

int darwin_program_link(darwin_container *container, const darwin_slot *from, const darwin_slot *to) {
    char source[PATH_MAX], target[PATH_MAX];
    program_path(container, from, source);
    program_path(container, to, target);
    unlink(target);
    return link(source, target) == 0 ? 0 : errno;
}

void darwin_program_free(darwin_program *program) {
    free(program->argv);
    *program = (darwin_program){};
}

int darwin_program_read(darwin_container *container, const darwin_slot *slot, darwin_program *program) {
    char path[PATH_MAX];
    program_path(container, slot, path);
    void *data;
    size_t size;
    int code = darwin_map_file(path, &data, &size);
    if (code) {
        return code;
    }
    const program_header *header = data;
    // Darwin startup code finds envp and apple directly after argv.
    size_t pointers = (size_t)header->argc + header->envc + 4;
    char **argv = calloc(1, pointers * sizeof(char *) + size - sizeof(*header));
    if (!argv) {
        munmap(data, size);
        return ENOMEM;
    }
    char **envp = argv + header->argc + 1;
    char *name = (char *)(argv + pointers);
    memcpy(name, header + 1, size - sizeof(*header));
    char *exec_path = name + strlen(name) + 1;
    char *sandbox = exec_path + strlen(exec_path) + 1;
    char *cursor = sandbox + strlen(sandbox) + 1;
    for (uint32_t i = 0; i < header->argc; ++i) {
        argv[i] = cursor;
        cursor += strlen(cursor) + 1;
    }
    for (uint32_t i = 0; i < header->envc; ++i) {
        envp[i] = cursor;
        cursor += strlen(cursor) + 1;
    }
    *program = (darwin_program){
        .path = name,
        .exec_path = *exec_path ? exec_path : name,
        .argv = argv,
        .envp = envp,
        .sandbox = *sandbox ? sandbox : nullptr,
        .session = header->session,
        .proxy = header->proxy,
        .prepared = header->prepared,
    };
    munmap(data, size);
    return 0;
}
