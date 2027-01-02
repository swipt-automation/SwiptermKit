#pragma once

#include "runner/loader/image.h"

#include <sys/queue.h>

struct darwin_host_library {
    char *path;
    void *handle;
    size_t load_order;
    unsigned mappings;
    unsigned opens;
    bool local;
    char private_handle;
    TAILQ_ENTRY(darwin_host_library) mapping;
};

extern TAILQ_HEAD(darwin_host_libraries, darwin_host_library) darwin_mapped_hosts;

void darwin_host_library_path(const char *name, char *out, size_t size);
bool darwin_host_library_exists(const char *name);
uint32_t darwin_host_library_version(const char *name);
bool darwin_is_host_name(const char *name);

// Loads a library with what host code needs to reach the files of images. Only logs why it cannot.
void *darwin_host_dlopen(const char *path, int mode);
// Leaves `out` null without an error for a library that the host lacks.
int darwin_host_library_open(const char *name, darwin_host_library **out, char **error_message);
bool darwin_host_library_is_mapped(const char *host_executable);
darwin_host_library *darwin_host_library_named(const char *name);
darwin_host_library *darwin_host_library_for_handle(const void *handle);
void *darwin_host_library_handle(darwin_host_library *library);
#ifdef DARWIN_WORKER
// Repairs what a forked child took over from its parent.
int darwin_host_libraries_restored(char **error_message);
#endif
void darwin_host_library_map(darwin_host_library *library, bool local);
void darwin_host_library_unmap(darwin_host_library *library);
