#include "shared/host_calls.h"

#include <string.h>

extern const void *_dyld_get_shared_cache_range(size_t *size);
extern const char *_dyld_shared_cache_real_path(const char *path);

const char *const darwin_host_call_names[DARWIN_HOST_CALL_COUNT] = {
#define NAME(name) #name,
    DARWIN_HOST_CALL_LIST(NAME)
#undef NAME
};

const char *const darwin_host_call_variants[DARWIN_HOST_CALL_VARIANTS] = {
    "%s", "%s$NOCANCEL", "__%s", "__%s_nocancel", "%s$INODE64", "%s64",
};

int darwin_host_table_find(const darwin_host_table *table, const char *path) {
    path = _dyld_shared_cache_real_path(path);
    if (path == nullptr) {
        return -1;
    }
    size_t size;
    const char *cache = _dyld_get_shared_cache_range(&size);
    const darwin_host_image *images = darwin_host_table_images(table);
    int low = 0, high = (int)table->image_count - 1;
    while (low <= high) {
        int middle = low + (high - low) / 2;
        int order = strcmp(path, cache + images[middle].path);
        if (order == 0) {
            return middle;
        }
        if (order < 0) {
            high = middle - 1;
        } else {
            low = middle + 1;
        }
    }
    return -1;
}
