#pragma once

#include "shared/common.h"

#include <dirent.h>
#include <os/lock.h>
#include <pwd.h>
#include <regex.h>

typedef struct regex_record {
    struct regex_record *next;
    regex_t *expression;
    struct re_guts *compiled;
    char *pattern;
    size_t length;
    int flags;
} regex_record;

typedef struct {
    int option_index;
    int option_errors;
    int option_reset;
    int option;
    char *option_argument;
} getopt_state;

typedef struct {
    uint64_t rand;

    struct {
        int type;
        uint32_t *state;
        size_t front;
        size_t rear;
        uint32_t table[32];
    } random;

    struct {
        uint64_t value;
        uint64_t multiplier;
        uint64_t addend;
        uint16_t previous[3];
    } rand48;
} random_state;

typedef struct {
    os_unfair_lock lock;
    int argc;
    char **argv;
    char *progname;
    char **environment;
    // The array that setenv(3) made, unless the program replaced it.
    char **owned_environment;
    size_t environment_capacity;
    getopt_state getopt;
    random_state random;
    regex_record *expressions;
    char locale[1024];
    char terminal[128];
    char password[_PASSWORD_LEN + 1];
    char path[PATH_MAX];
} libc_state;

void libc_start(char **environment);
void libc_discard(void);
int libc_capture(void **storage);
void libc_restored(void);

char *guest_getenv(const char *name);
void random_reset(void);

DIR *guest_fdopendir(int fd);
struct dirent *guest_readdir(DIR *directory);
int guest_closedir(DIR *directory);
