#include "shared/plist.h"

#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

xpc_object_t darwin_plist_read(int fd) {
    if (fd < 0) {
        return nullptr;
    }
    struct stat info;
    xpc_object_t result = nullptr;
    if (fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 0) {
        size_t size = (size_t)info.st_size;
        void *bytes = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (bytes != MAP_FAILED) {
            result = xpc_create_from_plist(bytes, size);
            munmap(bytes, size);
        }
    }
    (close)(fd);
    if (result != nullptr && xpc_get_type(result) != XPC_TYPE_DICTIONARY) {
        xpc_release(result);
        return nullptr;
    }
    return result;
}
