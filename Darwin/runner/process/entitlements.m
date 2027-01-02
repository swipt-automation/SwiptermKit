#include "runner/process/entitlements.h"

#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/vfd.h"
#include "runner/loader/host.h"
#include "runner/loader/macho.h"
#include "runner/loader/signature.h"
#include "runner/process/procinfo.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "shared/namespace.h"
#include "shared/plist.h"
#include "shared/program.h"
#include "shared/registry.h"
#include "shared/volume.h"

#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <libkern/OSByteOrder.h>
#include <objc/runtime.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static const uint8_t *entitlements(const darwin_image *image, size_t *size) {
    return darwin_signature_blob(image, DARWIN_CSSLOT_ENTITLEMENTS, DARWIN_CSMAGIC_ENTITLEMENTS, size);
}

static bool with_program(pid_t pid, void (^use)(const darwin_image *image)) {
    if (pid == 0 || pid == getpid()) {
        use(darwin_main_image);
        return true;
    }
    const darwin_slot *slot = darwin_member(darwin_runtime.registry, pid);
    darwin_program program;
    if (!slot || darwin_program_read(&darwin_runtime, slot, &program) != 0) {
        return false;
    }
    DARWIN_NODE(node);
    bool found = darwin_namespace_resolve(&darwin_runtime, program.path, true, &node) && node.exists;
    darwin_program_free(&program);
    int fd = found ? darwin_node_open(&node, O_RDONLY | O_CLOEXEC) : -1;
    if (fd < 0) {
        return false;
    }
    darwin_image image = {.system = node.mount->options.system};
    bool read = darwin_image_read(&image, fd) == 0;
    shim_close(fd);
    if (read) {
        use(&image);
    }
    if (image.file) {
        darwin_fd_unmap(image.file, image.file_size);
    }
    return read;
}

xpc_object_t darwin_entitlements(pid_t pid) {
    __block xpc_object_t values = nullptr;
    with_program(pid, ^(const darwin_image *image) {
        size_t size;
        const uint8_t *bytes = entitlements(image, &size);
        values = bytes ? xpc_create_from_plist(bytes + 8, size - 8) : nullptr;
    });
    return values;
}

static xpc_object_t copy_entitlement(pid_t pid, const char *name) XPC_RETURNS_RETAINED {
    xpc_object_t values = darwin_entitlements(pid);
    return values && name ? xpc_dictionary_get_value(values, name) : values;
}

// csops returns a compact XML plist with a trailing NUL regardless of the input plist's formatting.
static NSData *xml_blob(const darwin_image *image) {
    size_t size;
    const uint8_t *bytes = entitlements(image, &size);
    if (!bytes) {
        return nil;
    }
    @autoreleasepool {
        if (!objc_lookUpClass("NSPropertyListSerialization")) {
            darwin_host_dlopen("/System/Library/Frameworks/Foundation.framework/Foundation", RTLD_LAZY);
        }
        Class plist = objc_lookUpClass("NSPropertyListSerialization");
        NSData *data = [objc_lookUpClass("NSData") dataWithBytes:bytes + 8 length:size - 8];
        id values = [plist propertyListWithData:data options:0 format:NULL error:nil];
        if (!values) {
            return nil;
        }
        NSData *xml = [plist dataWithPropertyList:values format:NSPropertyListXMLFormat_v1_0 options:0 error:nil];
        const char *start = memmem(xml.bytes, xml.length, "<plist ", 7);
        if (!start) {
            return nil;
        }
        const char *end = (const char *)xml.bytes + xml.length;
        static const char header[] =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?><!DOCTYPE plist PUBLIC "
            "\"-//Apple//DTD PLIST 1.0//EN\" \"https://www.apple.com/DTDs/PropertyList-1.0.dtd\">";
        NSMutableData *out = [objc_lookUpClass("NSMutableData") dataWithLength:8 + sizeof(header) + (end - start)];
        char *text = out.mutableBytes;
        memcpy(text + 8, header, sizeof(header) - 1);
        size_t used = 8 + sizeof(header) - 1;
        for (const char *p = start; p < end;) {
            text[used++] = *p++;
            if (text[used - 1] == '>' && p < end && *p == '\n') {
                const char *next = p + 1;
                while (next < end && *next == '\t') {
                    ++next;
                }
                if (next == end || (*next == '<' && next[1] != '/')) {
                    p = next;
                } else if (*next == '<' && (!strncmp(next, "</dict>", 7) || !strncmp(next, "</array>", 8) ||
                                            !strncmp(next, "</plist>", 8))) {
                    p = next;
                }
            }
        }
        text[used++] = 0;
        OSWriteBigInt32(text, 0, DARWIN_CSMAGIC_ENTITLEMENTS);
        OSWriteBigInt32(text, 4, (uint32_t)used);
        out.length = used;
        return out;
    }
}

