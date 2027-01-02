#pragma once

#include "runner/runtime.h"

typedef struct {
    darwin_cred cred;
    darwin_program program;
    char executable[DARWIN_PATH_MAX];
    char candidate[DARWIN_PATH_MAX];
    char script[DARWIN_PATH_MAX];
    // What follows "#!" in the first 512 bytes of a script, the part that XNU reads.
    char line[511];
    char **arguments;
    // Copies of what the program passed.
    char *file;
    char *path;
    char **argv;
    char **envp;
} darwin_launch;

int darwin_executable_find(darwin_launch *launch, int dirfd, const char *file, const char *path);
