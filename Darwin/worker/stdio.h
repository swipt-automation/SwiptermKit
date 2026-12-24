#pragma once

#include "shared/common.h"

#include <pthread.h>
#include <stdio.h>
#include <wchar.h>

enum : size_t { STDIO_STREAMS = 1024 };

// Private layouts of libc.
typedef struct stdio_glue {
    struct stdio_glue *next;
    int count;
    FILE *streams;
} stdio_glue;

typedef struct {
    unsigned char *pushed_back;
    pthread_mutex_t lock;
    int orientation;
    mbstate_t conversion;
    uint64_t reserved[8];
} stdio_extra;

typedef struct {
    stdio_glue glue;
    FILE *standard[3];
    FILE streams[STDIO_STREAMS];
    stdio_extra extras[STDIO_STREAMS];
    void *buffers[STDIO_STREAMS];
    // Whether a standard stream was read, written or configured.
    _Atomic bool used[3];
} stdio_state;

// Everything that knows how libc keeps its streams is behind these functions.

int stdio_init(void);
// Opens the standard streams of a new program.
void stdio_start(void);
// Forgets all streams without writing to or closing their descriptors.
void stdio_discard(void);
// Chooses the buffering of an unused standard stream again, since libc would only choose it at the first use.
void stdio_reopened(int fd);
void stdio_capture(void);
void stdio_restored(void);

FILE *stdio_open(int fd, const char *mode);
int stdio_close(FILE *stream);
ssize_t guest_getdelim(char **line, size_t *capacity, int delimiter, FILE *stream);