// Without the blob, `data` is unset.
static bool copy_blob(pid_t pid, bool der, NSData **data) {
    __block NSData *blob = nil;
    bool found = with_program(pid, ^(const darwin_image *image) {
        size_t size = 0;
        const uint8_t *bytes =
            der ? darwin_signature_blob(image, DARWIN_CSSLOT_DER_ENTITLEMENTS, DARWIN_CSMAGIC_DER_ENTITLEMENTS, &size)
                : nullptr;
        blob = !der ? xml_blob(image) : bytes ? [objc_getClass("NSData") dataWithBytes:bytes length:size] : nil;
    });
    *data = blob;
    return found;
}

int darwin_entitlements_blob(pid_t pid, bool der, void *buffer, size_t size) {
    NSData *data;
    if (!copy_blob(pid, der, &data)) {
        return shim_fail(ESRCH);
    }
    if (size < 8) {
        return shim_fail(ERANGE);
    }
    if (!buffer) {
        return shim_fail(EFAULT);
    }
    if (!data) {
        memset(buffer, 0, 8);
        return 0;
    }
    if (size < data.length) {
        OSWriteBigInt32(buffer, 0, 0);
        OSWriteBigInt32(buffer, 4, (uint32_t)data.length);
        return shim_fail(ERANGE);
    }
    memcpy(buffer, data.bytes, data.length);
    return 0;
}

int darwin_identifier_blob(pid_t pid, bool team, void *buffer, size_t size) {
    if (size < 8) {
        return shim_fail(ERANGE);
    }
    if (!buffer) {
        return shim_fail(EFAULT);
    }
    __block int error = ENOENT;
    bool found = with_program(pid, ^(const darwin_image *image) {
        const char *identifier = team ? darwin_signature_team_identifier(image) : darwin_signature_identifier(image);
        if (!identifier) {
            return;
        }
        size_t length = strlen(identifier) + 1;
        OSWriteBigInt32(buffer, 0, 0);
        OSWriteBigInt32(buffer, 4, (uint32_t)length + 8);
        error = size - 8 < length ? ERANGE : 0;
        if (error == 0) {
            memcpy((char *)buffer + 8, identifier, length);
        }
    });
    if (!found) {
        error = ESRCH;
    }
    return error ? shim_fail(error) : 0;
}

bool darwin_platform_program(pid_t pid) {
    __block bool platform = false;
    with_program(pid, ^(const darwin_image *image) { platform = image->system || darwin_signature_platform(image); });
    return platform;
}

int darwin_cdhash(pid_t pid, void *buffer, size_t size) {
    if (size < 20) {
        return shim_fail(ERANGE);
    }
    if (!buffer) {
        return shim_fail(EFAULT);
    }
    __block bool hashed = false;
    bool found = with_program(pid, ^(const darwin_image *image) { hashed = darwin_signature_cdhash(image, buffer); });
    return hashed ? 0 : shim_fail(found ? ENOENT : ESRCH);
}

// MARK: - libxpc

static pid_t token_pid(const audit_token_t *token) {
    return token ? darwin_token_member(token) : 0;
}

static xpc_object_t shim_xpc_copy_entitlements_for_self(void) XPC_RETURNS_RETAINED {
    return darwin_entitlements(0);
}
DARWIN_SHIM(xpc_copy_entitlements_for_self)

static xpc_object_t shim_xpc_copy_entitlement_for_self(const char *name) XPC_RETURNS_RETAINED {
    return copy_entitlement(0, name);
}
DARWIN_SHIM(xpc_copy_entitlement_for_self)

static xpc_object_t shim_xpc_copy_entitlement_for_token(const char *name,
                                                        const audit_token_t *token) XPC_RETURNS_RETAINED {
    pid_t pid = token_pid(token);
    return pid ? copy_entitlement(pid, name) : nullptr;
}
DARWIN_SHIM(xpc_copy_entitlement_for_token)

static xpc_object_t shim_xpc_copy_entitlements_for_pid(pid_t pid) XPC_RETURNS_RETAINED {
    NSData *data;
    return copy_blob(pid, false, &data) && data ? xpc_data_create((const uint8_t *)data.bytes + 8, data.length - 8)
                                                : nullptr;
}
DARWIN_SHIM(xpc_copy_entitlements_for_pid)

static xpc_object_t shim_xpc_copy_entitlements_data_for_token(const audit_token_t *token) XPC_RETURNS_RETAINED {
    pid_t pid = token_pid(token);
    return pid ? shim_xpc_copy_entitlements_for_pid(pid) : nullptr;
}
DARWIN_SHIM(xpc_copy_entitlements_data_for_token)
