#include "shared/plist.h"

#include "shared/allocation.h"

#include <errno.h>
#include <stdlib.h>

xpc_object_t darwin_plist_load(const darwin_node *node) {
    void *content;
    size_t size;
    int error = node->exists && !S_ISREG(node->host.st_mode) ? EFTYPE : darwin_node_load(node, &content, &size);
    if (error != 0) {
        errno = error;
        return nullptr;
    }
    xpc_object_t result = size > 0 ? xpc_create_from_plist(content, size) : nullptr;
    process_free(content);
    if (result != nullptr && xpc_get_type(result) != XPC_TYPE_DICTIONARY) {
        xpc_release(result);
        result = nullptr;
    }
    if (result == nullptr) {
        errno = EFTYPE;
    }
    return result;
}
