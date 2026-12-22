#pragma once

#include "shared/registry.h"

typedef struct {
    char *path;
    char *exec_path;
    char **argv;
    char **envp;
    char *sandbox;
    bool session;
    bool proxy;
    bool prepared;
} darwin_program;

int darwin_program_read(darwin_container *container, const darwin_slot *slot, darwin_program *program);
int darwin_program_write(darwin_container *container, const darwin_slot *slot, const darwin_program *program);
int darwin_program_link(darwin_container *container, const darwin_slot *from, const darwin_slot *to);
void darwin_program_free(darwin_program *program);
