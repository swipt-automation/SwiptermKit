#include "darwin_entitlements.h"

#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <errno.h>
#include <libkern/OSByteOrder.h>
#include <objc/runtime.h>
#include <string.h>
extern xpc_object_t xpc_create_from_plist(const void *bytes, size_t length) XPC_RETURNS_RETAINED;

// Embedded signature fields and lengths are big-endian.
enum : uint32_t {
    CSMAGIC_EMBEDDED_SIGNATURE = 0xfade0cc0,
    CSMAGIC_EMBEDDED_ENTITLEMENTS = 0xfade7171,
    CSMAGIC_EMBEDDED_DER_ENTITLEMENTS = 0xfade7172,
    CSSLOT_ENTITLEMENTS = 5,
    CSSLOT_DER_ENTITLEMENTS = 7,
};

static const uint8_t *blob(const darwin_image *image, bool der, size_t *size) {
    if (!image || !image->signature || image->signature->datasize < 12) {
        return nullptr;
    }
    const uint8_t *bytes = image->slice + image->signature->dataoff;
    uint32_t length = OSReadBigInt32(bytes, 4);
    if (OSReadBigInt32(bytes, 0) != CSMAGIC_EMBEDDED_SIGNATURE || length < 12 ||
        length > image->signature->datasize) {
        return nullptr;
    }
    uint32_t count = OSReadBigInt32(bytes, 8);
    uint32_t slot = der ? CSSLOT_DER_ENTITLEMENTS : CSSLOT_ENTITLEMENTS;
    uint32_t expected = der ? CSMAGIC_EMBEDDED_DER_ENTITLEMENTS : CSMAGIC_EMBEDDED_ENTITLEMENTS;
    for (uint32_t i = 0; i < count && 12 + (size_t)(i + 1) * 8 <= length; ++i) {
        if (OSReadBigInt32(bytes, 12 + i * 8) != slot) {
            continue;
        }
        size_t offset = OSReadBigInt32(bytes, 16 + i * 8);
        if (offset + 8 > length || OSReadBigInt32(bytes, offset) != expected) {
            return nullptr;
        }
        uint32_t n = OSReadBigInt32(bytes, offset + 4);
        if (n < 8 || offset + n > length) {
            return nullptr;
        }
        *size = n;
        return bytes + offset;
    }
    return nullptr;
}

xpc_object_t darwin_image_entitlements(const darwin_image *image) {
    size_t size;
    const uint8_t *bytes = blob(image, false, &size);
    return bytes ? xpc_create_from_plist(bytes + 8, size - 8) : nullptr;
}

static xpc_object_t shim_xpc_copy_entitlements_for_self(void) XPC_RETURNS_RETAINED {
    return darwin_image_entitlements(darwin_main_image);
}
DARWIN_SHIM(xpc_copy_entitlements_for_self)

static xpc_object_t shim_xpc_copy_entitlement_for_self(const char *key) XPC_RETURNS_RETAINED {
    xpc_object_t values = shim_xpc_copy_entitlements_for_self();
    return values && key ? xpc_dictionary_get_value(values, key) : nullptr;
}
DARWIN_SHIM(xpc_copy_entitlement_for_self)

// csops returns a compact XML plist with a trailing NUL regardless of the input plist's formatting.
static NSData *xml_blob(void) {
    static dispatch_once_t once;
    static NSData *result;
    dispatch_once(&once, ^{
        size_t size;
        const uint8_t *bytes = blob(darwin_main_image, false, &size);
        if (!bytes) {
            return;
        }
        @autoreleasepool {
            if (!objc_lookUpClass("NSPropertyListSerialization")) {
                dlopen("/System/Library/Frameworks/Foundation.framework/Foundation", RTLD_LAZY);
            }
            Class plist = objc_lookUpClass("NSPropertyListSerialization");
            NSData *data = [objc_lookUpClass("NSData") dataWithBytes:bytes + 8 length:size - 8];
            id values = [plist propertyListWithData:data options:0 format:NULL error:nil];
            if (!values) {
                return;
            }
            NSData *xml = [plist dataWithPropertyList:values format:NSPropertyListXMLFormat_v1_0 options:0 error:nil];
            const char *start = memmem(xml.bytes, xml.length, "<plist ", 7);
            if (!start) {
                return;
            }
            const char *end = (const char *)xml.bytes + xml.length;
            static const char header[] = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><!DOCTYPE plist PUBLIC "
                                         "\"-//Apple//DTD PLIST 1.0//EN\" \"https://www.apple.com/DTDs/PropertyList-1.0.dtd\">";
            NSMutableData *out = [objc_lookUpClass("NSMutableData") dataWithLength:8 + sizeof(header) + (end - start)];
            char *text = out.mutableBytes;
            memcpy(text + 8, header, sizeof(header) - 1);
            size_t used = 8 + sizeof(header) - 1;
            for (const char *p = start; p < end;) {
                text[used++] = *p++;
                if (text[used - 1] == '>' && p < end && *p == '\n') {
                    const char *next = p + 1;
                    while (next < end && *next == '\t') ++next;
                    if (next == end || (*next == '<' && next[1] != '/')) p = next;
                    else if (*next == '<' && (!strncmp(next, "</dict>", 7) || !strncmp(next, "</array>", 8) ||
                                              !strncmp(next, "</plist>", 8))) p = next;
                }
            }
            text[used++] = 0;
            OSWriteBigInt32(text, 0, CSMAGIC_EMBEDDED_ENTITLEMENTS);
            OSWriteBigInt32(text, 4, (uint32_t)used);
            out.length = used;
            result = out;
        }
    });
    return result;
}

int darwin_self_entitlements(bool der, void *buffer, size_t size) {
    size_t length = 0;
    const uint8_t *data;
    if (der) {
        data = blob(darwin_main_image, true, &length);
    } else {
        NSData *xml = xml_blob();
        length = xml.length;
        data = xml.bytes;
    }
    if (!data) {
        return 0;
    }
    if (size < length) {
        if (size >= 8 && buffer) {
            OSWriteBigInt32(buffer, 0, 0);
            OSWriteBigInt32(buffer, 4, (uint32_t)length);
        }
        errno = ERANGE;
        return -1;
    }
    if (!buffer) {
        errno = EFAULT;
        return -1;
    }
    memcpy(buffer, data, length);
    return 0;
}
