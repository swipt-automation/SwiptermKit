#pragma once

#include "runner/loader/image.h"
#include "shared/namespace.h"

typedef enum {
    DARWIN_LIBRARY_NONE,
    DARWIN_LIBRARY_FILE,
    DARWIN_LIBRARY_HOST,
} darwin_library_location;

typedef struct {
    char path[DARWIN_PATH_MAX];
    darwin_node node;
    darwin_image *candidate;
    int fd;
} darwin_library_file;

// The images whose loading led to the current load, innermost first. An @rpath search tries the LC_RPATHs of each in
// turn and then those of the main executable, as dyld does.
typedef struct darwin_load_chain {
    darwin_image *image;
    struct darwin_load_chain *previous;
    char *loader_directory;
} darwin_load_chain;

void darwin_library_file_release(darwin_library_file *file);
void darwin_load_chain_release(darwin_load_chain *link);
#define DARWIN_LIBRARY_FILE_SCOPED(name)                                                                               \
    darwin_library_file name __attribute__((cleanup(darwin_library_file_release))) = {}
#define DARWIN_LOAD_CHAIN_SCOPED(name) darwin_load_chain name __attribute__((cleanup(darwin_load_chain_release)))

void darwin_search_init(void);
// The value of DYLD_INSERT_LIBRARIES, or NULL.
const char *darwin_inserted_libraries(void);

darwin_library_location darwin_library_find(darwin_load_chain *chain, const char *name, darwin_library_file *file);
darwin_library_location darwin_library_locate(darwin_library_file *file);
int darwin_library_read(darwin_library_file *file);
darwin_image *darwin_library_loaded(const darwin_library_file *file);
